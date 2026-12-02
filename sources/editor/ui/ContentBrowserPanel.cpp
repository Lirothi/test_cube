#include "editor/ui/ContentBrowserPanel.h"
#include "ui/ImGuiRenderer.h" // R4.3: renderer.ImGui()
#if WITH_EDITOR

#include <algorithm>
#include <cfloat>
#include <cmath>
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

    EnsureIconAtlas(renderer, icons);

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

    DrawNavigationBar(registry, selectedAsset, action, requestNewCollection);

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

    DrawSources(registry, selectedAsset, uiRequest, requestNewCollection, icons, thumbs, workspaceSize);

    ImGui::SameLine(0.0f, kSplitterWidth);
    DrawAssetView(registry, selectedAsset, extensions, document, selectedObject, action, uiRequest,
        requestNewCollection, icons, thumbs, workspaceSize);

    ApplyUiRequest(registry, selectedAsset, uiRequest);
    DrawNewFolderModal(registry);
    DrawDeleteFolderModal(registry);
    DrawDeleteAssetModal(registry, selectedAsset);
    DrawMaterialFileModal(registry, selectedAsset, document, renderer);
    DrawMoveFailedModal();
    DrawNewCollectionModal(requestNewCollection);

    // Generate a bounded batch of the thumbnails requested above (no GPU stall
    // when nothing is queued). Runs while the editor is drawing, before the frame
    // is submitted, matching the icon-atlas load path above.
    thumbnails.ProcessPending(renderer);

    ImGui::End();
    return action;
}

// R21.3: Draw's phase -- the icon atlas, loaded on first use, and this frame's handle to it.
void ContentBrowserPanel::EnsureIconAtlas(Renderer& renderer, BrowserIconAtlas& icons)
{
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
}

// R21.3: Draw's phase -- the navigation bar (Import, history, Refresh, View Options, breadcrumbs, search, filters).
void ContentBrowserPanel::DrawNavigationBar(AssetRegistry& registry, EditorAssetId& selectedAsset,
    ContentBrowserAction& action, bool& requestNewCollection)
{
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
}

// R21.3: Draw's phase -- the Sources panel (favorites, collections, the folder tree).
void ContentBrowserPanel::DrawSources(AssetRegistry& registry, EditorAssetId& selectedAsset,
    ContentBrowserUiRequest& uiRequest, bool& requestNewCollection, const BrowserIconAtlas& icons,
    const ThumbnailProvider& thumbs, const ImVec2& workspaceSize)
{
    int collectionToDelete = -1;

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
}

// R21.3: Draw's phase -- the Asset View (the filtered entries, cached by their inputs; list or tiles).
void ContentBrowserPanel::DrawAssetView(AssetRegistry& registry, EditorAssetId& selectedAsset,
    const EditorExtensionRegistry& extensions, EditorSceneDocument& document, EditorObjectId selectedObject,
    ContentBrowserAction& action, ContentBrowserUiRequest& uiRequest, bool& requestNewCollection,
    const BrowserIconAtlas& icons, const ThumbnailProvider& thumbs, const ImVec2& workspaceSize)
{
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
}

#endif // WITH_EDITOR
