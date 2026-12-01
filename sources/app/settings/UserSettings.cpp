#include "app/settings/UserSettings.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <mutex>

#include <windows.h>

#include "app/camera/CameraController.h"
#include "core/logging/Log.h"
#include "core/vfs/Vfs.h"
#include "rendering/core/PhotographicSettings.h"
#include "third_party/json/json.hpp"

namespace settings
{
namespace
{
    using json = nlohmann::json;

    std::filesystem::path g_selfTestPath; // --user-settings-selftest's file, else empty

    // Architecture plan R18.5 (review 10.10.4): one process at a time reads the file from disk or writes it -- the
    // editor and the game beside it lost each other's edits (read, change, rename, with nothing between them), and a
    // reader holding the file open made the other's rename fail. A named OS mutex per file (its path, folded, hashed),
    // recursive for its own thread as Win32 mutexes are. Not held: the caller goes on unlocked, as before.
    class FileLock
    {
    public:
        explicit FileLock(const std::filesystem::path& file)
        {
            std::uint64_t hash = 1469598103934665603ull; // FNV-1a over the folded path: the same name in every process
            for (wchar_t c : file.lexically_normal().wstring())
            {
                hash = (hash ^ static_cast<std::uint64_t>(towlower(c))) * 1099511628211ull;
            }
            const std::wstring name = L"Local\\test_cube_user_settings_" + std::to_wstring(hash);
            handle_ = CreateMutexW(nullptr, FALSE, name.c_str());
            if (handle_)
            {
                const DWORD r = WaitForSingleObject(handle_, 10000);
                held_ = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
            }
        }
        ~FileLock()
        {
            if (held_) { ReleaseMutex(handle_); }
            if (handle_) { CloseHandle(handle_); }
        }
        FileLock(const FileLock&) = delete;
        FileLock& operator=(const FileLock&) = delete;

    private:
        HANDLE handle_ = nullptr;
        bool held_ = false;
    };

    // R18.5: the parsed file, kept while its write time and size stay what they were -- a section asked for every
    // frame or by every panel no longer reads and parses the whole file each time.
    struct CachedFile
    {
        std::filesystem::path path;
        std::filesystem::file_time_type time{};
        std::uintmax_t size = 0;
        bool valid = false;
        bool damaged = false;
        json root;
    };
    std::mutex g_cacheMutex;
    CachedFile g_cache;

    void ForgetCache()
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        g_cache.valid = false;
    }

    // The whole file as an object; empty when it is missing. `damaged`: it exists and is not a JSON object.
    json ReadAll(bool& damaged)
    {
        damaged = false;
        const std::filesystem::path path = UserSettingsPath();
        std::error_code ec;
        const std::filesystem::file_time_type time = std::filesystem::last_write_time(path, ec); // vfs-ok: the user's settings file
        if (ec) { return json::object(); } // missing
        const std::uintmax_t size = std::filesystem::file_size(path, ec); // vfs-ok: the user's settings file
        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            if (g_cache.valid && g_cache.path == path && g_cache.time == time && g_cache.size == size)
            {
                damaged = g_cache.damaged;
                return g_cache.root;
            }
        }
        FileLock fileLock(path);
        CachedFile read;
        read.path = path;
        read.time = std::filesystem::last_write_time(path, ec); // vfs-ok: the user's settings file, again under the lock
        read.size = std::filesystem::file_size(path, ec); // vfs-ok: the user's settings file
        {
            std::ifstream in(path, std::ios::binary); // vfs-ok: the user's settings file
            if (!in) { return json::object(); }
            read.root = json::parse(in, nullptr, false, /*ignore_comments=*/true);
        }
        read.damaged = !read.root.is_object();
        if (read.damaged) { read.root = json::object(); }
        read.valid = !ec;
        damaged = read.damaged;
        json root = read.root;
        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            g_cache = std::move(read);
        }
        return root;
    }

    float Finite(float v, float fallback) { return std::isfinite(v) ? v : fallback; }
}

std::filesystem::path UserSettingsPath()
{
    if (!g_selfTestPath.empty()) { return g_selfTestPath; }
    return vfs::WritablePath(vfs::Writable::Settings, kUserSettingsFile);
}

void SetUserSettingsPathForSelfTest(const std::filesystem::path& file)
{
    g_selfTestPath = file;
    ForgetCache();
}

bool UserSettingsDamaged()
{
    bool damaged = false;
    ReadAll(damaged);
    if (damaged)
    {
        LOG_WARNING_ONCE(logging::LogCategory::App, "settings: {} is not a JSON object -- its sections read as missing, "
                         "and the next save writes a good file", vfs::Narrow(UserSettingsPath().wstring()));
    }
    return damaged;
}

std::string ReadUserSection(const std::string& key)
{
    bool damaged = false;
    const json root = ReadAll(damaged);
    if (damaged) { UserSettingsDamaged(); }
    if (!root.contains(key)) { return {}; }
    return root[key].dump();
}

bool WriteUserSections(const std::vector<std::pair<std::string, std::string>>& sections, std::string& why)
{
    const std::filesystem::path file = UserSettingsPath();
    FileLock fileLock(file); // R18.5: read, change and replace as one step against another process
    bool damaged = false;
    json root = ReadAll(damaged); // the other sections are kept; a damaged file is replaced by a good one
    for (const auto& [key, text] : sections)
    {
        if (text.empty())
        {
            root.erase(key);
            continue;
        }
        json value = json::parse(text, nullptr, false);
        if (value.is_discarded())
        {
            why = "section " + key + " is not JSON";
            return false;
        }
        root[key] = std::move(value);
    }
    root["version"] = kUserSettingsVersion;
    std::error_code ec;
    if (file.has_parent_path()) { std::filesystem::create_directories(file.parent_path(), ec); }
    std::filesystem::path temp = file;
    temp += L".tmp." + std::to_wstring(GetCurrentProcessId()); // R18.5: a temp file of this process's own
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc); // vfs-ok: the user's settings file
        if (!out)
        {
            why = "cannot write " + vfs::Narrow(temp.wstring());
            return false;
        }
        out << root.dump(2) << "\n";
        out.flush();
        if (!out.good())
        {
            why = "write failed";
            out.close();
            std::filesystem::remove(temp, ec);
            return false; // the good file stays
        }
    }
    std::filesystem::rename(temp, file, ec);
    if (ec)
    {
        why = "cannot replace " + vfs::Narrow(file.wstring()) + ": " + ec.message();
        std::filesystem::remove(temp, ec);
        return false;
    }
    ForgetCache(); // the next read takes the file as written (its time may round to the one cached)
    return true;
}

int RunUserSettingsSelfTest(const std::string& file, const std::string& section, int count)
{
    // R18.5's gate: two of these at once on one file, each with its own section -- every write must land, and each
    // process must find its own last value there at the end (the other's too, read by the gate's script).
    SetUserSettingsPathForSelfTest(std::filesystem::path(vfs::Widen(file)));
    int refused = 0;
    std::string firstWhy;
    for (int i = 0; i < count; ++i)
    {
        std::string why;
        if (!WriteUserSection(section, json{ { "n", i } }.dump(), why))
        {
            if (refused++ == 0) { firstWhy = why; }
        }
    }
    const json back = json::parse(ReadUserSection(section), nullptr, false);
    const int last = back.is_object() && back.contains("n") && back["n"].is_number_integer() ? back["n"].get<int>() : -1;
    const bool ok = refused == 0 && last == count - 1;
    LOG_INFO(logging::LogCategory::App, "user settings self-test: {} -- section '{}' written {} times, {} refused{}{}; it "
             "reads back n={}", ok ? "PASS" : "FAIL", section, count, refused, refused ? ", the first: " : "", firstWhy, last);
    return ok ? 0 : 1;
}

ImageSettings LoadImageSettings()
{
    ImageSettings s = CurrentImageSettings();
    const json j = json::parse(ReadUserSection("image"), nullptr, false);
    if (!j.is_object()) { return s; }
    if (j.contains("brightnessEv") && j["brightnessEv"].is_number())
    {
        s.brightnessEv = std::clamp(Finite(j["brightnessEv"].get<float>(), 0.0f), kBrightnessMinEv, kBrightnessMaxEv);
    }
    if (j.contains("fovDeg") && j["fovDeg"].is_number())
    {
        const float fov = Finite(j["fovDeg"].get<float>(), 0.0f);
        s.fovDeg = fov <= 0.0f ? 0.0f : std::clamp(fov, kFovMinDeg, kFovMaxDeg);
    }
    return s;
}

ControlsSettings LoadControlsSettings()
{
    ControlsSettings s = CurrentControlsSettings();
    const json j = json::parse(ReadUserSection("controls"), nullptr, false);
    if (!j.is_object()) { return s; }
    if (j.contains("sensitivity") && j["sensitivity"].is_number())
    {
        s.sensitivity = std::clamp(Finite(j["sensitivity"].get<float>(), 1.0f), kSensitivityMin, kSensitivityMax);
    }
    if (j.contains("invertY") && j["invertY"].is_boolean()) { s.invertY = j["invertY"].get<bool>(); }
    return s;
}

ImageSettings CurrentImageSettings()
{
    return ImageSettings{ render::g_playerExposureEv_game, g_cameraPlayerFovDeg };
}

ControlsSettings CurrentControlsSettings()
{
    return ControlsSettings{ g_cameraLookSensitivity, g_cameraInvertY };
}

void ApplyImageSettings(const ImageSettings& s)
{
    render::g_playerExposureEv_game = std::clamp(s.brightnessEv, kBrightnessMinEv, kBrightnessMaxEv);
    g_cameraPlayerFovDeg = s.fovDeg <= 0.0f ? 0.0f : std::clamp(s.fovDeg, kFovMinDeg, kFovMaxDeg);
}

void ApplyControlsSettings(const ControlsSettings& s)
{
    g_cameraLookSensitivity = std::clamp(s.sensitivity, kSensitivityMin, kSensitivityMax);
    g_cameraInvertY = s.invertY;
}

bool SaveImageAndControls(const ImageSettings& image, const ControlsSettings& controls, std::string& why)
{
    const json i = { { "brightnessEv", image.brightnessEv }, { "fovDeg", image.fovDeg } };
    const json c = { { "sensitivity", controls.sensitivity }, { "invertY", controls.invertY } };
    return WriteUserSections({ { "image", i.dump() }, { "controls", c.dump() } }, why);
}

bool SaveControlsSettings(const ControlsSettings& controls, std::string& why)
{
    const json c = { { "sensitivity", controls.sensitivity }, { "invertY", controls.invertY } };
    return WriteUserSection("controls", c.dump(), why);
}

void ApplySavedImageAndControls()
{
    const bool hasImage = !ReadUserSection("image").empty();
    const bool hasControls = !ReadUserSection("controls").empty();
    if (!hasImage && !hasControls) { return; }
    const ImageSettings image = LoadImageSettings();
    const ControlsSettings controls = LoadControlsSettings();
    ApplyImageSettings(image);
    ApplyControlsSettings(controls);
    LOG_INFO(logging::LogCategory::App, "settings: the player's image -- brightness {:+.1f} EV, field of view {}; controls -- "
             "sensitivity x{:.2f}, invert Y {}", image.brightnessEv,
             image.fovDeg > 0.0f ? std::to_string(static_cast<int>(std::lround(image.fovDeg))) + " deg" : std::string("the level's"),
             controls.sensitivity, controls.invertY);
}
}
