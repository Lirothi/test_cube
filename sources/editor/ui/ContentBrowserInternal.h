#pragma once
#if WITH_EDITOR

// R21.3: what the Content Browser's files share -- ContentBrowserPanel.cpp and ContentBrowserMenus / Views /
// Thumbnails / Files.cpp: the types more than one of them uses and the helpers another one calls. Only they include it.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "editor/ui/ContentBrowserPanel.h"
#include "imgui.h"

#pragma warning(push)
#pragma warning(disable: 26819)
#include "third_party/json/json.hpp"
#pragma warning(pop)

namespace contentbrowser
{
    namespace fs = std::filesystem;

    struct TypeFilterOption
    {
        const char* label;
        EditorAssetType type;
    };

    struct WritableContentRoot
    {
        const char* virtualRoot;
        const char* physicalRoot;
    };

    constexpr WritableContentRoot kWritableContentRoots[] = {
        { "/Game/Models",   "models" },
        { "/Game/Textures", "textures" },
        { "/Game/Levels",   "data/levels" },
        { "/Game/Shaders",  "shaders" },
    };

    constexpr const char* kMaterialsVirtualRoot = "/Game/Materials";

    enum class ContentBrowserRequestType
    {
        None,
        NewFolder,
        DeleteFolder,
        SelectFolder,
        Refresh,
        DeleteAsset, // asset = file to delete (confirmation modal follows)
        MoveAsset,   // asset = file, folderPath = target virtual folder
        CreateMaterial,
        DuplicateMaterial,
        RenameMaterial
    };

    struct ContentBrowserUiRequest
    {
        ContentBrowserRequestType type = ContentBrowserRequestType::None;
        std::string folderPath;
        EditorAssetId asset;
        // File-backed asset ops (DeleteAsset): the record's disk path. Needed because a
        // material's id.key is its NAME, not its path (I0 per-file materials).
        std::string assetPath;
        // SelectFolder only: expand/scroll the Sources tree to the new selection. True for
        // navigation outside the tree (tiles, breadcrumbs, reveal); the tree's own clicks
        // pass false so the view doesn't jump under the cursor.
        bool syncTree = true;
    };

    constexpr TypeFilterOption kTypeFilters[] = {
        { "Meshes",    EditorAssetType::Mesh },
        { "Materials", EditorAssetType::MaterialPreset },
        { "Textures",  EditorAssetType::Texture },
        { "Levels",    EditorAssetType::Level },
        { "Shaders",   EditorAssetType::Shader },
    };
    static_assert(IM_ARRAYSIZE(kTypeFilters) == 5,
        "ContentBrowserPanel::activeTypeFilters_ must match kTypeFilters.");

    enum class BrowserIcon
    {
        None = -1,
        Folder = 0,
        Level = 1,
        Shader = 2,
        Unknown = 3,
        PreviewFailed = 4
    };

    struct BrowserIconAtlas
    {
        ImTextureID texture = ImTextureID_Invalid;

        bool IsReady() const { return texture != ImTextureID_Invalid; }
    };

    // The renderer + thumbnail cache the browser threads into its draw helpers so
    // they can request/draw real texture previews (Step 12D).
    struct ThumbnailProvider
    {
        Renderer* renderer = nullptr;
        AssetThumbnailCache* cache = nullptr;
        std::uint64_t assetRegistryRevision = 0;
    };

    // What to draw in an asset/folder's icon slot: a real GPU thumbnail, a baked
    // atlas icon, a quiet loading placeholder, or nothing (caller draws a badge).
    struct BrowserThumbnail
    {
        ImTextureID image = ImTextureID_Invalid;
        std::uint32_t imageWidth = 0;
        std::uint32_t imageHeight = 0;
        BrowserIcon icon = BrowserIcon::None;
        bool loading = false;
        const char* failureReason = nullptr;
    };

    struct MaterialReferenceScan
    {
        std::vector<std::string> references;
        std::vector<std::string> failures;
    };

    // ContentBrowserPanel.cpp
    bool ContainsAssetId(const std::vector<EditorAssetId>& assets,
        const EditorAssetId& id);
    void ToggleAssetId(std::vector<EditorAssetId>& assets,
        const EditorAssetId& id);
    bool ContainsFolderPath(const std::vector<std::string>& folders,
        const std::string& path);
    void ToggleFolderPath(std::vector<std::string>& folders,
        const std::string& path);
    std::string LowerCopy(std::string text);
    bool ContainsLower(const std::string& haystack, const std::string& lowerNeedle);
    std::string TruncateLabel(const std::string& text, size_t maxChars);

    // ContentBrowserMenus.cpp
    void DrawFolderOrganizationMenu(const std::string& folderPath,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection);
    bool DrawReferenceRemovalMenu(const char* label);
    bool CanOpenLevelAsset(const EditorAssetRecord& record,
        std::string& reason);
    bool AnyTypeFilterActive(const bool* activeTypeFilters);
    bool MatchesActiveTypeFilters(const EditorAssetRecord& record,
        const bool* activeTypeFilters);
    bool IsHiddenSourceGeometry(const EditorAssetRecord& record);
    bool IsEditableMeshAsset(const EditorAssetRecord& record);
    void ClearTypeFilters(bool* activeTypeFilters);
    void DrawActiveFilterChips(bool* activeTypeFilters);
    void DisabledMenuItemWithTooltip(const char* label, const char* tooltip);
    void RequestIfUnset(ContentBrowserUiRequest& request,
        ContentBrowserRequestType type,
        const std::string& folderPath);
    void DrawAssetDragSource(const EditorAssetRecord& record,
        EditorAssetId& selectedAsset);
    void DrawFolderDragSource(const EditorAssetFolder& folder);
    void DrawFolderDropTarget(const std::string& folderPath, ContentBrowserUiRequest& request);
    void DrawFolderOperationsMenu(const std::string& folderPath,
        ContentBrowserUiRequest& request,
        bool includeOpen,
        bool allowDelete);
    void DrawEmptySpaceContextMenu(const std::string& folderPath,
        ContentBrowserUiRequest& request);
    void DrawSearchInputWithClear(const char* id,
        const char* hint,
        char* buffer,
        size_t bufferSize,
        float width);
    void DrawAssetContextMenu(const EditorAssetRecord* record,
        const EditorExtensionRegistry& extensions,
        EditorAssetId& selectedAsset,
        ContentBrowserAction& action,
        ContentBrowserUiRequest& request,
        const EditorSceneDocument& document,
        EditorObjectId selectedObject,
        std::vector<EditorAssetId>& favoriteAssets,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection);
    void DrawFolderContextMenu(const EditorAssetFolder& folder,
        ContentBrowserUiRequest& request,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection);

    // ContentBrowserThumbnails.cpp
    const char* AssetTypeBadge(EditorAssetType type);
    const char* ImportStatusHint(EditorAssetImportStatus status);
    BrowserIcon IconForAsset(EditorAssetType type);
    bool DrawBrowserIcon(ImDrawList* drawList,
        const BrowserIconAtlas& atlas,
        BrowserIcon icon,
        const ImVec2& min,
        const ImVec2& max);
    BrowserThumbnail FolderThumbnail();
    BrowserThumbnail ResolveAssetThumbnail(const ThumbnailProvider& thumbs,
        const EditorAssetRecord& record);
    void DrawSourceRowIcon(const BrowserIconAtlas& atlas, BrowserIcon icon);
    void DrawSourceRowThumbnail(const BrowserThumbnail& thumb,
        const BrowserIconAtlas& atlas);
    void DrawTileContents(const BrowserThumbnail& thumb,
        const BrowserIconAtlas& atlas,
        const char* fallbackBadge,
        const std::string& name);
    void DrawTileImportStatus(const EditorAssetRecord& record);
    bool DrawListImportStatus(const EditorAssetRecord& record);
    void DrawAssetHoverHint(const EditorAssetRecord* record,
        const EditorAssetId& fallbackId,
        const BrowserIconAtlas& icons,
        const ThumbnailProvider& thumbs);
    void DrawFolderHoverHint(const EditorAssetFolder* folder,
        const std::string& fallbackPath,
        const BrowserIconAtlas& icons);

    // ContentBrowserFiles.cpp
    bool TryMapVirtualFolderToPhysical(const std::string& virtualPath,
        fs::path& physicalPath,
        std::string& reason);
    bool IsWritableRootFolder(const std::string& virtualPath);
    std::string ParentVirtualPath(const std::string& virtualPath);
    std::string JoinVirtualPath(const std::string& parent, const std::string& child);
    bool ValidateFolderName(const char* name, std::string& reason);
    bool ValidateMaterialName(const char* name, std::string& reason);
    nlohmann::json MakeDefaultMaterialTemplate();
    MaterialReferenceScan ScanMaterialReferences(const std::string& materialName);
    bool RenameMaterialAndReplaceReferences(const fs::path& materialSource,
        const fs::path& materialDestination, const std::string& oldName,
        const std::string& newName, const std::vector<std::string>& referencePaths,
        std::string& reason);
    void ReplaceMaterialReferencesInOpenDocument(EditorSceneDocument& document,
        const std::string& oldName, const std::string& newName);
    bool IsPhysicalFolderEmpty(const std::string& virtualPath, std::string& reason);

    // ContentBrowserViews.cpp
    void DrawFolderTree(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        const std::string& selectedFolder,
        const std::string& sourceSearch,
        ContentBrowserUiRequest& request,
        std::vector<std::string>& favoriteFolders,
        std::vector<ContentBrowserCollection>& collections,
        bool& requestNewCollection,
        const BrowserIconAtlas& icons,
        bool syncToSelection);
    std::string DrawBreadcrumbBar(const std::string& selectedFolder);
    bool FolderMatchesAssetViewFilter(const AssetRegistry& registry,
        const EditorAssetFolder& folder,
        std::string_view searchText,
        const bool* activeTypeFilters);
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
        const ThumbnailProvider& thumbs);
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
        const ThumbnailProvider& thumbs);
} // namespace contentbrowser

#endif // WITH_EDITOR
