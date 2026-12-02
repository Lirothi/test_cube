#include "editor/ui/ContentBrowserPanel.h"
#include "core/logging/Log.h"
#include "ui/ImGuiRenderer.h" // R4.3: renderer.ImGui()
#if WITH_EDITOR

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "core/StringMatch.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "editor/EditorExtensionRegistry.h"
#include "editor/assets/AssetThumbnailCache.h"
#include "editor/ui/ContentBrowserInternal.h"
#include "rendering/core/Renderer.h"
#include "rendering/core/UploadBatch.h"
#include "imgui_internal.h"

namespace contentbrowser
{
    constexpr const char* kMaterialsPhysicalRoot = "data/materials";

    const EditorAssetRecord* FindById(const AssetRegistry& registry,
        const EditorAssetId& id)
    {
        if (id.key.empty())
        {
            return nullptr;
        }
        for (const EditorAssetRecord& record : registry.Assets())
        {
            if (record.id.type == id.type && record.id.key == id.key)
            {
                return &record;
            }
        }
        return nullptr;
    }

    bool SameAssetId(const EditorAssetId& a, const EditorAssetId& b)
    {
        return a.type == b.type && a.key == b.key;
    }

    bool ContainsAssetId(const std::vector<EditorAssetId>& assets,
        const EditorAssetId& id)
    {
        return std::find_if(assets.begin(), assets.end(),
            [&id](const EditorAssetId& candidate)
            {
                return SameAssetId(candidate, id);
            }) != assets.end();
    }

    void ToggleAssetId(std::vector<EditorAssetId>& assets,
        const EditorAssetId& id)
    {
        const auto it = std::find_if(assets.begin(), assets.end(),
            [&id](const EditorAssetId& candidate)
            {
                return SameAssetId(candidate, id);
            });
        if (it != assets.end())
        {
            assets.erase(it);
        }
        else
        {
            assets.push_back(id);
        }
    }

    bool ContainsFolderPath(const std::vector<std::string>& folders,
        const std::string& path)
    {
        return std::find(folders.begin(), folders.end(), path) != folders.end();
    }

    void ToggleFolderPath(std::vector<std::string>& folders,
        const std::string& path)
    {
        const auto it = std::find(folders.begin(), folders.end(), path);
        if (it != folders.end())
        {
            folders.erase(it);
        }
        else
        {
            folders.push_back(path);
        }
    }

    std::string LowerCopy(std::string text)
    {
        for (char& ch : text)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return text;
    }

    bool ContainsLower(const std::string& haystack, const std::string& lowerNeedle)
    {
        return textmatch::ContainsCaseInsensitive(haystack, lowerNeedle);
    }

    std::string TruncateLabel(const std::string& text, size_t maxChars)
    {
        if (text.size() <= maxChars)
        {
            return text;
        }
        if (maxChars <= 3)
        {
            return text.substr(0, maxChars);
        }
        return text.substr(0, maxChars - 3) + "...";
    }
} // namespace contentbrowser

// R21.3: the helpers live in namespace contentbrowser (ContentBrowserInternal.h), split by responsibility over
// ContentBrowser*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace contentbrowser;

ContentBrowserPanel::PersistentState ContentBrowserPanel::GetPersistentState() const
{
    PersistentState state;
    std::copy(std::begin(activeTypeFilters_), std::end(activeTypeFilters_), state.activeTypeFilters.begin());
    state.selectedFolder = selectedFolder_;
    state.includeSubfolders = includeSubfolders_;
    state.viewMode = viewMode_;
    state.sourcesWidth = sourcesWidth_;
    state.favoriteAssets = favoriteAssets_;
    state.favoriteFolders = favoriteFolders_;
    state.collections = collections_;
    return state;
}

void ContentBrowserPanel::SetPersistentState(const PersistentState& state)
{
    std::copy(state.activeTypeFilters.begin(), state.activeTypeFilters.end(), std::begin(activeTypeFilters_));
    selectedFolder_ = state.selectedFolder.empty() ? "/Game" : state.selectedFolder;
    syncFolderTreeToSelection_ = true; // reveal the restored folder on first draw
    folderHistory_.clear();
    folderHistoryIndex_ = 0;
    includeSubfolders_ = state.includeSubfolders;
    viewMode_ = state.viewMode == ViewMode::Tiles ? ViewMode::Tiles : ViewMode::List;
    if (std::isfinite(state.sourcesWidth))
    {
        sourcesWidth_ = std::clamp(state.sourcesWidth, 160.0f, 4096.0f);
    }
    favoriteAssets_ = state.favoriteAssets;
    favoriteFolders_ = state.favoriteFolders;
    collections_ = state.collections;
}

void ContentBrowserPanel::EnsureSelectedFolder(const AssetRegistry& registry)
{
    std::string fallback;
    if (registry.FindFolder("/Game"))
    {
        fallback = "/Game";
    }
    else if (!registry.Folders().empty())
    {
        fallback = registry.Folders().front().path;
    }

    bool resetHistory = false;
    if (selectedFolder_.empty() || !registry.FindFolder(selectedFolder_))
    {
        selectedFolder_ = fallback;
        resetHistory = true;
    }

    if (folderHistory_.empty())
    {
        if (!selectedFolder_.empty())
        {
            folderHistory_.push_back(selectedFolder_);
        }
        folderHistoryIndex_ = 0;
        return;
    }

    if (resetHistory)
    {
        folderHistory_.clear();
        if (!selectedFolder_.empty())
        {
            folderHistory_.push_back(selectedFolder_);
        }
        folderHistoryIndex_ = 0;
        return;
    }

    if (folderHistoryIndex_ >= folderHistory_.size())
    {
        folderHistoryIndex_ = folderHistory_.size() - 1;
    }

    if (selectedFolder_.empty() || registry.FindFolder(folderHistory_[folderHistoryIndex_]))
    {
        return;
    }

    folderHistory_.clear();
    if (!selectedFolder_.empty())
    {
        folderHistory_.push_back(selectedFolder_);
    }
    folderHistoryIndex_ = 0;
}

void ContentBrowserPanel::SelectFolder(const AssetRegistry& registry,
    const std::string& folderPath,
    bool addHistory)
{
    if (folderPath.empty() || !registry.FindFolder(folderPath))
    {
        return;
    }

    if (selectedFolder_ == folderPath)
    {
        if (folderHistory_.empty())
        {
            folderHistory_.push_back(folderPath);
            folderHistoryIndex_ = 0;
        }
        return;
    }

    selectedFolder_ = folderPath;
    if (!addHistory)
    {
        return;
    }

    if (!folderHistory_.empty() && folderHistoryIndex_ + 1 < folderHistory_.size())
    {
        folderHistory_.erase(folderHistory_.begin() + static_cast<std::ptrdiff_t>(folderHistoryIndex_ + 1),
            folderHistory_.end());
    }

    if (folderHistory_.empty() || folderHistory_.back() != folderPath)
    {
        folderHistory_.push_back(folderPath);
    }
    folderHistoryIndex_ = folderHistory_.size() - 1;
}

void ContentBrowserPanel::NavigateHistory(const AssetRegistry& registry, int delta)
{
    if (folderHistory_.empty() || delta == 0)
    {
        return;
    }

    const int current = static_cast<int>(folderHistoryIndex_);
    const int next = current + delta;
    if (next < 0 || next >= static_cast<int>(folderHistory_.size()))
    {
        return;
    }

    const std::string& target = folderHistory_[static_cast<size_t>(next)];
    if (!registry.FindFolder(target))
    {
        EnsureSelectedFolder(registry);
        return;
    }

    folderHistoryIndex_ = static_cast<size_t>(next);
    selectedFolder_ = target;
    syncFolderTreeToSelection_ = true; // reveal the history target in the Sources tree
}

void ContentBrowserPanel::NotifyAutoRefresh(double timeSec)
{
    lastAutoRefreshTimeSec_ = timeSec;
}

ContentBrowserAction ContentBrowserPanel::Draw(AssetRegistry& registry,
    EditorAssetId& selectedAsset,
    const EditorExtensionRegistry& extensions,
    EditorSceneDocument& document,
    EditorObjectId selectedObject,
    Renderer& renderer,
    AssetThumbnailCache& thumbnails,
    bool* open)
{
    CPU_SCOPE(ProfilerScopes::kContentBrowserDraw);
    ContentBrowserAction action;
    BrowserIconAtlas icons;
    const ThumbnailProvider thumbs{ &renderer, &thumbnails, registry.Revision() };
    thumbnails.BeginFrame(renderer);

    if (!iconAtlasTried_)
    {
        iconAtlasTried_ = true;
        renderer.WaitForPreviousFrame();
        UploadBatch uploads;
        if (uploads.Begin(&renderer))
        {
            Texture2D::CreateDesc desc;
            desc.path = L"textures/editor/content_browser_icons.png";
            desc.usage = Texture2D::Usage::AlbedoSRGB;
            iconAtlas_.emplace();
            iconAtlas_->SetMemTag(MemTag::Editor);
            iconAtlasReady_ = iconAtlas_->CreateFromFile(
                &renderer,
                uploads.CommandList(),
                desc,
                uploads.KeepAlive());
            uploads.SubmitAndWait(&renderer);
        }
    }

    if (iconAtlasReady_ && iconAtlas_)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = iconAtlas_->GetSrvFormat();
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = 1;
        renderer.ImGui().MarkTextureShaderReadable(iconAtlas_->GetResource());
        icons.texture =
            renderer.ImGui().CreateTextureId(iconAtlas_->GetResource(), srvDesc);
    }

    ImGui::SetNextWindowSize(ImVec2(760.0f, 480.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(520.0f, 320.0f),
        ImVec2(FLT_MAX, FLT_MAX));
    if (!ImGui::Begin("Content Browser", open))
    {
        ImGui::End();
        return action;
    }

    EnsureSelectedFolder(registry);
    ContentBrowserUiRequest uiRequest;
    bool requestNewCollection = false;
    int collectionToDelete = -1;

    const float navHeight = ImGui::GetFrameHeightWithSpacing() * 3.4f;
    ImGui::BeginChild("##navigationBar", ImVec2(0.0f, navHeight), true);
    ImGui::TextUnformatted("Navigation");
    ImGui::SameLine();
    if (ImGui::Button("Import"))
    {
        action.type = ContentBrowserAction::Type::OpenImportWindow;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Open the Import Assets window (import_staging/ -> engine-ready assets).");
    }
    ImGui::SameLine();
    const bool canGoBack = folderHistoryIndex_ > 0 && !folderHistory_.empty();
    ImGui::BeginDisabled(!canGoBack);
    if (ImGui::Button("<"))
    {
        NavigateHistory(registry, -1);
        selectedAsset = {};
    }
    ImGui::EndDisabled();
    if (!canGoBack && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("No previous folder.");
    }

    ImGui::SameLine();
    const bool canGoForward =
        !folderHistory_.empty() && folderHistoryIndex_ + 1 < folderHistory_.size();
    ImGui::BeginDisabled(!canGoForward);
    if (ImGui::Button(">"))
    {
        NavigateHistory(registry, 1);
        selectedAsset = {};
    }
    ImGui::EndDisabled();
    if (!canGoForward && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("No next folder.");
    }

    ImGui::SameLine();
    if (ImGui::Button("Refresh"))
    {
        registry.Refresh();
        EnsureSelectedFolder(registry);
    }
    ImGui::SameLine();
    if (ImGui::Button("View Options"))
    {
        ImGui::OpenPopup("##contentBrowserSettings");
    }
    ImGui::SameLine();
    ImGui::Checkbox("Include Subfolders##toolbar", &includeSubfolders_);
    if (ImGui::BeginPopup("##contentBrowserSettings"))
    {
        ImGui::TextUnformatted("View Options");
        ImGui::Separator();
        if (ImGui::MenuItem("List", nullptr, viewMode_ == ViewMode::List))
        {
            viewMode_ = ViewMode::List;
        }
        if (ImGui::MenuItem("Tiles", nullptr, viewMode_ == ViewMode::Tiles))
        {
            viewMode_ = ViewMode::Tiles;
        }
        DisabledMenuItemWithTooltip("Columns", "Column view is planned after the list and tile data model settles.");
        ImGui::Separator();
        if (ImGui::MenuItem("New Collection..."))
        {
            requestNewCollection = true;
        }
        ImGui::EndPopup();
    }

    const std::string breadcrumbRequest = DrawBreadcrumbBar(selectedFolder_);
    if (!breadcrumbRequest.empty())
    {
        SelectFolder(registry, breadcrumbRequest, true);
        selectedAsset = {};
        syncFolderTreeToSelection_ = true; // keep the Sources tree in step with the path bar
    }

    DrawSearchInputWithClear("##search", "Search assets...", searchBuffer_,
        sizeof(searchBuffer_), 220.0f);
    ImGui::SameLine();
    if (ImGui::Button("Filters"))
    {
        ImGui::OpenPopup("##contentBrowserFilters");
    }
    if (ImGui::BeginPopup("##contentBrowserFilters"))
    {
        ImGui::TextUnformatted("Asset Type Filters");
        ImGui::Separator();
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            if (ImGui::MenuItem(kTypeFilters[i].label, nullptr, activeTypeFilters_[i]))
            {
                activeTypeFilters_[i] = !activeTypeFilters_[i];
            }
        }
        if (AnyTypeFilterActive(activeTypeFilters_))
        {
            ImGui::Separator();
            if (ImGui::MenuItem("Clear Filters"))
            {
                ClearTypeFilters(activeTypeFilters_);
            }
        }
        ImGui::EndPopup();
    }
    DrawActiveFilterChips(activeTypeFilters_);
    ImGui::EndChild();

    ImGui::Separator();

    constexpr float kMinSourcesWidth = 160.0f;
    constexpr float kMinAssetViewWidth = 320.0f;
    constexpr float kSplitterWidth = 6.0f;
    const ImVec2 workspaceSize = ImGui::GetContentRegionAvail();
    const float maxSourcesWidth = std::max(kMinSourcesWidth,
        workspaceSize.x - kMinAssetViewWidth - kSplitterWidth);
    sourcesWidth_ = std::clamp(sourcesWidth_, kMinSourcesWidth, maxSourcesWidth);
    float assetViewWidth =
        std::max(kMinAssetViewWidth, workspaceSize.x - sourcesWidth_ - kSplitterWidth);

    const ImVec2 workspaceOrigin = ImGui::GetCursorScreenPos();
    const ImRect splitterRect(
        ImVec2(workspaceOrigin.x + sourcesWidth_, workspaceOrigin.y),
        ImVec2(workspaceOrigin.x + sourcesWidth_ + kSplitterWidth,
            workspaceOrigin.y + workspaceSize.y));
    ImGui::SplitterBehavior(splitterRect,
        ImGui::GetID("##sourcesAssetSplitter"),
        ImGuiAxis_X,
        &sourcesWidth_,
        &assetViewWidth,
        kMinSourcesWidth,
        kMinAssetViewWidth,
        3.0f,
        0.1f);

    std::optional<Profiler::ScopedCpu> drawSourcesScope(
        std::in_place, ProfilerScopes::kContentBrowserDrawSources);
    ImGui::BeginChild("##sourcesPanel",
        ImVec2(sourcesWidth_, workspaceSize.y),
        true);
    ImGui::TextUnformatted("Sources");
    DrawSearchInputWithClear("##sourceSearch", "Search folders...", sourceSearchBuffer_,
        sizeof(sourceSearchBuffer_), -1.0f);
    ImGui::Separator();

    const std::string sourceNeedle = LowerCopy(sourceSearchBuffer_);
    std::string favoriteFolderToRemove;
    EditorAssetId favoriteAssetToRemove;
    if (ImGui::CollapsingHeader("Favorites", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (favoriteFolders_.empty() && favoriteAssets_.empty())
        {
            ImGui::TextDisabled("No favorites.");
        }
        for (const std::string& folderPath : favoriteFolders_)
        {
            const EditorAssetFolder* folder = registry.FindFolder(folderPath);
            const std::string label = folder ? folder->name : folderPath;
            if (!sourceNeedle.empty() &&
                !ContainsLower(label, sourceNeedle) &&
                !ContainsLower(folderPath, sourceNeedle))
            {
                continue;
            }

            ImGui::PushID(folderPath.c_str());
            const BrowserIcon folderIcon =
                folder ? BrowserIcon::Folder : BrowserIcon::PreviewFailed;
            const std::string rowLabel =
                icons.IsReady() ?
                    std::string("   ") + label :
                    std::string("[DIR] ") + label;
            if (ImGui::Selectable(rowLabel.c_str(),
                    selectedFolder_ == folderPath && selectedAsset.key.empty()))
            {
                if (folder)
                {
                    SelectFolder(registry, folderPath, true);
                }
                selectedAsset = {};
            }
            DrawSourceRowIcon(icons, folderIcon);
            if (DrawReferenceRemovalMenu("Remove from Favorites"))
            {
                favoriteFolderToRemove = folderPath;
            }
            DrawFolderHoverHint(folder, folderPath, icons);
            ImGui::PopID();
        }
        for (const EditorAssetId& assetId : favoriteAssets_)
        {
            const EditorAssetRecord* record = registry.FindById(assetId);
            const std::string label = record ? record->displayName : assetId.key;
            if (!sourceNeedle.empty() &&
                !ContainsLower(label, sourceNeedle) &&
                (!record || !ContainsLower(record->virtualPath, sourceNeedle)))
            {
                continue;
            }

            ImGui::PushID(assetId.key.c_str());
            const BrowserIcon assetIcon =
                record ? IconForAsset(record->id.type) : BrowserIcon::PreviewFailed;
            const std::string rowLabel =
                icons.IsReady() && assetIcon != BrowserIcon::None ?
                    std::string("   ") + label :
                    std::string(AssetTypeBadge(assetId.type)) + " " + label;
            if (ImGui::Selectable(rowLabel.c_str(), SameAssetId(selectedAsset, assetId)))
            {
                selectedAsset = assetId;
            }
            DrawSourceRowIcon(icons, assetIcon);
            if (DrawReferenceRemovalMenu("Remove from Favorites"))
            {
                favoriteAssetToRemove = assetId;
            }
            DrawAssetHoverHint(record, assetId, icons, thumbs);
            ImGui::PopID();
        }
    }
    if (!favoriteFolderToRemove.empty())
    {
        const auto it = std::find(favoriteFolders_.begin(),
            favoriteFolders_.end(),
            favoriteFolderToRemove);
        if (it != favoriteFolders_.end())
        {
            favoriteFolders_.erase(it);
        }
    }
    if (!favoriteAssetToRemove.key.empty())
    {
        const auto it = std::find_if(favoriteAssets_.begin(),
            favoriteAssets_.end(),
            [&favoriteAssetToRemove](const EditorAssetId& id)
            {
                return SameAssetId(id, favoriteAssetToRemove);
            });
        if (it != favoriteAssets_.end())
        {
            favoriteAssets_.erase(it);
        }
    }

    if (ImGui::SmallButton("+##newCollection"))
    {
        requestNewCollection = true;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("New Collection");
    }
    ImGui::SameLine();
    const bool collectionsOpen =
        ImGui::CollapsingHeader("Collections", ImGuiTreeNodeFlags_DefaultOpen);
    if (collectionsOpen)
    {
        if (collections_.empty())
        {
            ImGui::TextDisabled("No collections.");
        }
        for (size_t collectionIndex = 0;
             collectionIndex < collections_.size();
             ++collectionIndex)
        {
            ContentBrowserCollection& collection = collections_[collectionIndex];
            ImGui::PushID(static_cast<int>(collectionIndex));
            const bool collectionOpen =
                ImGui::TreeNodeEx(collection.name.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
            if (ImGui::BeginPopupContextItem())
            {
                if (ImGui::MenuItem("Delete Collection"))
                {
                    collectionToDelete = static_cast<int>(collectionIndex);
                }
                ImGui::EndPopup();
            }

            if (collectionOpen)
            {
                std::string collectionFolderToRemove;
                EditorAssetId collectionAssetToRemove;
                if (collection.folders.empty() && collection.assets.empty())
                {
                    ImGui::TextDisabled("Empty");
                }
                for (const std::string& folderPath : collection.folders)
                {
                    const EditorAssetFolder* folder = registry.FindFolder(folderPath);
                    const std::string label = folder ? folder->name : folderPath;
                    ImGui::PushID(folderPath.c_str());
                    const BrowserIcon folderIcon =
                        folder ? BrowserIcon::Folder : BrowserIcon::PreviewFailed;
                    const std::string rowLabel =
                        icons.IsReady() ?
                            std::string("   ") + label :
                            std::string("[DIR] ") + label;
                    if (ImGui::Selectable(rowLabel.c_str(),
                            selectedFolder_ == folderPath && selectedAsset.key.empty()))
                    {
                        if (folder)
                        {
                            SelectFolder(registry, folderPath, true);
                        }
                        selectedAsset = {};
                    }
                    DrawSourceRowIcon(icons, folderIcon);
                    if (DrawReferenceRemovalMenu("Remove from Collection"))
                    {
                        collectionFolderToRemove = folderPath;
                    }
                    DrawFolderHoverHint(folder, folderPath, icons);
                    ImGui::PopID();
                }
                for (const EditorAssetId& assetId : collection.assets)
                {
                    const EditorAssetRecord* record = registry.FindById(assetId);
                    const std::string label = record ? record->displayName : assetId.key;
                    ImGui::PushID(assetId.key.c_str());
                    const BrowserIcon assetIcon =
                        record ? IconForAsset(record->id.type) : BrowserIcon::PreviewFailed;
                    const std::string rowLabel =
                        icons.IsReady() && assetIcon != BrowserIcon::None ?
                            std::string("   ") + label :
                            std::string(AssetTypeBadge(assetId.type)) + " " + label;
                    if (ImGui::Selectable(rowLabel.c_str(), SameAssetId(selectedAsset, assetId)))
                    {
                        selectedAsset = assetId;
                    }
                    DrawSourceRowIcon(icons, assetIcon);
                    if (DrawReferenceRemovalMenu("Remove from Collection"))
                    {
                        collectionAssetToRemove = assetId;
                    }
                    DrawAssetHoverHint(record, assetId, icons, thumbs);
                    ImGui::PopID();
                }
                if (!collectionFolderToRemove.empty())
                {
                    const auto it = std::find(collection.folders.begin(),
                        collection.folders.end(),
                        collectionFolderToRemove);
                    if (it != collection.folders.end())
                    {
                        collection.folders.erase(it);
                    }
                }
                if (!collectionAssetToRemove.key.empty())
                {
                    const auto it = std::find_if(collection.assets.begin(),
                        collection.assets.end(),
                        [&collectionAssetToRemove](const EditorAssetId& id)
                        {
                            return SameAssetId(id, collectionAssetToRemove);
                        });
                    if (it != collection.assets.end())
                    {
                        collection.assets.erase(it);
                    }
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    if (collectionToDelete >= 0)
    {
        collections_.erase(collections_.begin() + collectionToDelete);
    }

    ImGui::SeparatorText("Folders");
    if (const EditorAssetFolder* root = registry.FindFolder("/Game"))
    {
        DrawFolderTree(registry,
            *root,
            selectedFolder_,
            sourceSearchBuffer_,
            uiRequest,
            favoriteFolders_,
            collections_,
            requestNewCollection,
            icons,
            syncFolderTreeToSelection_);
    }
    else
    {
        ImGui::TextDisabled("No content roots.");
    }
    syncFolderTreeToSelection_ = false; // one-shot: applied for exactly one tree pass
    ImGui::EndChild();
    drawSourcesScope.reset();

    ImGui::SameLine(0.0f, kSplitterWidth);
    ImGui::BeginChild("##assetView",
        ImVec2(0.0f, workspaceSize.y),
        false);

    {
        std::optional<Profiler::ScopedCpu> buildVisibleEntriesScope(
            std::in_place, ProfilerScopes::kContentBrowserBuildVisibleEntries);

        // Rebuild the filtered folder/asset lists only when an input actually
        // changed. In steady state this skips the full-registry scan in
        // SearchInFolder and the per-child-folder rescans in
        // FolderMatchesAssetViewFilter entirely. The cached pointers reference
        // registry-owned storage, which Refresh reallocates, so the revision
        // (bumped by every Refresh) is part of the key and invalidates them.
        const std::uint64_t revision = registry.Revision();
        const bool cacheHit = assetViewCacheValid_ &&
            assetViewCacheRevision_ == revision &&
            assetViewCacheIncludeSubfolders_ == includeSubfolders_ &&
            assetViewCacheFolder_ == selectedFolder_ &&
            assetViewCacheSearch_ == searchBuffer_ &&
            std::equal(std::begin(activeTypeFilters_), std::end(activeTypeFilters_),
                assetViewCacheTypeFilters_.begin());
        if (!cacheHit)
        {
            visibleFolders_.clear();
            visibleAssets_.clear();

            if (const EditorAssetFolder* selectedFolder = registry.FindFolder(selectedFolder_))
            {
                for (const std::string& childPath : selectedFolder->childPaths)
                {
                    const EditorAssetFolder* child = registry.FindFolder(childPath);
                    if (child && FolderMatchesAssetViewFilter(registry, *child,
                            searchBuffer_, activeTypeFilters_))
                    {
                        visibleFolders_.push_back(child);
                    }
                }
            }

            const std::vector<const EditorAssetRecord*> assetCandidates =
                registry.SearchInFolder(selectedFolder_, includeSubfolders_,
                    searchBuffer_, EditorAssetType::Unknown);
            for (const EditorAssetRecord* record : assetCandidates)
            {
                if (record && MatchesActiveTypeFilters(*record, activeTypeFilters_) &&
                    !IsHiddenSourceGeometry(*record))
                {
                    visibleAssets_.push_back(record);
                }
            }

            assetViewCacheValid_ = true;
            assetViewCacheRevision_ = revision;
            assetViewCacheIncludeSubfolders_ = includeSubfolders_;
            assetViewCacheFolder_ = selectedFolder_;
            assetViewCacheSearch_ = searchBuffer_;
            std::copy(std::begin(activeTypeFilters_), std::end(activeTypeFilters_),
                assetViewCacheTypeFilters_.begin());
        }
    }

    const std::vector<const EditorAssetFolder*>& visibleFolders = visibleFolders_;
    const std::vector<const EditorAssetRecord*>& visibleAssets = visibleAssets_;

    std::optional<Profiler::ScopedCpu> drawAssetViewScope(
        std::in_place, ProfilerScopes::kContentBrowserDrawAssetView);
    const size_t visibleEntryCount = visibleFolders.size() + visibleAssets.size();

    ImGui::TextUnformatted("Asset View");
    ImGui::SameLine();
    ImGui::TextDisabled("%d entries (%d folders, %d assets) | %s",
        static_cast<int>(visibleEntryCount),
        static_cast<int>(visibleFolders.size()),
        static_cast<int>(visibleAssets.size()),
        selectedFolder_.empty() ? "(none)" : selectedFolder_.c_str());
    if (ImGui::GetTime() - lastAutoRefreshTimeSec_ < 4.0)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Auto-refreshed");
    }
    if (const EditorAssetRecord* selectedRecord = FindById(registry, selectedAsset))
    {
        //const std::string selectedLabel = TruncateLabel(selectedRecord->displayName, 48);
        //ImGui::TextDisabled("Selected: %s", selectedLabel.c_str());
    }

    if (visibleEntryCount == 0)
    {
        ImGui::TextDisabled("No entries match the current folder, search, and filters.");
        if (AnyTypeFilterActive(activeTypeFilters_))
        {
            ImGui::TextDisabled("Active type filters are limiting results.");
        }
    }
    else
    {
        if (viewMode_ == ViewMode::Tiles)
        {
            DrawTileAssetView(visibleFolders,
                visibleAssets,
                selectedAsset,
                extensions,
                action,
                uiRequest,
                document,
                selectedObject,
                favoriteAssets_,
                favoriteFolders_,
                collections_,
                requestNewCollection,
                icons,
                thumbs);
        }
        else
        {
            DrawListAssetView(visibleFolders,
                visibleAssets,
                selectedAsset,
                extensions,
                action,
                uiRequest,
                document,
                selectedObject,
                favoriteAssets_,
                favoriteFolders_,
                collections_,
                requestNewCollection,
                icons,
                thumbs);
        }
    }
    if (ImGui::BeginPopupContextWindow("##assetViewContext",
            ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
    {
        DrawEmptySpaceContextMenu(selectedFolder_, uiRequest);
        ImGui::EndPopup();
    }
    ImGui::EndChild();
    drawAssetViewScope.reset();

    if (uiRequest.type == ContentBrowserRequestType::SelectFolder)
    {
        SelectFolder(registry, uiRequest.folderPath, true);
        selectedAsset = {};
        if (uiRequest.syncTree)
        {
            syncFolderTreeToSelection_ = true; // expand + reveal in the Sources tree next frame
        }
    }
    else if (uiRequest.type == ContentBrowserRequestType::Refresh)
    {
        registry.Refresh();
        EnsureSelectedFolder(registry);
    }
    else if (uiRequest.type == ContentBrowserRequestType::NewFolder)
    {
        newFolderParent_ = uiRequest.folderPath;
        newFolderName_[0] = '\0';
        folderOperationMessage_.clear();
        ImGui::OpenPopup("New Folder###ContentBrowserNewFolder");
    }
    else if (uiRequest.type == ContentBrowserRequestType::DeleteFolder)
    {
        deleteFolderTarget_ = uiRequest.folderPath;
        folderOperationMessage_.clear();
        ImGui::OpenPopup("Delete Empty Folder###ContentBrowserDeleteFolder");
    }
    else if (uiRequest.type == ContentBrowserRequestType::DeleteAsset)
    {
        deleteAssetTarget_ = uiRequest.asset;
        deleteAssetPath_ = uiRequest.assetPath.empty() ? uiRequest.asset.key : uiRequest.assetPath;
        folderOperationMessage_.clear();
        ImGui::OpenPopup("Delete File###ContentBrowserDeleteAsset");
    }
    else if (uiRequest.type == ContentBrowserRequestType::CreateMaterial ||
        uiRequest.type == ContentBrowserRequestType::DuplicateMaterial ||
        uiRequest.type == ContentBrowserRequestType::RenameMaterial)
    {
        materialFileOperation_ = uiRequest.type == ContentBrowserRequestType::CreateMaterial
            ? MaterialFileOperation::Create
            : uiRequest.type == ContentBrowserRequestType::DuplicateMaterial
                ? MaterialFileOperation::Duplicate
                : MaterialFileOperation::Rename;
        materialFileSourcePath_ = uiRequest.assetPath;
        materialOriginalName_ = uiRequest.asset.key;
        materialOperationMessage_.clear();
        materialRenameReferences_.clear();
        materialRenameScanFailures_.clear();

        std::string defaultName = "new_material";
        if (materialFileOperation_ == MaterialFileOperation::Duplicate)
        {
            defaultName = fs::path(materialFileSourcePath_).stem().string() + "_copy";
        }
        else if (materialFileOperation_ == MaterialFileOperation::Rename)
        {
            defaultName = materialOriginalName_;
            const MaterialReferenceScan scan = ScanMaterialReferences(materialOriginalName_);
            materialRenameReferences_ = scan.references;
            materialRenameScanFailures_ = scan.failures;
        }
        std::snprintf(materialName_, sizeof(materialName_), "%s", defaultName.c_str());
        ImGui::OpenPopup("Material File Operation###ContentBrowserMaterialFileOperation");
    }
    else if (uiRequest.type == ContentBrowserRequestType::MoveAsset)
    {
        // Validate + execute. The drop tooltip already filtered the cheap refusals; this is the
        // authoritative pass (target mapping, indexability under the target root, collisions).
        const fs::path source(uiRequest.asset.key);
        const fs::path fileName = source.filename();
        fs::path targetDir;
        std::string reason;
        if (!TryMapVirtualFolderToPhysical(uiRequest.folderPath, targetDir, reason))
        {
        }
        else if (!registry.IsFileIndexedUnder(uiRequest.folderPath, fileName.string()))
        {
            reason = "This file type is not shown under " + uiRequest.folderPath +
                " — moving it there would hide it from the Content Browser.";
        }
        else
        {
            std::error_code ec;
            const fs::path destination = targetDir / fileName;
            if (!fs::is_regular_file(source, ec))
            {
                reason = "Source file no longer exists: " + source.generic_string();
            }
            else if (fs::exists(destination, ec))
            {
                reason = "A file with that name already exists in the target folder.";
            }
            else
            {
                fs::rename(source, destination, ec);
                if (ec) // cross-volume rename — fall back to copy + delete
                {
                    ec.clear();
                    fs::copy_file(source, destination, ec);
                    if (!ec) { fs::remove(source, ec); }
                }
                if (ec)
                {
                    reason = "Move failed: " + ec.message();
                }
            }
        }

        if (reason.empty())
        {
            registry.Refresh();
            EnsureSelectedFolder(registry);
            selectedAsset = {}; // the record id (its path) changed
        }
        else
        {
            folderOperationMessage_ = reason;
            ImGui::OpenPopup("Move Failed###ContentBrowserMoveFailed");
        }
    }

    if (ImGui::BeginPopupModal("New Folder###ContentBrowserNewFolder",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::Text("Parent: %s", newFolderParent_.c_str());
        ImGui::InputText("Name", newFolderName_, sizeof(newFolderName_));
        if (!folderOperationMessage_.empty())
        {
            ImGui::TextWrapped("%s", folderOperationMessage_.c_str());
        }

        if (ImGui::Button("Create"))
        {
            std::string reason;
            fs::path parentPhysical;
            if (!ValidateFolderName(newFolderName_, reason))
            {
                folderOperationMessage_ = reason;
            }
            else if (!TryMapVirtualFolderToPhysical(newFolderParent_, parentPhysical, reason))
            {
                folderOperationMessage_ = reason;
            }
            else
            {
                std::error_code ec;
                if (!fs::is_directory(parentPhysical, ec))
                {
                    folderOperationMessage_ = "Parent physical folder does not exist.";
                }
                else
                {
                    const fs::path target = (parentPhysical / newFolderName_).lexically_normal();
                    if (fs::exists(target, ec))
                    {
                        folderOperationMessage_ = "A file or folder with that name already exists.";
                    }
                    else if (!fs::create_directory(target, ec))
                    {
                        folderOperationMessage_ = ec ? ec.message() : "Folder could not be created.";
                    }
                    else
                    {
                        const std::string newVirtualFolder =
                            JoinVirtualPath(newFolderParent_, newFolderName_);
                        registry.Refresh();
                        SelectFolder(registry, newVirtualFolder, true);
                        folderOperationMessage_.clear();
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            folderOperationMessage_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Delete Empty Folder###ContentBrowserDeleteFolder",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextWrapped("Delete empty folder?");
        ImGui::Text("Folder: %s", deleteFolderTarget_.c_str());
        if (!folderOperationMessage_.empty())
        {
            ImGui::TextWrapped("%s", folderOperationMessage_.c_str());
        }

        if (ImGui::Button("Delete"))
        {
            std::string reason;
            fs::path physicalPath;
            if (IsWritableRootFolder(deleteFolderTarget_) || deleteFolderTarget_ == "/Game")
            {
                folderOperationMessage_ = "Content roots cannot be deleted.";
            }
            else if (!IsPhysicalFolderEmpty(deleteFolderTarget_, reason))
            {
                folderOperationMessage_ = reason;
            }
            else if (!TryMapVirtualFolderToPhysical(deleteFolderTarget_, physicalPath, reason))
            {
                folderOperationMessage_ = reason;
            }
            else
            {
                std::error_code ec;
                if (!fs::remove(physicalPath, ec))
                {
                    folderOperationMessage_ = ec ? ec.message() : "Folder could not be deleted.";
                }
                else
                {
                    const std::string parentFolder = ParentVirtualPath(deleteFolderTarget_);
                    registry.Refresh();
                    SelectFolder(registry, parentFolder.empty() ? "/Game" : parentFolder, true);
                    folderOperationMessage_.clear();
                    ImGui::CloseCurrentPopup();
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            folderOperationMessage_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Delete File###ContentBrowserDeleteAsset",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextWrapped("Delete this file from disk? This cannot be undone.");
        ImGui::Text("File: %s", deleteAssetPath_.c_str());
        if (!folderOperationMessage_.empty())
        {
            ImGui::TextWrapped("%s", folderOperationMessage_.c_str());
        }

        if (ImGui::Button("Delete"))
        {
            std::error_code ec;
            const fs::path target(deleteAssetPath_);
            if (!fs::is_regular_file(target, ec))
            {
                folderOperationMessage_ = "File no longer exists.";
            }
            else if (!fs::remove(target, ec))
            {
                folderOperationMessage_ = ec ? ec.message() : "File could not be deleted.";
            }
            else
            {
                if (selectedAsset.type == deleteAssetTarget_.type &&
                    selectedAsset.key == deleteAssetTarget_.key)
                {
                    selectedAsset = {};
                }
                registry.Refresh();
                EnsureSelectedFolder(registry);
                folderOperationMessage_.clear();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            folderOperationMessage_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Material File Operation###ContentBrowserMaterialFileOperation",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        const char* title = materialFileOperation_ == MaterialFileOperation::Create
            ? "Create New Material"
            : materialFileOperation_ == MaterialFileOperation::Duplicate
                ? "Duplicate Material"
                : "Rename Material";
        const char* commitLabel = materialFileOperation_ == MaterialFileOperation::Create
            ? "Create"
            : materialFileOperation_ == MaterialFileOperation::Duplicate
                ? "Duplicate"
                : "Rename Anyway";
        const auto completeMaterialFileOperation = [&](const std::string& name)
        {
            // AssetRegistry refresh makes the new file visible in the browser, but the runtime
            // material manager has its own preset registry populated at level load. Register
            // this one immediately so assigning a just-created duplicate does not leave its
            // renderable without material data until the next application launch.
            if (MaterialDataManager* materials = renderer.GetMaterialDataManager())
            {
                const fs::path path = fs::path(kMaterialsPhysicalRoot) / (name + ".json");
                if (!materials->LoadPresetFromFile(path.wstring()))
                {
                    LOG_ERROR(logging::LogCategory::Editor,
                              "material file {} was created but could not be registered at runtime", path.wstring());
                }
            }
            registry.Refresh();
            EnsureSelectedFolder(registry);
            selectedAsset = { EditorAssetType::MaterialPreset, name };
            materialFileOperation_ = MaterialFileOperation::None;
            materialFileSourcePath_.clear();
            materialOriginalName_.clear();
            materialOperationMessage_.clear();
            materialRenameReferences_.clear();
            materialRenameScanFailures_.clear();
            ImGui::CloseCurrentPopup();
        };
        ImGui::TextUnformatted(title);
        if (materialFileOperation_ == MaterialFileOperation::Duplicate)
        {
            ImGui::TextDisabled("Source: %s", materialFileSourcePath_.c_str());
        }
        else if (materialFileOperation_ == MaterialFileOperation::Rename)
        {
            ImGui::TextDisabled("Source: %s", materialFileSourcePath_.c_str());
            if (!materialRenameReferences_.empty())
            {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f),
                    "Warning: %d level/mesh file(s) reference '%s'.",
                    static_cast<int>(materialRenameReferences_.size()),
                    materialOriginalName_.c_str());
                ImGui::TextWrapped(
                    "Rename Anyway leaves these references unchanged. Rename and Replace updates every scanned material/slot reference.");
                const size_t listed = std::min<size_t>(materialRenameReferences_.size(), 8);
                for (size_t index = 0; index < listed; ++index)
                {
                    ImGui::BulletText("%s", materialRenameReferences_[index].c_str());
                }
                if (listed < materialRenameReferences_.size())
                {
                    ImGui::TextDisabled("... and %d more.",
                        static_cast<int>(materialRenameReferences_.size() - listed));
                }
            }
            if (!materialRenameScanFailures_.empty())
            {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
                    "Could not fully scan %d JSON file(s); inspect references manually.",
                    static_cast<int>(materialRenameScanFailures_.size()));
            }
        }

        ImGui::InputText("Material Name", materialName_, sizeof(materialName_));
        ImGui::TextDisabled("Creates data/materials/<name>.json");
        if (!materialOperationMessage_.empty())
        {
            ImGui::TextWrapped("%s", materialOperationMessage_.c_str());
        }

        if (ImGui::Button(commitLabel))
        {
            std::string reason;
            if (!ValidateMaterialName(materialName_, reason))
            {
                materialOperationMessage_ = reason;
            }
            else
            {
                const std::string name(materialName_);
                const fs::path root(kMaterialsPhysicalRoot);
                const fs::path destination = root / (name + ".json");
                std::error_code error;
                bool success = false;
                if (materialFileOperation_ == MaterialFileOperation::Create)
                {
                    if (!fs::is_directory(root, error) && !fs::create_directories(root, error))
                    {
                        reason = error ? error.message() : "Material directory could not be created.";
                    }
                    else if (fs::exists(destination, error))
                    {
                        reason = "A material with that name already exists.";
                    }
                    else
                    {
                        std::ofstream output(destination, std::ios::trunc);
                        output << MakeDefaultMaterialTemplate().dump(2) << '\n';
                        if (!output)
                        {
                            reason = "Material template could not be written.";
                        }
                        else
                        {
                            success = true;
                        }
                    }
                }
                else if (materialFileOperation_ == MaterialFileOperation::Duplicate)
                {
                    const fs::path source(materialFileSourcePath_);
                    if (!fs::is_regular_file(source, error))
                    {
                        reason = "Source material file no longer exists.";
                    }
                    else if (fs::exists(destination, error))
                    {
                        reason = "A material with that name already exists.";
                    }
                    else if (!fs::copy_file(source, destination, fs::copy_options::none, error))
                    {
                        reason = error ? error.message() : "Material could not be duplicated.";
                    }
                    else
                    {
                        success = true;
                    }
                }
                else if (materialFileOperation_ == MaterialFileOperation::Rename)
                {
                    const fs::path source(materialFileSourcePath_);
                    if (name == materialOriginalName_)
                    {
                        reason = "The material name is unchanged.";
                    }
                    else if (!fs::is_regular_file(source, error))
                    {
                        reason = "Source material file no longer exists.";
                    }
                    else if (fs::exists(destination, error))
                    {
                        reason = "A material with that name already exists.";
                    }
                    else
                    {
                        fs::rename(source, destination, error);
                        if (error)
                        {
                            reason = error.message();
                        }
                        else
                        {
                            success = true;
                        }
                    }
                }

                if (success)
                {
                    completeMaterialFileOperation(name);
                }
                else
                {
                    materialOperationMessage_ = reason.empty()
                        ? "Material file operation failed."
                        : reason;
                }
            }
        }
        if (materialFileOperation_ == MaterialFileOperation::Rename)
        {
            ImGui::SameLine();
            const bool canReplaceReferences = materialRenameScanFailures_.empty();
            ImGui::BeginDisabled(!canReplaceReferences);
            const bool renameAndReplace = ImGui::Button("Rename and Replace");
            ImGui::EndDisabled();
            if (!canReplaceReferences && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip(
                    "One or more level/mesh JSON files could not be scanned, so references cannot be replaced safely.");
            }
            if (renameAndReplace)
            {
                std::string reason;
                if (!ValidateMaterialName(materialName_, reason))
                {
                    materialOperationMessage_ = reason;
                }
                else
                {
                    const std::string name(materialName_);
                    if (name == materialOriginalName_)
                    {
                        materialOperationMessage_ = "The material name is unchanged.";
                    }
                    else if (RenameMaterialAndReplaceReferences(
                        fs::path(materialFileSourcePath_),
                        fs::path(kMaterialsPhysicalRoot) / (name + ".json"),
                        materialOriginalName_, name, materialRenameReferences_, reason))
                    {
                        ReplaceMaterialReferencesInOpenDocument(document,
                            materialOriginalName_, name);
                        completeMaterialFileOperation(name);
                    }
                    else
                    {
                        materialOperationMessage_ = reason.empty()
                            ? "Material rename and replacement failed."
                            : reason;
                    }
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            materialFileOperation_ = MaterialFileOperation::None;
            materialFileSourcePath_.clear();
            materialOriginalName_.clear();
            materialOperationMessage_.clear();
            materialRenameReferences_.clear();
            materialRenameScanFailures_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Move Failed###ContentBrowserMoveFailed",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextWrapped("%s", folderOperationMessage_.c_str());
        if (ImGui::Button("OK"))
        {
            folderOperationMessage_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (requestNewCollection)
    {
        newCollectionName_[0] = '\0';
        collectionOperationMessage_.clear();
        ImGui::OpenPopup("New Collection###ContentBrowserNewCollection");
    }
    if (ImGui::BeginPopupModal("New Collection###ContentBrowserNewCollection",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::InputText("Name", newCollectionName_, sizeof(newCollectionName_));
        if (!collectionOperationMessage_.empty())
        {
            ImGui::TextWrapped("%s", collectionOperationMessage_.c_str());
        }
        if (ImGui::Button("Create"))
        {
            std::string name(newCollectionName_);
            const size_t first = name.find_first_not_of(" \t");
            const size_t last = name.find_last_not_of(" \t");
            if (first == std::string::npos)
            {
                collectionOperationMessage_ = "Collection name cannot be empty.";
            }
            else
            {
                name = name.substr(first, last - first + 1);
                const bool duplicate = std::any_of(collections_.begin(), collections_.end(),
                    [&name](const ContentBrowserCollection& collection)
                    {
                        return LowerCopy(collection.name) == LowerCopy(name);
                    });
                if (duplicate)
                {
                    collectionOperationMessage_ = "A collection with that name already exists.";
                }
                else
                {
                    ContentBrowserCollection collection;
                    collection.name = std::move(name);
                    collections_.push_back(std::move(collection));
                    collectionOperationMessage_.clear();
                    ImGui::CloseCurrentPopup();
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            collectionOperationMessage_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Generate a bounded batch of the thumbnails requested above (no GPU stall
    // when nothing is queued). Runs while the editor is drawing, before the frame
    // is submitted, matching the icon-atlas load path above.
    thumbnails.ProcessPending(renderer);

    ImGui::End();
    return action;
}

#endif // WITH_EDITOR
