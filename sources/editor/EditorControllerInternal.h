#pragma once
#if WITH_EDITOR

// R21.3: what the Level Editor's controller files share -- EditorController.cpp and EditorControllerState / Levels /
// Menus / Panels.cpp: the types more than one of them uses, the helpers another one calls, and the frame record
// Draw's phases share. Only they include it.

#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "app/levels/LevelManager.h"
#include "editor/EditorController.h"
#include "editor/EditorLevelPath.h"
#include "rendering/view/Camera.h"

#pragma warning(push)
#pragma warning(disable: 26819)
#include "third_party/json/json.hpp"
#pragma warning(pop)

namespace editorcontroller
{
    constexpr std::size_t kCameraBookmarkCount = 9;

    struct CameraPose
    {
        Math::float3 position{ 0.0f, 0.0f, 0.0f };
        float yaw = 0.0f;
        float pitch = 0.0f;
        float roll = 0.0f;
    };

    struct CameraBookmark
    {
        bool stored = false;
        CameraPose pose{};
    };

    struct LevelCameraState : CameraPose
    {
        std::array<CameraBookmark, kCameraBookmarkCount> bookmarks{};
    };

    // R21.2: the level path's helpers are editorlevel's (EditorLevelPath.h), shared with the MCP level host.
    using editorlevel::LevelFileExists;

    using editorlevel::NormalizeLevelPath;

    // EditorController.cpp
    void ApplyImportInvalidation(EditorContext& ctx, const std::string& importedName,
        const std::vector<std::string>& written);
    void DestroyLiveOcean(Renderer& renderer, Scene& scene);
    bool CreateLiveOcean(Renderer& renderer, Scene& scene, const std::string& presetPath, std::string& levelStatus);
    bool FrameSelection(Renderer& renderer,
        Scene& scene,
        const EditorSceneDocument& document,
        const EditorSelection& selection);
    bool FrameVisibleScene(Renderer& renderer, Scene& scene, const EditorSceneDocument& document);
    std::string BurySelectionBelowSurface(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        float footingFraction);
    bool CopySelectionToClipboard(const EditorSceneDocument& document,
        const EditorSelection& selection,
        std::string& editorClipboard,
        std::string& outStatus);
    bool PasteObjectFromClipboard(EditorContext& ctx,
        EditorCommandStack& commandStack,
        std::string& editorClipboard,
        std::string& outStatus);
    bool DuplicateSelection(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        std::string& outStatus);
    bool DeleteSelection(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        std::string& outStatus);
    bool SetSelectionEnabled(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        bool enabled,
        std::string& outStatus);

    // EditorControllerState.cpp
    LevelCameraState CaptureLevelCameraState(const Camera& camera);
    bool CameraStateMatches(const LevelCameraState& lhs, const LevelCameraState& rhs);
    nlohmann::json BuildPanelStateJson(bool showContentBrowser,
        bool showOutliner,
        bool showInspector,
        bool showCommandHistory,
        bool showCommandBar,
        bool showModelChat,
        const ContentBrowserPanel& contentBrowser,
        const SceneOutlinerPanel& outliner,
        const MeshEditorPanel& meshEditor,
        const ViewportGizmo& viewportGizmo);
    void LoadEditorPanelState(bool& showContentBrowser,
        bool& showOutliner,
        bool& showInspector,
        bool& showCommandHistory,
        bool& showCommandBar,
        bool& showModelChat,
        ContentBrowserPanel& contentBrowser,
        SceneOutlinerPanel& outliner,
        MeshEditorPanel& meshEditor,
        ViewportGizmo& viewportGizmo);
    bool SaveEditorPanelState(const nlohmann::json& panelState);
    std::array<bool, kCameraBookmarkCount> LoadCameraBookmarkSlots(const std::string& levelPath);
    bool SaveLevelCameraState(const std::string& levelPath, const Camera& camera);
    bool StoreCameraBookmark(const std::string& levelPath, int slot, const Camera& camera);
    bool RecallCameraBookmark(Renderer& renderer,
        Scene& scene,
        const std::string& levelPath,
        int slot);
    bool RestoreLevelCameraState(Renderer& renderer, Scene& scene, const std::string& levelPath);
    bool ApplyLevelCameraStateToLoadOptions(const std::string& levelPath, LevelLoadOptions& options);
    void LoadEditorState(std::vector<std::string>& recentLevelPaths, int& selectionOutlineRadius,
        float& buryDepthPercent);
    LlmIntentSettings LoadIntentModelSettings();
    std::vector<std::string> LoadCommandBarHistory();
    bool SaveCommandBarHistory(const std::vector<std::string>& history);
    bool SaveCommandBarSession(const std::string& levelPath,
        const std::vector<IntentTurn>* turns);
    std::map<std::string, std::vector<IntentTurn>> LoadCommandBarSessions();
    bool SaveIntentModelSettings(const LlmIntentSettings& settings);
    bool SaveEditorState(const std::vector<std::string>& recentLevelPaths, int selectionOutlineRadius,
        float buryDepthPercent);
    bool RememberRecentLevel(std::vector<std::string>& recentLevelPaths, const std::string& path);
    bool ForgetRecentLevel(std::vector<std::string>& recentLevelPaths, const std::string& path);

    // EditorControllerLevels.cpp
    std::string DefaultOceanPresetPath();
    Math::float3 ZoneSpawnCentre(const Scene& scene);
    std::string PickDefaultMesh(const AssetRegistry& registry);
    bool HasEnvironmentObject(const EditorSceneDocument& document, const char* type);
    nlohmann::json BuildStaticMeshObjectJson(const Scene& scene, const AssetRegistry& registry);
    nlohmann::json BuildTransparentMeshObjectJson(const Scene& scene, const AssetRegistry& registry);
    nlohmann::json BuildParticleEmitterObjectJson(const Scene& scene);
    EditorObject BuildPointLightObject(const Scene& scene);
    EditorObject BuildSpotLightObject(const Scene& scene);
    EditorObject BuildTimeOfDayObject();
    EditorObject BuildSkyboxObject(const AssetRegistry& registry);
    EditorObject BuildSkyAtmosphereObject();
    EditorObject BuildVolumetricCloudObject();
    EditorObject BuildWindObject();
    EditorObject BuildCameraExposureObject();
    EditorObject BuildColorPipelineObject();
    EditorObject BuildGtaoObject(const Scene& scene);
    EditorObject BuildFreeCameraStartObject(const Scene& scene);
    void StartLevelFileDialog(bool saveAs,
        const std::string& currentPath,
        char (&directoryBuffer)[1024],
        char (&fileNameBuffer)[260],
        std::string& status);
    void ResetDocumentFromGeneratedLevel(EditorSceneDocument& document,
        const std::string& path,
        const nlohmann::json& root);
} // namespace editorcontroller

// The frame record names the namespace's types as EditorController.cpp did; every file that includes this header
// says the same using-directive.
using namespace editorcontroller;

// R21.1: what Draw's phases share for one frame -- its parameters, this frame's contexts (set once Draw has made
// them), the Level File dialog's two requests, and the helpers that were Draw's lambdas (BindCameraState,
// BindLevelFileOps: bodies verbatim, each capturing what it names from here). On Draw's stack; a phase takes it by
// reference and binds what it uses to the old local names.
struct EditorController::DrawFrame
{
    Renderer& renderer;
    Scene& scene;
    LevelManager& levelManager;
    bool logWindowOpen;
    EditorContext* ctx = nullptr;
    const EditorActionContext* actionCtx = nullptr;
    bool requestOpenLevelDialog = false;
    bool requestSaveLevelAsDialog = false;
    std::function<void(const std::string&, const LevelCameraState&)> markCameraStateSaved;
    std::function<bool(bool)> saveCurrentLevelCameraState;
    std::function<bool(const std::string&, bool, PendingLevelAction, std::string)> queueLevelPathLoad;
    std::function<bool(const std::string&)> openLevel;
    std::function<bool(const std::string&)> saveLevel;
    std::function<void()> beginOpenLevelDialog;
    std::function<void()> beginSaveLevelAsDialog;
    std::function<bool()> newLevel;
    std::function<void()> copySelection;
    std::function<void()> pasteObject;
    std::function<void(int)> recallCameraBookmark;
};

#endif // WITH_EDITOR
