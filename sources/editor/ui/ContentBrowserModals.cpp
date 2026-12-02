#include "editor/ui/ContentBrowserInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

#include "core/logging/Log.h"
#include "materials/MaterialDataManager.h"
#include "rendering/core/Renderer.h"

// ContentBrowserPanel::Draw's last phases (architecture plan R21.3): what the frame's menus asked for, and the modals
// those requests open -- each a member of the panel, its body as it was in Draw.
namespace contentbrowser
{
    constexpr const char* kMaterialsPhysicalRoot = "data/materials";
} // namespace contentbrowser

// The anonymous namespace's lookup, as ContentBrowserPanel.cpp has it (ContentBrowserInternal.h).
using namespace contentbrowser;

// R21.3: Draw's phase -- what the frame's menus asked for: navigate, refresh, move a file, or open the modal that asks.
void ContentBrowserPanel::ApplyUiRequest(AssetRegistry& registry, EditorAssetId& selectedAsset,
    const ContentBrowserUiRequest& uiRequest)
{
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
}

// R21.3: Draw's phase -- the New Folder modal.
void ContentBrowserPanel::DrawNewFolderModal(AssetRegistry& registry)
{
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
}

// R21.3: Draw's phase -- the Delete Empty Folder modal.
void ContentBrowserPanel::DrawDeleteFolderModal(AssetRegistry& registry)
{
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
}

// R21.3: Draw's phase -- the Delete File modal.
void ContentBrowserPanel::DrawDeleteAssetModal(AssetRegistry& registry, EditorAssetId& selectedAsset)
{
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
}

// R21.3: Draw's phase -- the Material File Operation modal (create, duplicate, rename -- and replace the references).
void ContentBrowserPanel::DrawMaterialFileModal(AssetRegistry& registry, EditorAssetId& selectedAsset,
    EditorSceneDocument& document, Renderer& renderer)
{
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
}

// R21.3: Draw's phase -- the Move Failed modal.
void ContentBrowserPanel::DrawMoveFailedModal()
{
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
}

// R21.3: Draw's phase -- the New Collection modal, opened by whichever part asked for it this frame.
void ContentBrowserPanel::DrawNewCollectionModal(bool requestNewCollection)
{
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
}

#endif // WITH_EDITOR
