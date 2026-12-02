#include "editor/ui/ContentBrowserInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "editor/EditorExtensionRegistry.h"

// R21.3: what the Content Browser's panes show: the Sources folder tree, the breadcrumbs, the asset view as a list
// and as tiles.
namespace contentbrowser
{
    bool ShouldShowFolder(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        const std::string& sourceSearch)
    {
        if (sourceSearch.empty())
        {
            return true;
        }

        bool exclude = false;
        std::string needle = sourceSearch;
        if (needle.size() > 1 && needle.front() == '-')
        {
            exclude = true;
            needle.erase(needle.begin());
        }
        needle = LowerCopy(needle);
        if (needle.empty())
        {
            return true;
        }

        const bool selfMatches =
            ContainsLower(folder.name, needle) || ContainsLower(folder.path, needle);
        if (exclude)
        {
            return !selfMatches;
        }
        if (selfMatches)
        {
            return true;
        }

        for (const std::string& childPath : folder.childPaths)
        {
            const EditorAssetFolder* child = registry.FindFolder(childPath);
            if (child && ShouldShowFolder(registry, *child, sourceSearch))
            {
                return true;
            }
        }
        return false;
    }

    void DrawFolderTree(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        const std::string& selectedFolder,
        const std::string& sourceSearch,
        ContentBrowserUiRequest& request,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection,
        const BrowserIconAtlas& icons,
        bool syncToSelection)
    {
        if (!ShouldShowFolder(registry, folder, sourceSearch))
        {
            return;
        }

        // Sync pass (navigation happened outside the tree): force-open every ancestor of the
        // selected folder so the selection is visible, and scroll it into view below.
        const bool isAncestorOfSelection =
            selectedFolder.size() > folder.path.size() &&
            selectedFolder.compare(0, folder.path.size(), folder.path) == 0 &&
            selectedFolder[folder.path.size()] == '/';
        if (syncToSelection && isAncestorOfSelection)
        {
            ImGui::SetNextItemOpen(true);
        }

        ImGuiTreeNodeFlags flags =
            ImGuiTreeNodeFlags_OpenOnArrow |
            ImGuiTreeNodeFlags_OpenOnDoubleClick |
            ImGuiTreeNodeFlags_SpanFullWidth;
        if (folder.childPaths.empty())
        {
            flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
        }
        if (selectedFolder == folder.path)
        {
            flags |= ImGuiTreeNodeFlags_Selected;
        }
        if (folder.path == "/Game")
        {
            flags |= ImGuiTreeNodeFlags_DefaultOpen;
        }

        char label[256];
        std::snprintf(label, sizeof(label), icons.IsReady() ? "   %s (%zu)" : "%s (%zu)",
            folder.name.c_str(),
            folder.recursiveAssetCount);
        const float nodeCursorX = ImGui::GetCursorScreenPos().x;
        const bool open = ImGui::TreeNodeEx(folder.path.c_str(), flags, "%s", label);
        if (syncToSelection && selectedFolder == folder.path)
        {
            ImGui::SetScrollHereY(0.35f);
        }
        if (icons.IsReady())
        {
            const ImVec2 itemMin = ImGui::GetItemRectMin();
            const ImVec2 itemMax = ImGui::GetItemRectMax();
            const float size = std::min(18.0f, itemMax.y - itemMin.y - 2.0f);
            const float x = nodeCursorX + ImGui::GetTreeNodeToLabelSpacing();
            const ImVec2 iconMin(x,
                itemMin.y + (itemMax.y - itemMin.y - size) * 0.5f);
            DrawBrowserIcon(ImGui::GetWindowDrawList(),
                icons,
                BrowserIcon::Folder,
                iconMin,
                ImVec2(iconMin.x + size, iconMin.y + size));
        }
        if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
        {
            if (request.type == ContentBrowserRequestType::None)
            {
                request.type = ContentBrowserRequestType::SelectFolder;
                request.folderPath = folder.path;
                request.syncTree = false; // the user is already IN the tree — don't jump the view
            }
        }
        DrawFolderDragSource(folder);
        DrawFolderDropTarget(folder.path, request);
        if (ImGui::BeginPopupContextItem())
        {
            DrawFolderOrganizationMenu(folder.path,
                favoriteFolders,
                collections,
                requestNewCollection);
            ImGui::Separator();
            DrawFolderOperationsMenu(folder.path, request, selectedFolder != folder.path, true);
            ImGui::EndPopup();
        }
        DrawFolderHoverHint(&folder, folder.path, icons);

        if (open && !folder.childPaths.empty())
        {
            for (const std::string& childPath : folder.childPaths)
            {
                const EditorAssetFolder* child = registry.FindFolder(childPath);
                if (child)
                {
                    DrawFolderTree(registry,
                        *child,
                        selectedFolder,
                        sourceSearch,
                        request,
                        favoriteFolders,
                        collections,
                        requestNewCollection,
                        icons,
                        syncToSelection);
                }
            }
            ImGui::TreePop();
        }
    }

    std::vector<std::pair<std::string, std::string>> BuildBreadcrumbs(const std::string& folderPath)
    {
        std::vector<std::pair<std::string, std::string>> crumbs;
        if (folderPath.empty())
        {
            return crumbs;
        }

        size_t start = 0;
        if (folderPath.front() == '/')
        {
            start = 1;
        }

        std::string current;
        while (start < folderPath.size())
        {
            const size_t slash = folderPath.find('/', start);
            const size_t end = slash == std::string::npos ? folderPath.size() : slash;
            if (end > start)
            {
                const std::string part = folderPath.substr(start, end - start);
                current += "/";
                current += part;
                crumbs.push_back({ part, current });
            }
            if (slash == std::string::npos)
            {
                break;
            }
            start = slash + 1;
        }
        return crumbs;
    }

    std::string DrawBreadcrumbBar(const std::string& selectedFolder)
    {
        std::string requestedFolder;
        const std::vector<std::pair<std::string, std::string>> crumbs =
            BuildBreadcrumbs(selectedFolder);

        ImGui::TextUnformatted("Path");
        ImGui::SameLine();
        for (size_t i = 0; i < crumbs.size(); ++i)
        {
            const auto& crumb = crumbs[i];
            ImGui::PushID(crumb.second.c_str());
            if (ImGui::SmallButton(crumb.first.c_str()))
            {
                requestedFolder = crumb.second;
            }
            ImGui::PopID();

            if (i + 1 < crumbs.size())
            {
                ImGui::SameLine();
                ImGui::TextDisabled(">");
                ImGui::SameLine();
            }
        }

        if (crumbs.empty())
        {
            ImGui::TextDisabled("(none)");
        }

        return requestedFolder;
    }

    bool FolderHasVisibleAsset(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        std::string_view searchText,
        const bool* activeTypeFilters)
    {
        const std::vector<const EditorAssetRecord*> assets =
            registry.SearchInFolder(folder.path, true, searchText, EditorAssetType::Unknown);
        for (const EditorAssetRecord* asset : assets)
        {
            if (asset && MatchesActiveTypeFilters(*asset, activeTypeFilters))
            {
                return true;
            }
        }
        return false;
    }

    bool FolderMatchesAssetViewFilter(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        std::string_view searchText,
        const bool* activeTypeFilters)
    {
        if (!searchText.empty())
        {
            const std::string needle = LowerCopy(std::string(searchText));
            if (!ContainsLower(folder.name, needle) &&
                !ContainsLower(folder.path, needle) &&
                !FolderHasVisibleAsset(registry, folder, searchText, activeTypeFilters))
            {
                return false;
            }
        }

        if (AnyTypeFilterActive(activeTypeFilters) &&
            !FolderHasVisibleAsset(registry, folder, {}, activeTypeFilters))
        {
            return false;
        }

        return true;
    }

    void DrawListAssetView(const std::vector<const EditorAssetFolder*>& folders,
        const std::vector<const EditorAssetRecord*>& assets,
        EditorAssetId& selectedAsset,
        const EditorExtensionRegistry& extensions,
        ContentBrowserAction& action,
        ContentBrowserUiRequest& request,
        const EditorSceneDocument& document,
        EditorObjectId selectedObject,
        std::vector<EditorAssetId>& favoriteAssets,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection,
        const BrowserIconAtlas& icons,
        const ThumbnailProvider& thumbs)
    {
        const ImGuiTableFlags tableFlags =
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
        if (!ImGui::BeginTable("##assetTable", 4, tableFlags, ImVec2(0.0f, 0.0f)))
        {
            return;
        }

        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("Virtual Path", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Import", ImGuiTableColumnFlags_WidthFixed, 78.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        const auto drawFolderRow = [&](const EditorAssetFolder* folder)
        {
            if (!folder)
            {
                return;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(folder->path.c_str());
            if (ImGui::Selectable(icons.IsReady() ? "##folderType" : "[DIR]", false,
                    ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick))
            {
                selectedAsset = {};
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    RequestIfUnset(request, ContentBrowserRequestType::SelectFolder, folder->path);
                }
            }
            DrawSourceRowIcon(icons, BrowserIcon::Folder);
            DrawFolderDragSource(*folder);
            DrawFolderDropTarget(folder->path, request);
            DrawFolderContextMenu(*folder,
                request,
                favoriteFolders,
                collections,
                requestNewCollection);
            DrawFolderHoverHint(folder, folder->path, icons);
            ImGui::PopID();

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(folder->name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(folder->path.c_str());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("--");
        };

        const auto drawAssetRow = [&](const EditorAssetRecord* record)
        {
            if (!record)
            {
                return;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();

            const bool isSelected = (selectedAsset.type == record->id.type &&
                selectedAsset.key == record->id.key);
            const BrowserThumbnail thumb = ResolveAssetThumbnail(thumbs, *record);
            const bool hasVisual =
                thumb.image != ImTextureID_Invalid ||
                thumb.loading ||
                (icons.IsReady() && thumb.icon != BrowserIcon::None);

            ImGui::PushID(record->id.key.c_str());
            if (ImGui::Selectable(
                    hasVisual ? "##assetType" : AssetTypeBadge(record->id.type),
                    isSelected,
                    ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick))
            {
                selectedAsset = record->id;
                std::string levelReason;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                    CanOpenLevelAsset(*record, levelReason))
                {
                    action.type = ContentBrowserAction::Type::OpenLevel;
                    action.asset = record->id;
                }
                else if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                    IsEditableMeshAsset(*record))
                {
                    action.type = ContentBrowserAction::Type::EditMesh;
                    action.asset = record->id;
                }
                else if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                    record->id.type == EditorAssetType::MaterialPreset)
                {
                    action.type = ContentBrowserAction::Type::EditMaterial;
                    action.asset = record->id;
                }
            }
            DrawSourceRowThumbnail(thumb, icons);
            DrawAssetDragSource(*record, selectedAsset);
            DrawAssetContextMenu(record, extensions, selectedAsset, action, request,
                document, selectedObject, favoriteAssets, collections, requestNewCollection);
            DrawAssetHoverHint(record, record->id, icons, thumbs);
            ImGui::PopID();

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(record->displayName.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(record->virtualPath.c_str());
            ImGui::TableNextColumn();
            if (DrawListImportStatus(*record))
            {
                action.type = ContentBrowserAction::Type::ReimportAsset;
                action.asset = record->id;
            }
        };

        const int itemCount = static_cast<int>(folders.size() + assets.size());
        ImGuiListClipper clipper;
        clipper.Begin(itemCount, ImGui::GetTextLineHeightWithSpacing());
        while (clipper.Step())
        {
            for (int itemIndex = clipper.DisplayStart;
                 itemIndex < clipper.DisplayEnd;
                 ++itemIndex)
            {
                const size_t index = static_cast<size_t>(itemIndex);
                if (index < folders.size())
                {
                    drawFolderRow(folders[index]);
                }
                else
                {
                    drawAssetRow(assets[index - folders.size()]);
                }
            }
        }

        ImGui::EndTable();
    }

    void DrawTileAssetView(const std::vector<const EditorAssetFolder*>& folders,
        const std::vector<const EditorAssetRecord*>& assets,
        EditorAssetId& selectedAsset,
        const EditorExtensionRegistry& extensions,
        ContentBrowserAction& action,
        ContentBrowserUiRequest& request,
        const EditorSceneDocument& document,
        EditorObjectId selectedObject,
        std::vector<EditorAssetId>& favoriteAssets,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection,
        const BrowserIconAtlas& icons,
        const ThumbnailProvider& thumbs)
    {
        const ImVec2 tileSize(132.0f, 112.0f);
        const float spacingX = ImGui::GetStyle().ItemSpacing.x;
        const float availableWidth = ImGui::GetContentRegionAvail().x;
        const int columns = std::max(1,
            static_cast<int>((availableWidth + spacingX) / (tileSize.x + spacingX)));

        const auto drawFolderTile = [&](const EditorAssetFolder* folder)
        {
            if (!folder)
            {
                return;
            }

            ImGui::PushID(folder->path.c_str());
            if (ImGui::Button("##folderTile", tileSize))
            {
                selectedAsset = {};
            }
            DrawTileContents(FolderThumbnail(), icons, "[DIR]", folder->name);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            {
                RequestIfUnset(request, ContentBrowserRequestType::SelectFolder, folder->path);
            }
            DrawFolderDragSource(*folder);
            DrawFolderDropTarget(folder->path, request);
            DrawFolderContextMenu(*folder,
                request,
                favoriteFolders,
                collections,
                requestNewCollection);
            DrawFolderHoverHint(folder, folder->path, icons);
            ImGui::PopID();
        };

        const auto drawAssetTile = [&](const EditorAssetRecord* record)
        {
            if (!record)
            {
                return;
            }

            const bool isSelected = (selectedAsset.type == record->id.type &&
                selectedAsset.key == record->id.key);

            ImGui::PushID(record->id.key.c_str());
            if (isSelected)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));
            }

            if (ImGui::Button("##assetTile", tileSize))
            {
                selectedAsset = record->id;
            }
            DrawTileContents(ResolveAssetThumbnail(thumbs, *record),
                icons,
                AssetTypeBadge(record->id.type),
                record->displayName);
            DrawTileImportStatus(*record);
            std::string levelReason;
            if (ImGui::IsItemHovered() &&
                ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                CanOpenLevelAsset(*record, levelReason))
            {
                selectedAsset = record->id;
                action.type = ContentBrowserAction::Type::OpenLevel;
                action.asset = record->id;
            }
            else if (ImGui::IsItemHovered() &&
                ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                IsEditableMeshAsset(*record))
            {
                selectedAsset = record->id;
                action.type = ContentBrowserAction::Type::EditMesh;
                action.asset = record->id;
            }
            else if (ImGui::IsItemHovered() &&
                ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                record->id.type == EditorAssetType::MaterialPreset)
            {
                selectedAsset = record->id;
                action.type = ContentBrowserAction::Type::EditMaterial;
                action.asset = record->id;
            }

            if (isSelected)
            {
                ImGui::PopStyleColor(2);
            }

            DrawAssetDragSource(*record, selectedAsset);
            DrawAssetContextMenu(record, extensions, selectedAsset, action, request,
                document, selectedObject, favoriteAssets, collections, requestNewCollection);
            DrawAssetHoverHint(record, record->id, icons, thumbs);
            ImGui::PopID();
        };

        const size_t itemCount = folders.size() + assets.size();
        const int rowCount = static_cast<int>((itemCount + static_cast<size_t>(columns) - 1u) /
            static_cast<size_t>(columns));
        ImGuiListClipper clipper;
        clipper.Begin(rowCount, tileSize.y + ImGui::GetStyle().ItemSpacing.y);
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
            {
                const size_t firstIndex = static_cast<size_t>(row) * static_cast<size_t>(columns);
                const size_t lastIndex = std::min(firstIndex + static_cast<size_t>(columns), itemCount);
                for (size_t itemIndex = firstIndex; itemIndex < lastIndex; ++itemIndex)
                {
                    if (itemIndex != firstIndex)
                    {
                        ImGui::SameLine();
                    }
                    if (itemIndex < folders.size())
                    {
                        drawFolderTile(folders[itemIndex]);
                    }
                    else
                    {
                        drawAssetTile(assets[itemIndex - folders.size()]);
                    }
                }
            }
        }
    }
} // namespace contentbrowser

#endif // WITH_EDITOR
