#include "editor/ui/ContentBrowserInternal.h"
#if WITH_EDITOR

#include <memory>
#include <string>
#include <vector>

#include "editor/EditorExtensionRegistry.h"
#include "editor/ui/EditorDragDrop.h"
#include "imgui_internal.h"

// R21.3: the Content Browser's menus and what a click asks for: favorites and collections, the type filters, drag
// and drop, the folder and asset context menus, the search box.
namespace contentbrowser
{
    void DrawAssetOrganizationMenu(const EditorAssetId& assetId,
        std::vector<EditorAssetId>& favoriteAssets,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection)
    {
        const bool isFavorite = ContainsAssetId(favoriteAssets, assetId);
        if (ImGui::MenuItem(isFavorite ? "Remove from Favorites" : "Add to Favorites"))
        {
            ToggleAssetId(favoriteAssets, assetId);
        }
        if (ImGui::BeginMenu("Collections"))
        {
            if (collections.empty())
            {
                ImGui::TextDisabled("No collections.");
                if (ImGui::MenuItem("New Collection..."))
                {
                    requestNewCollection = true;
                }
            }
            else
            {
                for (ContentBrowserCollection& collection : collections)
                {
                    const bool contains = ContainsAssetId(collection.assets, assetId);
                    if (ImGui::MenuItem(collection.name.c_str(), nullptr, contains))
                    {
                        ToggleAssetId(collection.assets, assetId);
                    }
                }
            }
            ImGui::EndMenu();
        }
    }

    void DrawFolderOrganizationMenu(const std::string& folderPath,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection)
    {
        const bool isFavorite = ContainsFolderPath(favoriteFolders, folderPath);
        if (ImGui::MenuItem(isFavorite ? "Remove from Favorites" : "Add to Favorites"))
        {
            ToggleFolderPath(favoriteFolders, folderPath);
        }
        if (ImGui::BeginMenu("Collections"))
        {
            if (collections.empty())
            {
                ImGui::TextDisabled("No collections.");
                if (ImGui::MenuItem("New Collection..."))
                {
                    requestNewCollection = true;
                }
            }
            else
            {
                for (ContentBrowserCollection& collection : collections)
                {
                    const bool contains =
                        ContainsFolderPath(collection.folders, folderPath);
                    if (ImGui::MenuItem(collection.name.c_str(), nullptr, contains))
                    {
                        ToggleFolderPath(collection.folders, folderPath);
                    }
                }
            }
            ImGui::EndMenu();
        }
    }

    bool DrawReferenceRemovalMenu(const char* label)
    {
        bool remove = false;
        if (ImGui::BeginPopupContextItem())
        {
            remove = ImGui::MenuItem(label);
            ImGui::EndPopup();
        }
        return remove;
    }

    bool SupportsMaterialAssignment(const EditorObject* object)
    {
        return object && object->type == "staticMesh";
    }

    bool CanAssignMaterialAsset(const EditorAssetRecord& record,
        const EditorSceneDocument& document,
        EditorObjectId selectedObject,
        std::string& reason)
    {
        if (record.id.type != EditorAssetType::MaterialPreset)
        {
            reason = "Only material assets can be assigned.";
            return false;
        }

        const EditorObject* object = document.Find(selectedObject);
        if (!object)
        {
            reason = "Select a static mesh object first.";
            return false;
        }
        if (!SupportsMaterialAssignment(object))
        {
            reason = "Selected object does not support material assignment.";
            return false;
        }

        return true;
    }

    bool CanOpenLevelAsset(const EditorAssetRecord& record,
        std::string& reason)
    {
        if (record.id.type != EditorAssetType::Level)
        {
            reason = "Only level assets can be opened.";
            return false;
        }
        return true;
    }

    bool AnyTypeFilterActive(const bool* activeTypeFilters)
    {
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            if (activeTypeFilters[i])
            {
                return true;
            }
        }
        return false;
    }

    bool MatchesActiveTypeFilters(const EditorAssetRecord& record,
        const bool* activeTypeFilters)
    {
        bool any = false;
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            if (!activeTypeFilters[i])
            {
                continue;
            }

            any = true;
            if (record.id.type == kTypeFilters[i].type)
            {
                return true;
            }
        }
        return !any;
    }

    // J: raw geometry under models/ (.obj/.gltf/.glb/…) is the SOURCE for a `.mesh.json` asset, which
    // is the first-class spawnable — hide the source from the browser so only the mesh asset shows.
    // Staging glTF (import sources) is under import_staging/ and stays visible for the import flow.
    bool IsHiddenSourceGeometry(const EditorAssetRecord& record)
    {
        if (record.id.type != EditorAssetType::Mesh) { return false; }
        const std::string& e = record.extension;
        const bool rawGeometry = (e == ".obj" || e == ".gltf" || e == ".glb" ||
                                  e == ".mesh.txt" || e == ".txt" || e == ".bin");
        return rawGeometry && record.path.rfind("models/", 0) == 0;
    }

    // J: a `.mesh.json` mesh asset is editable in the dedicated Mesh Editor window (double-click).
    bool IsEditableMeshAsset(const EditorAssetRecord& record)
    {
        return record.id.type == EditorAssetType::Mesh && record.extension == ".mesh.json";
    }

    void ClearTypeFilters(bool* activeTypeFilters)
    {
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            activeTypeFilters[i] = false;
        }
    }

    void DrawActiveFilterChips(bool* activeTypeFilters)
    {
        bool any = false;
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            if (!activeTypeFilters[i])
            {
                continue;
            }

            any = true;
            ImGui::SameLine();
            ImGui::PushID(i);
            std::string label(kTypeFilters[i].label);
            label += " x";
            if (ImGui::SmallButton(label.c_str()))
            {
                activeTypeFilters[i] = false;
            }
            ImGui::PopID();
        }

        if (any)
        {
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear All"))
            {
                ClearTypeFilters(activeTypeFilters);
            }
        }
    }

    void DisabledMenuItemWithTooltip(const char* label, const char* tooltip)
    {
        ImGui::BeginDisabled(true);
        ImGui::MenuItem(label);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%s", tooltip);
        }
    }

    void RequestIfUnset(ContentBrowserUiRequest& request,
        ContentBrowserRequestType type,
        const std::string& folderPath)
    {
        if (request.type != ContentBrowserRequestType::None)
        {
            return;
        }
        request.type = type;
        request.folderPath = folderPath;
    }

    void DrawAssetDragSource(const EditorAssetRecord& record,
        EditorAssetId& selectedAsset)
    {
        if (!ImGui::BeginDragDropSource())
        {
            return;
        }

        selectedAsset = record.id;
        const EditorDragDrop::AssetPayload payload =
            EditorDragDrop::MakeAssetPayload(record.id);
        ImGui::SetDragDropPayload(EditorDragDrop::kAssetPayloadType,
            &payload,
            sizeof(payload));
        ImGui::Text("%s", record.displayName.c_str());
        ImGui::TextDisabled("%s", record.virtualPath.c_str());
        if (record.id.type == EditorAssetType::Mesh)
        {
            ImGui::TextDisabled("Drop in the viewport to spawn.");
        }
        else if (record.id.type == EditorAssetType::MaterialPreset)
        {
            ImGui::TextDisabled("Drop in the viewport or Inspector to assign.");
        }
        else
        {
            ImGui::TextDisabled("No drop target for this asset type yet.");
        }
        ImGui::EndDragDropSource();
    }

    void DrawFolderDragSource(const EditorAssetFolder& folder)
    {
        if (!ImGui::BeginDragDropSource())
        {
            return;
        }

        const EditorDragDrop::FolderPayload payload =
            EditorDragDrop::MakeFolderPayload(folder.path);
        ImGui::SetDragDropPayload(EditorDragDrop::kFolderPayloadType,
            &payload,
            sizeof(payload));
        ImGui::Text("%s", folder.name.c_str());
        ImGui::TextDisabled("%s", folder.path.c_str());
        ImGui::TextDisabled("Folder moving is disabled.");
        ImGui::EndDragDropSource();
    }

    // Drop target on a folder (tree node, list row, tile): accepts asset payloads and raises a
    // MoveAsset request. Cheap refusals (presets, dropping into the file's own folder) show at
    // hover; full validation (target mapping, extension indexability, collisions) runs when the
    // request executes and reports through the "Move Failed" modal.
    void DrawFolderDropTarget(const std::string& folderPath, ContentBrowserUiRequest& request)
    {
        if (!ImGui::BeginDragDropTarget())
        {
            return;
        }

        if (const ImGuiPayload* assetPayload = ImGui::AcceptDragDropPayload(
                EditorDragDrop::kAssetPayloadType, ImGuiDragDropFlags_AcceptBeforeDelivery))
        {
            EditorAssetId id;
            if (EditorDragDrop::DecodeAssetPayload(assetPayload, id))
            {
                std::string refuse;
                fs::path targetPhysical;
                std::string mapReason;
                const bool targetMaps =
                    TryMapVirtualFolderToPhysical(folderPath, targetPhysical, mapReason);
                if (id.type == EditorAssetType::MaterialPreset)
                {
                    refuse = "Materials are referenced by name and live flat in data/materials/ — nothing to move.";
                }
                else if (!targetMaps)
                {
                    refuse = mapReason;
                }
                else if (fs::path(id.key).lexically_normal().parent_path() ==
                         targetPhysical.lexically_normal())
                {
                    refuse = "The file is already in this folder.";
                }

                if (!refuse.empty())
                {
                    ImGui::SetTooltip("%s", refuse.c_str());
                }
                else
                {
                    ImGui::SetTooltip("Move to %s", folderPath.c_str());
                    if (assetPayload->IsDelivery() &&
                        request.type == ContentBrowserRequestType::None)
                    {
                        request.type = ContentBrowserRequestType::MoveAsset;
                        request.folderPath = folderPath;
                        request.asset = id;
                    }
                }
            }
        }
        constexpr ImGuiDragDropFlags folderFlags =
            ImGuiDragDropFlags_AcceptBeforeDelivery |
            ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
        if (ImGui::AcceptDragDropPayload(EditorDragDrop::kFolderPayloadType, folderFlags))
        {
            ImGui::SetTooltip("Folder moving is not supported (asset references would break).");
        }
        ImGui::EndDragDropTarget();
    }

    void DrawFolderOperationsMenu(const std::string& folderPath,
        ContentBrowserUiRequest& request,
        bool includeOpen,
        bool allowDelete)
    {
        if (includeOpen)
        {
            if (ImGui::MenuItem("Open Folder"))
            {
                RequestIfUnset(request, ContentBrowserRequestType::SelectFolder, folderPath);
            }
            ImGui::Separator();
        }

        std::string mapReason;
        fs::path physicalPath;
        const bool mapsToPhysical =
            TryMapVirtualFolderToPhysical(folderPath, physicalPath, mapReason);
        bool isDirectory = false;
        if (mapsToPhysical)
        {
            std::error_code ec;
            isDirectory = fs::is_directory(physicalPath, ec);
            if (!isDirectory)
            {
                mapReason = "Mapped physical folder does not exist.";
            }
        }

        if (mapsToPhysical && isDirectory)
        {
            if (ImGui::MenuItem("New Folder"))
            {
                RequestIfUnset(request, ContentBrowserRequestType::NewFolder, folderPath);
            }
        }
        else
        {
            DisabledMenuItemWithTooltip("New Folder", mapReason.c_str());
        }

        if (allowDelete)
        {
            const bool deleteAllowedRoot = !IsWritableRootFolder(folderPath) && folderPath != "/Game";
            std::string deleteReason;
            const bool emptyFolder = deleteAllowedRoot && IsPhysicalFolderEmpty(folderPath, deleteReason);
            if (emptyFolder)
            {
                if (ImGui::MenuItem("Delete Empty Folder"))
                {
                    RequestIfUnset(request, ContentBrowserRequestType::DeleteFolder, folderPath);
                }
            }
            else
            {
                if (!deleteAllowedRoot)
                {
                    deleteReason = "Content roots cannot be deleted.";
                }
                DisabledMenuItemWithTooltip("Delete Empty Folder", deleteReason.c_str());
            }
        }

        ImGui::Separator();
        if (ImGui::MenuItem("Copy Virtual Path"))
        {
            ImGui::SetClipboardText(folderPath.c_str());
        }
        if (mapsToPhysical)
        {
            const std::string physicalText = physicalPath.generic_string();
            if (ImGui::MenuItem("Copy Physical Path"))
            {
                ImGui::SetClipboardText(physicalText.c_str());
            }
        }
        else
        {
            DisabledMenuItemWithTooltip("Copy Physical Path", mapReason.c_str());
        }
        if (ImGui::MenuItem("Refresh"))
        {
            RequestIfUnset(request, ContentBrowserRequestType::Refresh, {});
        }
    }

    void DrawEmptySpaceContextMenu(const std::string& folderPath,
        ContentBrowserUiRequest& request)
    {
        std::string mapReason;
        fs::path physicalPath;
        const bool mapsToPhysical =
            TryMapVirtualFolderToPhysical(folderPath, physicalPath, mapReason);

        bool isDirectory = false;
        if (mapsToPhysical)
        {
            std::error_code ec;
            isDirectory = fs::is_directory(physicalPath, ec);
            if (!isDirectory)
            {
                mapReason = "Mapped physical folder does not exist.";
            }
        }

        if (mapsToPhysical && isDirectory)
        {
            if (ImGui::MenuItem("New Folder"))
            {
                RequestIfUnset(request, ContentBrowserRequestType::NewFolder, folderPath);
            }
        }
        else
        {
            DisabledMenuItemWithTooltip("New Folder", mapReason.c_str());
        }

        if (folderPath == kMaterialsVirtualRoot)
        {
            if (ImGui::MenuItem("Create New Material..."))
            {
                if (request.type == ContentBrowserRequestType::None)
                {
                    request.type = ContentBrowserRequestType::CreateMaterial;
                }
            }
        }

        ImGui::Separator();
        if (ImGui::MenuItem("Copy Current Folder Path"))
        {
            ImGui::SetClipboardText(folderPath.c_str());
        }
        if (mapsToPhysical)
        {
            const std::string physicalText = physicalPath.generic_string();
            if (ImGui::MenuItem("Copy Current Physical Path"))
            {
                ImGui::SetClipboardText(physicalText.c_str());
            }
        }
        if (ImGui::MenuItem("Refresh"))
        {
            RequestIfUnset(request, ContentBrowserRequestType::Refresh, {});
        }
    }

    void DrawSearchInputWithClear(const char* id,
        const char* hint,
        char* buffer,
        size_t bufferSize,
        float width)
    {
        ImGui::SetNextItemWidth(width);
        const ImVec2 inputMin = ImGui::GetCursorScreenPos();
        const float inputWidth = ImGui::CalcItemWidth();
        const float frameHeight = ImGui::GetFrameHeight();
        const float buttonSize = frameHeight > 4.0f ? frameHeight - 4.0f : frameHeight;
        ImVec2 buttonPos(
            inputMin.x + inputWidth - buttonSize - 3.0f,
            inputMin.y + (frameHeight - buttonSize) * 0.5f);
        ImVec2 buttonMax(buttonPos.x + buttonSize, buttonPos.y + buttonSize);

        if (buffer[0] != '\0' &&
            ImGui::IsMouseHoveringRect(buttonPos, buttonMax, true) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            buffer[0] = '\0';
            ImGui::ClearActiveID();
        }

        ImGui::InputTextWithHint(id, hint, buffer, bufferSize);
        if (buffer[0] == '\0')
        {
            return;
        }

        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const float actualFrameHeight = itemMax.y - itemMin.y;
        const float actualButtonSize = actualFrameHeight > 4.0f ? actualFrameHeight - 4.0f : actualFrameHeight;
        buttonPos = ImVec2(
            itemMax.x - actualButtonSize - 3.0f,
            itemMin.y + (actualFrameHeight - actualButtonSize) * 0.5f);
        buttonMax = ImVec2(buttonPos.x + actualButtonSize, buttonPos.y + actualButtonSize);

        const bool clearHovered = ImGui::IsMouseHoveringRect(buttonPos, buttonMax, true);
        const ImU32 color = ImGui::GetColorU32(clearHovered ? ImGuiCol_Text : ImGuiCol_TextDisabled);
        const float pad = actualButtonSize > 12.0f ? 5.0f : 4.0f;
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->AddLine(
            ImVec2(buttonPos.x + pad, buttonPos.y + pad),
            ImVec2(buttonPos.x + actualButtonSize - pad, buttonPos.y + actualButtonSize - pad),
            color,
            1.5f);
        drawList->AddLine(
            ImVec2(buttonPos.x + actualButtonSize - pad, buttonPos.y + pad),
            ImVec2(buttonPos.x + pad, buttonPos.y + actualButtonSize - pad),
            color,
            1.5f);
    }

    void DrawAssetContextMenu(const EditorAssetRecord* record,
        const EditorExtensionRegistry& extensions,
        EditorAssetId& selectedAsset,
        ContentBrowserAction& action,
        ContentBrowserUiRequest& request,
        const EditorSceneDocument& document,
        EditorObjectId selectedObject,
        std::vector<EditorAssetId>& favoriteAssets,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection)
    {
        if (!record || !ImGui::BeginPopupContextItem())
        {
            return;
        }

        selectedAsset = record->id; // right-click also selects the row/tile
        bool wroteSpecificAction = false;
        if (record->id.type == EditorAssetType::Mesh)
        {
            for (const std::unique_ptr<IEditorObjectFactory>& factory : extensions.ObjectFactories())
            {
                if (!factory || !factory->CanBuildFromAsset(record))
                {
                    continue;
                }

                const std::string label(factory->MenuLabel());
                if (ImGui::MenuItem(label.c_str()))
                {
                    action.type = ContentBrowserAction::Type::SpawnObject;
                    action.objectFactoryType = std::string(factory->Type());
                    action.asset = record->id;
                }
                wroteSpecificAction = true;
            }
        }
        else if (record->id.type == EditorAssetType::MaterialPreset)
        {
            if (ImGui::MenuItem("Edit Material..."))
            {
                action.type = ContentBrowserAction::Type::EditMaterial;
                action.asset = record->id;
            }
            ImGui::Separator();
            std::string materialReason;
            const bool canAssignMaterial =
                CanAssignMaterialAsset(*record, document, selectedObject, materialReason);
            if (canAssignMaterial)
            {
                if (ImGui::MenuItem("Assign Material to Selected Object"))
                {
                    action.type = ContentBrowserAction::Type::AssignMaterial;
                    action.asset = record->id;
                }
            }
            else
            {
                DisabledMenuItemWithTooltip("Assign Material to Selected Object", materialReason.c_str());
            }

            ImGui::Separator();
            if (ImGui::MenuItem("Create New Material..."))
            {
                if (request.type == ContentBrowserRequestType::None)
                {
                    request.type = ContentBrowserRequestType::CreateMaterial;
                }
            }
            if (ImGui::MenuItem("Duplicate Material..."))
            {
                if (request.type == ContentBrowserRequestType::None)
                {
                    request.type = ContentBrowserRequestType::DuplicateMaterial;
                    request.asset = record->id;
                    request.assetPath = record->path;
                }
            }
            if (ImGui::MenuItem("Rename Material..."))
            {
                if (request.type == ContentBrowserRequestType::None)
                {
                    request.type = ContentBrowserRequestType::RenameMaterial;
                    request.asset = record->id;
                    request.assetPath = record->path;
                }
            }
            wroteSpecificAction = true;
        }
        else if (record->id.type == EditorAssetType::Level)
        {
            std::string levelReason;
            const bool canOpenLevel = CanOpenLevelAsset(*record, levelReason);
            if (canOpenLevel)
            {
                if (ImGui::MenuItem("Open Level"))
                {
                    action.type = ContentBrowserAction::Type::OpenLevel;
                    action.asset = record->id;
                }
                if (ImGui::MenuItem("Open Level (Keep Camera)"))
                {
                    action.type = ContentBrowserAction::Type::OpenLevelPreservingCamera;
                    action.asset = record->id;
                }
            }
            wroteSpecificAction = true;
        }

        if (record->importStatus != EditorAssetImportStatus::Untracked)
        {
            if (wroteSpecificAction)
            {
                ImGui::Separator();
            }
            const char* label = record->importStatus == EditorAssetImportStatus::Staged ?
                "Import from Staging" : "Re-import from Staging";
            if (ImGui::MenuItem(label))
            {
                action.type = ContentBrowserAction::Type::ReimportAsset;
                action.asset = record->id;
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s\n%s",
                    ImportStatusHint(record->importStatus), record->importSourcePath.c_str());
            }
            wroteSpecificAction = true;
        }

        if (wroteSpecificAction)
        {
            ImGui::Separator();
        }
        DrawAssetOrganizationMenu(record->id,
            favoriteAssets,
            collections,
            requestNewCollection);
        ImGui::Separator();
        if (ImGui::MenuItem("Copy Virtual Path"))
        {
            ImGui::SetClipboardText(record->virtualPath.c_str());
        }
        if (ImGui::MenuItem("Copy Physical Path"))
        {
            ImGui::SetClipboardText(record->path.c_str());
        }
        if (ImGui::MenuItem("Reveal in Sources"))
        {
            RequestIfUnset(request, ContentBrowserRequestType::SelectFolder, record->virtualFolder);
        }
        if (ImGui::MenuItem("Refresh Asset Registry"))
        {
            RequestIfUnset(request, ContentBrowserRequestType::Refresh, {});
        }
        ImGui::Separator();
        if (record->id.type == EditorAssetType::Mesh &&
            record->id.key != record->path)
        {
            DisabledMenuItemWithTooltip("Delete File",
                "This is a virtual glTF node asset. Disable splitting on the source mesh to remove it.");
        }
        else if (ImGui::MenuItem("Delete File"))
        {
            if (request.type == ContentBrowserRequestType::None)
            {
                request.type = ContentBrowserRequestType::DeleteAsset;
                request.asset = record->id;
                request.assetPath = record->path; // materials: id.key is the NAME, path is the file (I0)
            }
        }
        if (record->id.type == EditorAssetType::MaterialPreset && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Deletes %s.\nObjects referencing '%s' by name will lose the material.",
                record->path.c_str(), record->displayName.c_str());
        }
        ImGui::EndPopup();
    }

    void DrawFolderContextMenu(const EditorAssetFolder& folder,
        ContentBrowserUiRequest& request,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection)
    {
        if (!ImGui::BeginPopupContextItem())
        {
            return;
        }
        DrawFolderOrganizationMenu(folder.path,
            favoriteFolders,
            collections,
            requestNewCollection);
        ImGui::Separator();
        DrawFolderOperationsMenu(folder.path, request, true, true);
        ImGui::EndPopup();
    }
} // namespace contentbrowser

#endif // WITH_EDITOR
