#include "editor/ui/ImportPanel.h"
#if WITH_EDITOR

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>

#include "editor/assets/AssetRegistry.h"
#include "editor/ui/ImportPanelInternal.h"
#include "rendering/meshes/MeshManager.h" // CountSubmeshes for the slot count; ParseFileCpu to size an .obj
#include "meshoptimizer.h"                // meshopt_Simplify* flags for the LOD import options
#include <shellapi.h>                             // ShellExecuteW: the toolbar's "Open folder"
#include <cfloat>
#include "imgui_internal.h" // SplitterBehavior, RenderTextClipped: the list | details split

#pragma warning(push)
#pragma warning(disable: 26819)
#include "core/logging/Log.h"
#include "third_party/zlib/zip_extract.h" // import_staging/*.zip -> a folder (zlib + minizip)
#pragma warning(pop)

namespace fs = std::filesystem;

namespace importpanel
{
    constexpr const char* kStagingRoot = "import_staging";

    constexpr const char* kModelsRoot = "models";

    const char* ImportStatusBadge(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:      return "NEW";
        case EditorAssetImportStatus::UpToDate:    return "CURRENT";
        case EditorAssetImportStatus::SourceNewer: return "CHANGED";
        case EditorAssetImportStatus::Incomplete:  return "MISSING";
        case EditorAssetImportStatus::Untracked:   return "--";
        }
        return "--";
    }

    ImVec4 ImportStatusColor(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:      return ImVec4(0.55f, 0.80f, 1.00f, 1.0f);
        case EditorAssetImportStatus::UpToDate:    return ImVec4(0.45f, 0.85f, 0.50f, 1.0f);
        case EditorAssetImportStatus::SourceNewer: return ImVec4(1.00f, 0.72f, 0.24f, 1.0f);
        case EditorAssetImportStatus::Incomplete:  return ImVec4(1.00f, 0.38f, 0.28f, 1.0f);
        case EditorAssetImportStatus::Untracked:   return ImVec4(0.55f, 0.55f, 0.55f, 1.0f);
        }
        return ImVec4(0.55f, 0.55f, 0.55f, 1.0f);
    }

    const char* ImportStatusHint(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:
            return "Source is staged but no project output exists yet.";
        case EditorAssetImportStatus::UpToDate:
            return "Project output is at least as new as every staged source.";
        case EditorAssetImportStatus::SourceNewer:
            return "The staged source contents or file inventory changed. Re-import recommended.";
        case EditorAssetImportStatus::Incomplete:
            return "The project output is missing a DDS or copied mesh file. Re-import recommended.";
        case EditorAssetImportStatus::Untracked:
            return "No tracked import source.";
        }
        return "No tracked import source.";
    }

    std::string LowerExt(const fs::path& p)
    {
        std::string e = p.extension().string();
        std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return e;
    }
} // namespace importpanel

// R21.3: the helpers live in namespace importpanel (ImportPanelInternal.h), split by responsibility over
// ImportPanel*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace importpanel;

ImportPanel::ImportPanel() = default;

ImportPanel::~ImportPanel()
{
    if (worker_.joinable()) { worker_.join(); }
}

std::string ImportPanel::ProjectDest(const Item& item) const
{
    switch (item.kind)
    {
    case Kind::Mesh:       return (fs::path(kModelsRoot) / item.name).string();
    case Kind::TextureSet: return (fs::path(kTexturesRoot) / item.name).string();
    // A skybox used to be a single .dds and so got a bare filename in the textures root. Since F7
    // it is a SET -- the display cube plus its GGX-prefiltered and irradiance siblings -- which is
    // exactly what the TextureSet rule above exists for, so it gets a folder too. The scene
    // independent brdf_lut.dds is NOT part of the set and stays in the textures root.
    case Kind::Skybox:     return (fs::path(kTexturesRoot) / item.name).string();
    }
    return (fs::path(kModelsRoot) / item.name).string();
}

MeshLoadOptions ImportPanel::DialogLodOptions() const
{
    MeshLoadOptions lodOpt;
    lodOpt.lodRatioScale = meshDialogLodRatio_;
    lodOpt.lodErrorScale = meshDialogLodError_;
    lodOpt.lodSimplifyOptions =
        (meshDialogLodPermissive_ ? meshopt_SimplifyPermissive : 0u) |
        (meshDialogLodPrune_ ? meshopt_SimplifyPrune : 0u);
    lodOpt.bakeScale = meshDialogBakeScale_;
    lodOpt.lod3Aggressive = meshDialogLod3Mode_ == 0 ? std::optional<bool>() : std::optional<bool>(meshDialogLod3Mode_ == 1);
    lodOpt.foliagePruneKeep = meshDialogFoliageKeep_;
    lodOpt.lod3RatioScale = meshDialogLod3Ratio_;
    lodOpt.lod3ErrorScale = meshDialogLod3Error_;
    lodOpt.foliageInnerRatio = meshDialogInnerRatio_;
    lodOpt.foliageInnerError = meshDialogInnerError_;
    lodOpt.foliageGrow = meshDialogFoliageGrow_;
    lodOpt.foliageUvWeight = meshDialogUvWeight_;
    lodOpt.lodNormalWeight = meshDialogNormalWeight_;
    return lodOpt;
}

namespace
{
    // "Brain Coral 3.3.zip" -> "brain_coral_3_3": the folder name becomes the asset name
    // (models/<name>/<name>.mesh.json), so it keeps to what every later lookup handles -- a dot in it
    // reads as an extension. A trailing "_2k.gltf" style suffix of a Poly Haven download goes too.
    std::string StagingNameFromArchive(const fs::path& zip)
    {
        std::string stem = zip.stem().string();
        for (const char* ext : { ".gltf", ".glb" })
        {
            const std::string e(ext);
            if (stem.size() > e.size() && stem.compare(stem.size() - e.size(), e.size(), e) == 0)
            {
                stem.resize(stem.size() - e.size());
            }
        }
        std::string out;
        for (const char c : stem)
        {
            const char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const bool keep = (l >= 'a' && l <= 'z') || (l >= '0' && l <= '9');
            if (keep) { out.push_back(l); }
            else if (!out.empty() && out.back() != '_') { out.push_back('_'); }
        }
        while (!out.empty() && out.back() == '_') { out.pop_back(); }
        return out.empty() ? std::string("archive") : out;
    }

    // import_staging/<x>.zip -> import_staging/<name>/, so a download can be dropped in as it came.
    // Once per archive: ".from_zip" in the folder records which archive (size + write time) it
    // holds, and only a CHANGED archive is unpacked again. A folder of that name without the marker
    // was made by hand and is never touched.
    void ExtractStagingArchives(const fs::path& root)
    {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(root, ec))
        {
            if (ec) { break; }
            if (!entry.is_regular_file(ec) || LowerExt(entry.path()) != ".zip") { continue; }
            const fs::path zip = entry.path();
            const std::string name = StagingNameFromArchive(zip);
            const fs::path dest = root / name;
            const std::string stamp = zip.filename().string() + " " +
                std::to_string(FileSize(zip)) + " " + std::to_string(FileWriteTime(zip));
            const fs::path marker = dest / ".from_zip";
            if (fs::exists(dest, ec))
            {
                std::ifstream in(marker);
                std::string held;
                if (!in)
                {
                    LOG_WARNING_ONCE_PER_MESSAGE(logging::LogCategory::Asset,
                        "import_staging: {} not unpacked -- a folder '{}' already exists and did not come from an archive",
                        zip.filename().string(), name);
                    continue;
                }
                std::getline(in, held);
                if (held == stamp) { continue; }
            }

            const fs::path tmp = root / ("." + name + ".unzipping");
            fs::remove_all(tmp, ec);
            fs::create_directories(tmp, ec);
            std::string why;
            std::size_t files = 0;
            if (!thirdparty::ExtractZip(zip, tmp, why, &files))
            {
                fs::remove_all(tmp, ec);
                LOG_WARNING(logging::LogCategory::Asset,
                    "import_staging: could not unpack {}: {}", zip.filename().string(), why);
                continue;
            }
            // A zip whose whole content sits in one top-level folder unpacks one level too deep.
            fs::path content = tmp;
            std::vector<fs::path> top;
            for (const auto& child : fs::directory_iterator(tmp, ec)) { top.push_back(child.path()); }
            if (top.size() == 1 && fs::is_directory(top.front(), ec)) { content = top.front(); }

            fs::remove_all(dest, ec);
            fs::rename(content, dest, ec);
            if (ec)
            {
                LOG_WARNING(logging::LogCategory::Asset, "import_staging: unpacked {} but could not move it to {}/ ({})",
                    zip.filename().string(), name, ec.message());
                fs::remove_all(tmp, ec);
                continue;
            }
            fs::remove_all(tmp, ec);
            std::ofstream(marker) << stamp << "\n";
            LOG_INFO(logging::LogCategory::Asset, "import_staging: unpacked {} -> {}/ ({} files)",
                zip.filename().string(), name, files);
        }
    }
}

void ImportPanel::Rescan()
{
    items_.clear();
    scanned_ = true;

    std::error_code ec;
    if (!fs::exists(kStagingRoot, ec) || !fs::is_directory(kStagingRoot, ec)) { return; }
    ExtractStagingArchives(kStagingRoot);

    for (const auto& entry : fs::directory_iterator(kStagingRoot, ec))
    {
        if (ec) { break; }
        const fs::path& p = entry.path();

        if (entry.is_regular_file(ec) && LowerExt(p) == ".hdr")
        {
            Item it;
            it.path = p.string();
            it.name = p.stem().string();
            it.kind = Kind::Skybox;
            it.meta = "equirect HDRI -> BC6H cubemap";
            it.alreadyInProject = fs::exists(ProjectDest(it), ec);
            it.importStatus = InspectAssetImportStatus(it.path, ProjectDest(it));
            items_.push_back(std::move(it));
            continue;
        }
        if (!entry.is_directory(ec)) { continue; }

        // A directory: mesh asset if it holds a glTF/GLB, else skybox(es) for folder-wrapped
        // .hdr downloads (Poly Haven HDRIs unzip into their own folder), else a texture set
        // if it holds images. An .hdr can coexist with a texture set — both items are listed.
        fs::path gltf;
        std::vector<fs::path> hdrs;
        bool hasTex = false;
        for (auto it = fs::recursive_directory_iterator(p, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec) { break; }
            if (!it->is_regular_file(ec)) { continue; }
            const std::string ext = LowerExt(it->path());
            // A folder may hold both (some downloads ship .obj next to .gltf); prefer the glTF,
            // it carries materials and a splittable node graph.
            if (IsGltfSource(ext) && !IsGltfPath(gltf.string())) { gltf = it->path(); }
            else if (gltf.empty() && ext == ".obj") { gltf = it->path(); }
            else if (ext == ".hdr") { hdrs.push_back(it->path()); }
            else if (IsConvertibleTexture(ext)) { hasTex = true; }
        }

        const std::string folderLicense = ReadLicense(p);

        if (gltf.empty())
        {
            for (const fs::path& hdr : hdrs)
            {
                Item sky;
                sky.path = hdr.string();
                sky.name = hdr.stem().string();
                sky.kind = Kind::Skybox;
                sky.meta = "equirect HDRI -> BC6H cubemap";
                sky.license = folderLicense;
                sky.alreadyInProject = fs::exists(ProjectDest(sky), ec);
                sky.importStatus = InspectAssetImportStatus(sky.path, ProjectDest(sky));
                items_.push_back(std::move(sky));
            }
        }

        Item it;
        it.path = p.string();
        it.name = p.filename().string();
        it.license = folderLicense;

        if (!gltf.empty())
        {
            it.kind = Kind::Mesh;
            it.gltfFile = gltf.string();
            std::string copyright;
            DescribeGltf(gltf, it.meta, copyright, it.worldSizeM);
            if (it.license.empty() && !copyright.empty()) { it.license = copyright + "\n"; }
        }
        else if (hasTex)
        {
            it.kind = Kind::TextureSet;
            it.meta = "texture set -> DDS + material preset";
        }
        else
        {
            continue; // nothing importable beyond any skybox rows above
        }
        it.alreadyInProject = fs::exists(ProjectDest(it), ec);
        it.importStatus = InspectAssetImportStatus(it.path, ProjectDest(it));
        items_.push_back(std::move(it));
    }

    std::sort(items_.begin(), items_.end(),
        [](const Item& a, const Item& b) { return a.name < b.name; });
}

// ---- the MCP door ----------------------------------------------------------------------------

std::string ImportPanel::StagingJson()
{
    if (!running_.load())
    {
        Rescan();
    }
    nlohmann::json out = nlohmann::json::array();
    for (const Item& item : items_)
    {
        nlohmann::json row;
        row["name"] = item.name;
        row["kind"] = item.kind == Kind::Mesh ? "mesh" : item.kind == Kind::TextureSet ? "textureSet" : "skybox";
        row["summary"] = item.meta;
        if (item.kind == Kind::Mesh)
        {
            row["longestSideM"] = std::round(item.worldSizeM * 1000.0f) / 1000.0f;
            row["topLevelNodes"] = ListSplittableTopLevelNodes(item.gltfFile).size();
        }
        const std::string licenseType = LicenseSummary(item.license);
        row["license"] = !licenseType.empty() ? licenseType : item.license.substr(0, item.license.find('\n'));
        row["alreadyInProject"] = item.alreadyInProject;
        out.push_back(std::move(row));
    }
    return out.dump();
}

std::string ImportPanel::StatusJson() const
{
    nlohmann::json out;
    out["running"] = running_.load() || joinPending_;
    out["item"] = activeItem_.name;
    out["texturesDone"] = progressDone_.load();
    out["texturesTotal"] = progressTotal_.load();
    out["status"] = status_;
    out["failed"] = statusIsError_;
    out["lastImported"] = lastImportedName_;
    out["lodWarnings"] = lodWarnings_; // each "<asset>: <what> Fix: <what to do>"
    return out.dump();
}

bool ImportPanel::Reveal(const std::string& name)
{
    if (!scanned_ && !running_.load()) { Rescan(); }
    const auto it = std::find_if(items_.begin(), items_.end(),
        [&name](const Item& item) { return item.name == name; });
    if (it == items_.end()) { return false; }
    selectedPath_ = it->path;
    rangeAnchor_ = it->path;
    batch_.clear();
    search_[0] = '\0';
    kindFilter_ = 0;
    revealPending_ = true;
    return true;
}

bool ImportPanel::NeedsImport(const Item& item)
{
    return !item.alreadyInProject ||
        item.importStatus == EditorAssetImportStatus::Staged ||
        item.importStatus == EditorAssetImportStatus::SourceNewer ||
        item.importStatus == EditorAssetImportStatus::Incomplete;
}

const ImportPanel::Item* ImportPanel::FindItem(const std::string& path) const
{
    if (path.empty()) { return nullptr; }
    const auto it = std::find_if(items_.begin(), items_.end(),
        [&path](const Item& item) { return item.path == path; });
    return it == items_.end() ? nullptr : &*it;
}

const char* ImportPanel::KindLabel(Kind kind)
{
    return kind == Kind::Mesh ? "mesh" : (kind == Kind::TextureSet ? "tex" : "sky");
}

ImVec4 ImportPanel::KindColor(Kind kind)
{
    return kind == Kind::Mesh       ? ImVec4(0.55f, 0.80f, 1.00f, 1.0f) :
           kind == Kind::TextureSet ? ImVec4(0.70f, 0.90f, 0.50f, 1.0f) :
                                      ImVec4(0.95f, 0.78f, 0.45f, 1.0f);
}

void ImportPanel::DrawSettingsPopup()
{
    if (!ImGui::BeginPopup("##importSettings")) { return; }

    ImGui::SeparatorText("Texture encoding (every import)");
    ImGui::SetNextItemWidth(120.0f);
    const char* sizes[] = { "1024", "2048", "4096" };
    int sizeIdx = maxTextureSize_ >= 4096 ? 2 : (maxTextureSize_ >= 2048 ? 1 : 0);
    if (ImGui::Combo("Max texture size", &sizeIdx, sizes, 3))
    {
        maxTextureSize_ = sizeIdx == 2 ? 4096 : (sizeIdx == 1 ? 2048 : 1024);
    }
    ImGui::Checkbox("High-quality BC7 (slower)", &highQuality_);
    ImGui::Checkbox("GPU texture encode", &useGpu_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "Encode BC6H/BC7 on the GPU (D3D11 compute) — seconds -> sub-second per 2K.\n"
            "Falls back to the CPU encoder automatically if no device is available.");
    }
    ImGui::Checkbox("Flip normal-map green", &flipGreen_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "Leave OFF for glTF meshes and plain textures.\n"
            "Only enable if a normal-mapped surface ends up lit from the wrong side.");
    }
    ImGui::Checkbox("Center normal maps", &centerNormals_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "Re-center a normal map whose flat baseline strays from (128,128) -- a 'purple cast'\n"
            "DC lean that skews lighting (shoves a point light's lit disc off-center). Only acts\n"
            "when the average tilt exceeds ~1.7 deg, so clean/neutral maps are left untouched.");
    }

    ImGui::SeparatorText("Output");
    ImGui::Checkbox("Move into project after import", &moveIntoProject_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "On: meshes go to models/<name>/, texture sets and skies to textures/.\n"
            "Off: the converted files stay in import_staging/ next to their source.");
    }
    ImGui::EndPopup();
}

void ImportPanel::DrawToolbar()
{
    if (ImGui::Button("Rescan")) { Rescan(); }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Scan import_staging/ again. A .zip dropped there is unpacked into its own folder first.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Open folder"))
    {
        std::error_code ec;
        fs::create_directories(kStagingRoot, ec);
        const std::wstring dir = fs::absolute(kStagingRoot, ec).wstring();
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Open import_staging/ in Explorer."); }

    int newCount = 0;
    int changedCount = 0;
    for (const Item& it : items_)
    {
        if (!it.alreadyInProject) { ++newCount; }
        else if (it.importStatus == EditorAssetImportStatus::SourceNewer ||
                 it.importStatus == EditorAssetImportStatus::Incomplete)
        {
            ++changedCount;
        }
    }
    ImGui::SameLine(0.0f, 16.0f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%d staged   %d new   %d changed", static_cast<int>(items_.size()),
        newCount, changedCount);

    if (changedCount > 0)
    {
        ImGui::SameLine();
        ImGui::BeginDisabled(running_.load() || !reimportQueue_.empty());
        char reimportLabel[48];
        snprintf(reimportLabel, sizeof(reimportLabel), "Re-import changed (%d)", changedCount);
        if (ImGui::Button(reimportLabel))
        {
            for (const Item& it : items_)
            {
                if (it.alreadyInProject &&
                    (it.importStatus == EditorAssetImportStatus::SourceNewer ||
                     it.importStatus == EditorAssetImportStatus::Incomplete))
                {
                    reimportQueue_.push_back(it.path);
                }
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("Queue a full re-import of every CHANGED/MISSING item, one at a time.");
        }
    }

    // Right-aligned; the asterisk says a setting is off its default without opening the popup.
    const bool nonDefault = maxTextureSize_ != 2048 || highQuality_ || !useGpu_ || flipGreen_ ||
                            !centerNormals_ || !moveIntoProject_;
    const char* settingsLabel = nonDefault ? "Settings *###importSettingsButton" :
                                             "Settings###importSettingsButton";
    const float settingsW = ImGui::CalcTextSize("Settings *").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SameLine();
    const float avail = ImGui::GetContentRegionAvail().x;
    if (avail > settingsW) { ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - settingsW); }
    if (ImGui::Button(settingsLabel)) { ImGui::OpenPopup("##importSettings"); }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Texture encoding for every import (size, BC7 quality, GPU, normal-map fixes)\n"
                          "and where the converted output goes.");
    }
    DrawSettingsPopup();
}

void ImportPanel::DrawItemList()
{
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##importSearch", "Search staging...", search_, sizeof(search_));

    const char* kinds[] = { "All", "Mesh", "Texture", "Sky" };
    for (int k = 0; k < 4; ++k)
    {
        if (k > 0) { ImGui::SameLine(0.0f, 4.0f); }
        const bool on = kindFilter_ == k;
        if (on) { ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)); }
        if (ImGui::SmallButton(kinds[k])) { kindFilter_ = k; }
        if (on) { ImGui::PopStyleColor(); }
    }
    ImGui::Separator();

    std::string needle = search_;
    std::transform(needle.begin(), needle.end(), needle.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto visible = [&](const Item& it)
    {
        if (kindFilter_ == 1 && it.kind != Kind::Mesh) { return false; }
        if (kindFilter_ == 2 && it.kind != Kind::TextureSet) { return false; }
        if (kindFilter_ == 3 && it.kind != Kind::Skybox) { return false; }
        if (needle.empty()) { return true; }
        std::string name = it.name;
        std::transform(name.begin(), name.end(), name.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return name.find(needle) != std::string::npos;
    };

    int waiting = 0;
    int inProject = 0;
    for (const Item& it : items_)
    {
        if (!visible(it)) { continue; }
        ++(NeedsImport(it) ? waiting : inProject);
    }
    if (items_.empty())
    {
        ImGui::TextDisabled("import_staging/ is empty.");
        ImGui::TextWrapped("Drop glTF/GLB/OBJ folders, texture-set folders, .hdr skies or .zip "
                           "downloads there, then Rescan.");
        return;
    }

    ImGui::BeginChild("##importRows", ImVec2(0.0f, 0.0f), false);
    std::vector<std::string> order;  // visible rows top to bottom, for Shift+click ranges
    std::string clickedPath;
    bool clickedCtrl = false;
    bool clickedShift = false;
    const bool busy = running_.load();
    const float kindW = ImGui::CalcTextSize("mesh ").x;
    const auto drawRow = [&](const Item& it)
    {
        order.push_back(it.path);
        const bool selected = batch_.size() > 1 ?
            std::find(batch_.begin(), batch_.end(), it.path) != batch_.end() :
            it.path == selectedPath_;
        ImGui::PushID(it.path.c_str());
        // Text is placed from the CURSOR, not the item rect: Selectable widens its rect by half the
        // item spacing on both sides, past the child's clip, which cut "mesh" to "esh".
        const ImVec2 textPos = ImGui::GetCursorScreenPos();
        const float rowRight = textPos.x + ImGui::GetContentRegionAvail().x;
        if (ImGui::Selectable("##row", selected))
        {
            clickedPath = it.path;
            clickedCtrl = ImGui::GetIO().KeyCtrl;
            clickedShift = ImGui::GetIO().KeyShift;
        }
        if (revealPending_ && it.path == selectedPath_)
        {
            ImGui::SetScrollHereY(0.5f);
            revealPending_ = false;
        }
        const bool hovered = ImGui::IsItemHovered();

        // Status badge on the right for what needs doing (the "In project" header already says
        // the rest is current), the name clipped short of it.
        const bool importing = busy && it.path == activeItem_.path;
        const EditorAssetImportStatus shown =
            it.alreadyInProject ? it.importStatus : EditorAssetImportStatus::Staged;
        const char* badge = importing ? "importing..." : (NeedsImport(it) ? ImportStatusBadge(shown) : "");
        const ImVec4 badgeColor = importing ? ImVec4(0.55f, 0.80f, 1.0f, 1.0f) : ImportStatusColor(shown);
        const float badgeW = *badge ? ImGui::CalcTextSize(badge).x : 0.0f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText(textPos, ImGui::GetColorU32(KindColor(it.kind)), KindLabel(it.kind));
        if (*badge) { dl->AddText(ImVec2(rowRight - badgeW, textPos.y), ImGui::GetColorU32(badgeColor), badge); }
        const ImVec2 nameMin(textPos.x + kindW, textPos.y);
        const ImVec2 nameMax(rowRight - badgeW - (*badge ? 8.0f : 0.0f), textPos.y + ImGui::GetTextLineHeight());
        ImGui::RenderTextClipped(nameMin, nameMax, it.name.c_str(), nullptr, nullptr, ImVec2(0.0f, 0.0f));

        if (hovered)
        {
            ImGui::SetTooltip("%s\n%s\nSource: %s\nOutput: %s", it.meta.c_str(),
                ImportStatusHint(it.importStatus), it.path.c_str(), ProjectDest(it).c_str());
        }
        ImGui::PopID();
    };

    char header[64];
    snprintf(header, sizeof(header), "Needs import (%d)###needsImport", waiting);
    if (ImGui::CollapsingHeader(header, ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (waiting == 0) { ImGui::TextDisabled("Nothing new or changed."); }
        for (const Item& it : items_) { if (visible(it) && NeedsImport(it)) { drawRow(it); } }
    }
    snprintf(header, sizeof(header), "In project (%d)###inProject", inProject);
    if (revealPending_)
    {
        const Item* revealed = FindItem(selectedPath_);
        if (revealed && !NeedsImport(*revealed)) { ImGui::SetNextItemOpen(true); }
    }
    if (ImGui::CollapsingHeader(header))
    {
        for (const Item& it : items_) { if (visible(it) && !NeedsImport(it)) { drawRow(it); } }
    }
    ImGui::EndChild();

    // Selection, resolved after every visible row is known (a Shift range may run upwards).
    if (clickedPath.empty()) { return; }
    if (clickedShift && !rangeAnchor_.empty())
    {
        const auto a = std::find(order.begin(), order.end(), rangeAnchor_);
        const auto b = std::find(order.begin(), order.end(), clickedPath);
        if (a != order.end() && b != order.end())
        {
            batch_.assign(std::min(a, b), std::max(a, b) + 1);
            selectedPath_ = clickedPath;
            if (batch_.size() < 2) { batch_.clear(); }
            return;
        }
    }
    if (clickedCtrl)
    {
        if (batch_.empty() && !selectedPath_.empty()) { batch_.push_back(selectedPath_); }
        const auto at = std::find(batch_.begin(), batch_.end(), clickedPath);
        if (at != batch_.end()) { batch_.erase(at); }
        else { batch_.push_back(clickedPath); }
        if (batch_.size() == 1) { selectedPath_ = batch_.front(); batch_.clear(); }
        rangeAnchor_ = clickedPath;
        return;
    }
    batch_.clear();
    selectedPath_ = clickedPath;
    rangeAnchor_ = clickedPath;
}

void ImportPanel::DrawStatusBar()
{
    ImGui::Separator();
    const bool busy = running_.load();
    if (busy)
    {
        const int done = progressDone_.load();
        const int total = progressTotal_.load();
        char overlay[48];
        if (total > 0)
        {
            snprintf(overlay, sizeof(overlay), "%d / %d textures", done, total);
            ImGui::ProgressBar(static_cast<float>(done) / static_cast<float>(total),
                ImVec2(220.0f, 0.0f), overlay);
        }
        else
        {
            // Total not known yet (scanning, or a skybox with no staged textures): sweep.
            ImGui::ProgressBar(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(220.0f, 0.0f), "scanning...");
        }
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.55f, 0.80f, 1.0f, 1.0f), "%s", status_.c_str());
    }
    else if (!status_.empty())
    {
        ImGui::AlignTextToFramePadding();
        const ImVec4 statusColor = statusIsError_ ?
            ImVec4(1.00f, 0.42f, 0.34f, 1.0f) : ImVec4(0.50f, 0.85f, 0.50f, 1.0f);
        ImGui::TextColored(statusColor, "%s", status_.c_str());
        // The last import's LOD warnings, each with what to do (lodreport, the Mesh Editor's "LOD switching").
        if (!lodWarnings_.empty() && ImGui::TreeNode("##lodWarnings", "LOD warnings of the last import (%zu)", lodWarnings_.size()))
        {
            ImGui::PushTextWrapPos(0.0f);
            for (const std::string& w : lodWarnings_)
            {
                ImGui::Bullet();
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.00f, 0.62f, 0.16f, 1.0f), "%s", w.c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }
    else
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Drop asset folders, .hdr skies or .zip downloads into import_staging/.");
    }
    if (!reimportQueue_.empty())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("(%d more queued)", static_cast<int>(reimportQueue_.size()));
    }
}

bool ImportPanel::Draw(AssetRegistry& registry, bool* open)
{
    bool finished = false;
    PollImport(registry, finished);

    ImGui::SetNextWindowSize(ImVec2(980.0f, 560.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(640.0f, 320.0f), ImVec2(FLT_MAX, FLT_MAX));
    if (!ImGui::Begin("Import Assets", open))
    {
        ImGui::End();
        return finished;
    }

    if (!scanned_ || (!running_.load() && lastRegistryRevision_ != registry.Revision()))
    {
        Rescan();
        lastRegistryRevision_ = registry.Revision();
    }

    // Batch / "Re-import changed" queue pump — imports run one at a time, so start the
    // next queued item as soon as the worker is idle and fully joined.
    if (!running_.load() && !joinPending_ && !reimportQueue_.empty())
    {
        const std::string next = reimportQueue_.front();
        reimportQueue_.erase(reimportQueue_.begin());
        for (const Item& queued : items_)
        {
            if (queued.path == next)
            {
                BeginImport(queued, {}, true);
                break;
            }
        }
    }

    DrawToolbar();
    ImGui::Spacing();

    // --- List | details, the status bar pinned under both ----------------------------------------
    constexpr float kMinListWidth = 200.0f;
    constexpr float kMinDetailsWidth = 340.0f;
    constexpr float kSplitterWidth = 6.0f;
    const float statusH = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 2.0f;
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 area(avail.x, std::max(1.0f, avail.y - statusH));
    float listW = std::clamp(listWidth_, kMinListWidth,
        std::max(kMinListWidth, area.x - kMinDetailsWidth - kSplitterWidth));
    float detailsW = std::max(kMinDetailsWidth, area.x - listW - kSplitterWidth);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImRect splitterRect(
        ImVec2(origin.x + listW, origin.y),
        ImVec2(origin.x + listW + kSplitterWidth, origin.y + area.y));
    if (ImGui::SplitterBehavior(splitterRect, ImGui::GetID("##importSplitter"), ImGuiAxis_X,
            &listW, &detailsW, kMinListWidth, kMinDetailsWidth, 3.0f, 0.1f))
    {
        listWidth_ = listW;
    }

    ImGui::BeginChild("##importList", ImVec2(listW, area.y), true);
    DrawItemList();
    ImGui::EndChild();
    ImGui::SameLine(0.0f, kSplitterWidth);
    ImGui::BeginChild("##importDetails", ImVec2(0.0f, area.y), true);
    DrawDetails(registry);
    ImGui::EndChild();

    DrawStatusBar();

    ImGui::End();
    // "Recreate JSON + re-bake bin" is SYNCHRONOUS (no worker), so it flags the invalidation
    // itself — without this the running session kept serving the OLD mesh from MeshManager's
    // cache and placed instances never respawned (user-hit 2026-08-21).
    if (pendingInvalidate_) { finished = true; pendingInvalidate_ = false; }
    return finished;
}

#endif // WITH_EDITOR
