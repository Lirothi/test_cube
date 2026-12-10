#include "app/game/Profile.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <type_traits>

#include "core/JsonField.h"
#include "core/logging/Log.h"
#include "core/vfs/Vfs.h"
#include "third_party/json/json.hpp"

namespace game
{
namespace
{
using Json = nlohmann::json;

std::string g_folder = "data/save/";
int g_requestedSlot = 0;

constexpr const char* kMedalNames[] = { "none", "bronze", "silver", "gold" };

// A time kept to the millisecond, as a double the file prints short ("117.88", not a float's 117.87999725341797).
double Millis(float seconds) { return std::round(static_cast<double>(seconds) * 1000.0) / 1000.0; }

// A field through jsonfield::Get (no throw, whatever the file holds) -- and, where it is there as another type, a problem
// named `where`: the caller's Warning.
template <class T>
T Read(const Json& o, const char* key, T fallback, const std::string& where, const char* expected, std::vector<std::string>& problems)
{
    const auto it = o.find(key); // end() for what is not an object
    if (it == o.end()) { return fallback; }
    bool fits = false;
    if constexpr (std::is_same_v<T, bool>) { fits = it->is_boolean(); }
    else if constexpr (std::is_integral_v<T>) { fits = it->is_number_integer(); }
    else if constexpr (std::is_floating_point_v<T>) { fits = it->is_number(); }
    else { fits = it->is_string(); }
    if (!fits) { problems.push_back(where + " is " + it->type_name() + ", not " + expected); }
    return jsonfield::Get<T>(o, key, fallback);
}

// An array of strings: its strings, and a problem when it is something else or holds something else.
std::set<std::string> ReadNames(const Json& o, const char* key, std::vector<std::string>& problems)
{
    std::set<std::string> out;
    const auto it = o.find(key);
    if (it == o.end()) { return out; }
    if (!it->is_array())
    {
        problems.push_back(std::string(key) + " is " + it->type_name() + ", not a list of names");
        return out;
    }
    int others = 0;
    for (const Json& element : *it)
    {
        if (element.is_string()) { out.insert(element.get<std::string>()); }
        else { ++others; }
    }
    if (others > 0) { problems.push_back(std::string(key) + " holds " + std::to_string(others) + " element(s) that are not names: left out"); }
    return out;
}

ProfileData Parse(const Json& j, std::vector<std::string>& problems)
{
    ProfileData d;
    const std::int64_t version = Read<std::int64_t>(j, "version", 0, "version", "an integer", problems);
    if (version > Profile::kVersion)
    {
        problems.push_back("version " + std::to_string(version) + " is newer than this build's " + std::to_string(Profile::kVersion) +
                           ": read as far as this build knows it");
    }
    d.coins = Read<std::int64_t>(j, "coins", 0, "coins", "an integer", problems);
    if (d.coins < 0)
    {
        problems.push_back("coins " + std::to_string(d.coins) + " is below 0");
        d.coins = 0;
    }
    if (const auto jobs = j.find("jobs"); jobs != j.end())
    {
        if (!jobs->is_object()) { problems.push_back(std::string("jobs is ") + jobs->type_name() + ", not an object"); }
        else
        {
            for (const auto& [key, entry] : jobs->items())
            {
                const std::string where = "jobs." + key;
                if (!entry.is_object())
                {
                    problems.push_back(where + " is " + entry.type_name() + ", not an object: left out");
                    continue;
                }
                JobRecord r;
                r.done = Read<bool>(entry, "done", false, where + ".done", "a boolean", problems);
                r.best = Read<float>(entry, "best", 0.0f, where + ".best", "a number", problems);
                if (!(r.best >= 0.0f) || !std::isfinite(r.best)) { r.best = 0.0f; }
                const std::string medal = Read<std::string>(entry, "medal", "none", where + ".medal", "a name", problems);
                const auto found = std::find_if(std::begin(kMedalNames), std::end(kMedalNames), [&](const char* n) { return medal == n; });
                if (found == std::end(kMedalNames)) { problems.push_back(where + ".medal \"" + medal + "\" is none of none, bronze, silver, gold"); }
                else { r.medal = static_cast<Medal>(found - std::begin(kMedalNames)); }
                if (const auto splits = entry.find("splits"); splits != entry.end())
                {
                    if (!splits->is_array()) { problems.push_back(where + ".splits is " + splits->type_name() + ", not a list of times"); }
                    else
                    {
                        for (const Json& s : *splits)
                        {
                            if (s.is_number()) { r.splits.push_back(s.get<float>()); }
                            else
                            {
                                problems.push_back(where + ".splits holds " + s.type_name() + ": the splits left out");
                                r.splits.clear();
                                break;
                            }
                        }
                    }
                }
                d.jobs[key] = std::move(r);
            }
        }
    }
    d.unlocked = ReadNames(j, "unlocked", problems);
    d.collected = ReadNames(j, "collected", problems);
    return d;
}

Json ToJson(const ProfileData& d)
{
    Json j = Json::object();
    j["version"] = Profile::kVersion;
    j["coins"] = d.coins;
    Json jobs = Json::object();
    for (const auto& [key, r] : d.jobs)
    {
        Json splits = Json::array();
        for (const float s : r.splits) { splits.push_back(Millis(s)); }
        jobs[key] = { { "done", r.done }, { "best", Millis(r.best) }, { "medal", MedalName(r.medal) }, { "splits", splits } };
    }
    j["jobs"] = std::move(jobs);
    j["unlocked"] = d.unlocked;
    j["collected"] = d.collected;
    return j;
}
} // namespace

const char* MedalName(Medal medal)
{
    const auto i = static_cast<std::size_t>(medal);
    return i < std::size(kMedalNames) ? kMedalNames[i] : "none";
}

std::string ProfilePath(int slot)
{
    slot = std::clamp(slot, 0, Profile::kSlots - 1);
    return slot == 0 ? g_folder + "player.json" : g_folder + "tmp_" + std::to_string(slot) + ".json";
}

void SetProfileFolder(const std::string& folder)
{
    g_folder = folder.empty() ? std::string("data/save/") : folder;
    if (g_folder.back() != '/') { g_folder += '/'; }
}

void Profile::Open(int slot)
{
    data_ = ProfileData{};
    problems_.clear();
    dirty_ = false;
    slot_ = std::clamp(slot, 0, kSlots - 1);
    path_ = ProfilePath(slot_);
    // Content (the user's saves over nothing shipped, §2.1 of the distribution plan): through the VFS.
    if (!vfs::Exists(path_))
    {
        LOG_INFO(logging::LogCategory::App, "profile: slot {} ({}): no file yet, a new profile", slot_, path_);
        return;
    }
    std::string text;
    if (!vfs::ReadText(path_, text))
    {
        problems_.push_back("cannot be read");
        LOG_WARNING(logging::LogCategory::App, "profile: {} cannot be read: the profile starts empty, and its next write replaces the file", path_);
        return;
    }
    const Json j = Json::parse(text, nullptr, /*allow_exceptions*/ false);
    if (j.is_discarded() || !j.is_object())
    {
        // Set aside, not overwritten by the next write: a file a person broke by hand keeps what it held.
        const std::string why = j.is_discarded() ? std::string("does not parse as JSON") : std::string("is ") + j.type_name() + ", not an object";
        problems_.push_back(why);
        const std::filesystem::path from = vfs::WritablePath(vfs::Writable::Saved, path_);
        std::filesystem::path aside = from;
        aside.replace_extension(L".unreadable.json");
        std::error_code ec;
        if (!from.empty()) { std::filesystem::rename(from, aside, ec); }
        if (from.empty() || ec)
        {
            LOG_WARNING(logging::LogCategory::App, "profile: {} {} and cannot be set aside ({}): the profile starts empty, its next write replaces the file",
                        path_, why, ec.message());
        }
        else
        {
            LOG_WARNING(logging::LogCategory::App, "profile: {} {}: set aside as {}, the profile starts empty", path_, why, vfs::Narrow(aside.filename().wstring()));
        }
        return;
    }
    data_ = Parse(j, problems_);
    for (const std::string& problem : problems_)
    {
        LOG_WARNING(logging::LogCategory::App, "profile: {}: {} -- read as its default", path_, problem);
    }
    LOG_INFO(logging::LogCategory::App, "profile: slot {} ({}): {} coin(s), {} job(s), {} light(s), {} find(s)", slot_, path_, data_.coins, data_.jobs.size(),
             data_.unlocked.size(), data_.collected.size());
}

bool Profile::Save()
{
    if (!IsOpen()) { return false; }
    const std::filesystem::path target = vfs::WritablePath(vfs::Writable::Saved, path_);
    if (target.empty()) { return false; } // refused, and said so (R18.7)
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    const std::filesystem::path temp = std::filesystem::path(target).concat(L".tmp");
    try
    {
        {
            std::ofstream file(temp, std::ios::binary | std::ios::trunc);
            if (!file)
            {
                LOG_WARNING(logging::LogCategory::App, "profile: cannot write {}", vfs::Narrow(temp.wstring()));
                return false;
            }
            // The temp is there from here: whatever throws before the rename (the dump: a name that is not UTF-8)
            // leaves the file as it was.
            file << ToJson(data_).dump(1) << "\n";
            file.flush();
            if (!file) { throw std::runtime_error("the write to " + vfs::Narrow(temp.wstring()) + " failed"); }
        }
        std::filesystem::rename(temp, target, ec);
        if (ec) { throw std::runtime_error("cannot put it in place: " + ec.message()); }
    }
    catch (const std::exception& e)
    {
        std::filesystem::remove(temp, ec);
        LOG_WARNING(logging::LogCategory::App, "profile: {} not written ({}): the file stays as it was", path_, e.what());
        return false;
    }
    dirty_ = false;
    LOG_INFO(logging::LogCategory::App, "profile: written {} ({} coin(s))", path_, data_.coins);
    return true;
}

void Profile::Close()
{
    if (!IsOpen()) { return; }
    if (dirty_) { Save(); }
    LOG_INFO(logging::LogCategory::App, "profile: slot {} closed", slot_);
    data_ = ProfileData{};
    path_.clear();
    slot_ = -1;
    dirty_ = false;
    problems_.clear();
}

void Profile::Clear()
{
    data_ = ProfileData{};
    dirty_ = true;
}

int RequestedProfileSlot() { return g_requestedSlot; }

void RequestProfileSlot(int slot, const Profile* session)
{
    g_requestedSlot = std::clamp(slot, 0, Profile::kSlots - 1);
    if (session && session->IsOpen() && session->Slot() != g_requestedSlot)
    {
        // §3.2: reset_settings puts back the value before its series this way -- mid-session that would have been slot 0.
        LOG_WARNING(logging::LogCategory::App, "profile: profile.slot {} waits for the next session: this one keeps slot {} ({})", g_requestedSlot,
                    session->Slot(), session->Path());
    }
}

bool ResetProfile(Profile* session)
{
    const bool live = session && session->IsOpen();
    const int slot = live ? session->Slot() : g_requestedSlot;
    if (slot == 0)
    {
        LOG_ERROR(logging::LogCategory::App, "profile: profile.reset refused on slot 0 -- {} is the player's, a check uses slots 1-9; the file is as it was "
                  "(to start over, delete it by hand)", ProfilePath(0));
        return false;
    }
    if (live)
    {
        session->Clear();
        LOG_INFO(logging::LogCategory::App, "profile: slot {} emptied", slot);
        return session->Save();
    }
    Profile empty;
    empty.Open(slot);
    empty.Clear();
    const bool written = empty.Save();
    empty.Close();
    LOG_INFO(logging::LogCategory::App, "profile: slot {} emptied (no session: the file)", slot);
    return written;
}

bool GrantProfileCoins(Profile* session, std::int64_t coins)
{
    if (!session || !session->IsOpen())
    {
        LOG_ERROR(logging::LogCategory::App, "profile: profile.grant refused: no session -- the profile is in memory only in Play");
        return false;
    }
    if (session->Slot() == 0)
    {
        LOG_ERROR(logging::LogCategory::App, "profile: profile.grant refused on slot 0 -- {} is the player's, a check uses slots 1-9", session->Path());
        return false;
    }
    ProfileData& d = session->Edit();
    d.coins = std::max<std::int64_t>(0, d.coins + coins);
    LOG_INFO(logging::LogCategory::App, "profile: {} coin(s) granted on slot {}: {} now", coins, session->Slot(), d.coins);
    return session->Save();
}

std::string ProfileReadoutJson(const Profile& profile)
{
    const bool open = profile.IsOpen();
    const int slot = open ? profile.Slot() : g_requestedSlot;
    Json j = { { "open", open }, { "slot", slot }, { "path", open ? profile.Path() : ProfilePath(slot) }, { "requestedSlot", g_requestedSlot } };
    if (open)
    {
        const ProfileData& d = profile.Data();
        int done = 0;
        int medals[4] = {};
        for (const auto& [key, r] : d.jobs)
        {
            done += r.done ? 1 : 0;
            ++medals[static_cast<std::size_t>(r.medal) & 3u];
        }
        j["coins"] = d.coins;
        j["done"] = done;
        j["medals"] = { { "gold", medals[3] }, { "silver", medals[2] }, { "bronze", medals[1] } };
        j["unlocked"] = d.unlocked;
        j["collected"] = d.collected.size();
        j["problems"] = profile.Problems();
        j["dirty"] = profile.Dirty();
    }
    // A name from a level is UTF-8 (the parser takes nothing else), a path ours: replace, never throw out of a frame.
    return ",\"profile\":" + j.dump(-1, ' ', false, Json::error_handler_t::replace);
}
} // namespace game
