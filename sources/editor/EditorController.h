#pragma once
#if WITH_EDITOR

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/game/PlayerStart.h"
#include "app/game/Job.h" // J2: game::LevelGameData (the race course in it)
#include "app/EditorPort.h" // R24: what the app drives, this implements
#include "editor/assets/AssetRegistry.h"
#include "editor/assets/AssetThumbnailCache.h"
#include "editor/commands/EditorCommandStack.h"
#include "editor/EditorHotkeys.h"
#include "editor/EditorExtensionRegistry.h"
#include "editor/EditorSelection.h"
#include "editor/scene/EditorSceneDocument.h"
#include "editor/ui/CommandBarPanel.h"
#include "editor/ui/CommandHistoryPanel.h"
#include "editor/ui/ContentBrowserPanel.h"
#include "editor/intent/LlmReaper.h"
#include "editor/intent/hosts/McpImportHost.h"
#include "editor/intent/hosts/McpDistHost.h"
#include "editor/intent/hosts/McpLevelHost.h"
#include "editor/intent/hosts/McpPlayHost.h"
#include "editor/intent/hosts/McpModelHost.h"
#include "editor/intent/hosts/McpThumbnailHost.h"
#include "editor/ui/ImportPanel.h"
#include "editor/ui/BuildDistributionPanel.h"
#include "editor/ui/InspectorPanel.h"
#include "editor/ui/MaterialEditorPanel.h"
#include "editor/ui/MeshEditorPanel.h"
#include "editor/ui/SceneOutlinerPanel.h"
#include "editor/ui/ViewportGizmo.h"

class Renderer;
class Scene;
class LevelManager;
struct LevelChangeRequest;

// Minimal Level Editor shell: owns open/closed state and draws a placeholder
// ImGui window. The content browser, outliner, and inspector panels arrive in
// later steps.
class EditorController final : public EditorPort
{
public:
    // The MRU list is already persisted in editor_state.json after every successful open/save.
    // Startup uses its first valid entry unless an explicit --level override was supplied.
    static std::string LoadLastOpenedLevelPath();

    // EditorPort (app/EditorPort.h, R24): what the app drives -- each call's comment is there.
    std::string LastOpenedLevelPath() const override { return LoadLastOpenedLevelPath(); }
    bool IsOpen() const override { return open_; }
    void SetOpen(bool open) override { open_ = open; }
    void ToggleOpen() override { open_ = !open_; }
    void Draw(Renderer& renderer, Scene& scene, LevelManager& levelManager, bool logWindowOpen) override;
    void ReleaseGpuResources(Renderer& renderer) override;
    bool RequestOpenLevelPath(LevelManager& levelManager,
        const std::string& path,
        bool preserveCameraTransform,
        bool bypassUnsavedChangesConfirmation = false) override;
    void OnLevelChangeRequestCompleted(const LevelChangeRequest& request,
        bool loaded,
        Renderer& renderer,
        Scene& scene,
        LevelManager& levelManager) override;
    bool ConsumeOpenOceanPresetEditorRequest() override
    {
        const bool requested = openOceanPresetEditorRequested_;
        openOceanPresetEditorRequested_ = false;
        return requested;
    }
    bool ConsumeToggleLogWindowRequest() override
    {
        const bool requested = toggleLogWindowRequested_;
        toggleLogWindowRequested_ = false;
        return requested;
    }
    PlayRequest ConsumePlayRequest() override
    {
        const PlayRequest request = playRequest_;
        playRequest_ = PlayRequest{};
        return request;
    }
    void SetPlaying(bool playing) override { playing_ = playing; }
    bool FindPlayerStart(game::PlayerStart& out) const override;
    void FindGameData(game::LevelGameData& out) const override;
    std::string KeepSimulation(Renderer& renderer, Scene& scene, LevelManager& levelManager) override;

private:
    enum class LevelFileDialogMode
    {
        None,
        Open,
        SaveAs
    };

    enum class PendingLevelAction
    {
        None,
        Open,
        Save,
        Reload,
        New
    };

    struct PanelStateSnapshot
    {
        bool showContentBrowser = true;
        bool showOutliner = true;
        bool showInspector = true;
        bool showCommandHistory = true;
        bool showCommandBar = false;
        bool showModelChat = false;
        ContentBrowserPanel::PersistentState contentBrowser;
        SceneOutlinerPanel::PersistentState outliner;
        MeshEditorPanel::PersistentState meshEditor;
        ViewportGizmo::PersistentState viewportGizmo;
    };

    PanelStateSnapshot CapturePanelState() const;
    static bool PanelStateMatches(const PanelStateSnapshot& a, const PanelStateSnapshot& b);

    // R21.1: Draw's phases, in its order; what they share for the frame is DrawFrame (EditorController.cpp).
    struct DrawFrame;
    void BindCameraState(DrawFrame& f);
    void InitFirstFrame(DrawFrame& f);
    void ServeMcpWhileClosed(DrawFrame& f);
    void PollAssetRegistry();
    void ApplyBootRequests(DrawFrame& f);
    void RegisterPanels();
    // R25: its runs of panels, each moved verbatim out of it, in its order.
    void RegisterAssetPanels();
    void RegisterBuildAndErrorPanels();
    void RegisterScenePanels();
    void BindLevelFileOps(DrawFrame& f);
    void HandleHotkeys(DrawFrame& f);
    void DrawMenuBar(DrawFrame& f);
    // R25: its menus, each moved verbatim out of it.
    void DrawMenuFile(DrawFrame& f);
    void DrawMenuEdit(DrawFrame& f);
    void DrawMenuCreate(DrawFrame& f);
    void DrawMenuOcean(DrawFrame& f);
    void DrawMenuWindow(DrawFrame& f);
    void DrawLevelStatus(DrawFrame& f);
    void DrawLevelFileDialog(DrawFrame& f);
    void DrawSelectionAndPlacement();
    void ServeMcp(DrawFrame& f);
    void WarmModelAndRunScripts(DrawFrame& f);
    void DrawPanelsAndPopups(DrawFrame& f);
    void SyncPanelState();

    bool open_ = false;
    bool firstOpenInitialized_ = false;
    bool extensionsRegistered_ = false;
    bool openOceanPresetEditorRequested_ = false;
    bool toggleLogWindowRequested_ = false;
    bool showContentBrowser_ = true;
    bool showOutliner_ = true;
    bool showInspector_ = true;
    bool showCommandHistory_ = true;
    // E1/E6: type a phrase, preview what it reaches, run it as one undoable entry. Off by
    // default -- it is a power tool beside the panels, not a fourth thing always on screen.
    bool showCommandBar_ = false;
    // Kept only so a layout saved before the two panels became one still loads; nothing
    // opens a window with it any more.
    bool showModelChat_ = false;
    // The model's own warmup: server started and system prompt prefilled, before anyone
    // types. Same frame delay as the harness, for the same reason -- the level's runtime
    // objects are still arriving over the first few frames and the prompt is built from them.
    bool modelWarmed_ = false;
    int modelWarmupFrames_ = 0;
    bool showImportPanel_ = false; // H3: import_staging -> engine assets window
    bool showBuildDistPanel_ = false; // File > Build Distribution... (docs/distribution_build_plan.md §8.4)
    bool showMeshEditor_ = false;  // J: dedicated Mesh Editor window (edits a .mesh.json)
    bool showMaterialEditor_ = false; // I2: Material Editor window (edits a data/materials/<name>.json)
    bool showLevelErrors_ = false; // J: level-errors window (missing geometry/material/textures)
    // Bury depth, as a PERCENT of the object's world height (End). It is the thickness of the
    // footing band that must end up under the surface, which is the same thing as how deep the
    // object ends up past contact -- see BurySelectionBelowSurface.
    float buryDepthPercent_ = 1.0f;
    int selectionOutlineRadius_ = 1;

    // J: per-object missing-asset problems (objectId.value -> messages). Rescanned when the loaded
    // level or an edit changes the document (see RefreshAssetErrorsIfStale). Consumed by the Level
    // Errors window and the outliner "Bad Assets" group.
    std::unordered_map<std::uint64_t, std::vector<std::string>> assetErrors_;
    std::uint64_t assetErrorsVersion_ = ~0ull;
    std::string   assetErrorsLevel_;
    std::size_t   assetErrorsCount_ = ~0ull;
    // Debounce for the scan above: it serialises every mesh object and stats the filesystem, while
    // ContentVersion bumps once per frame for the whole of a slider drag.
    std::uint64_t assetErrorsPendingVersion_ = ~0ull;
    double        assetErrorsDueTimeSec_ = 0.0;
    void RefreshAssetErrors();
    void RefreshAssetErrorsIfStale();
    AssetRegistry assetRegistry_;
    AssetThumbnailCache thumbnailCache_;
    ContentBrowserPanel contentBrowser_;
    ImportPanel importPanel_;
    BuildDistributionPanel buildDistPanel_;
    MeshEditorPanel meshEditor_;
    MaterialEditorPanel materialEditor_;
    SceneOutlinerPanel outliner_;
    InspectorPanel inspector_;
    CommandHistoryPanel commandHistory_;
    // Held for the whole editor session, so the model watchdog can tell that somebody is
    // still editing. FIRST among the members that matter here and deliberately not tied to
    // the command bar: an editor that never types a phrase is still an editor, and the
    // watchdog's rule is about sessions, not about model use.
    llmreaper::EditorSessionMark modelSessionMark_;
    CommandBarPanel commandBar_;

    // R21.2: MCP's door, editor/intent/hosts/McpImportHost.h -- it takes from the editor what it names here.
    McpImportHost mcpImportHost_{ importPanel_, showImportPanel_ };

    // R21.2: MCP's door, editor/intent/hosts/McpDistHost.h -- it takes from the editor what it names here.
    McpDistHost mcpDistHost_{ showBuildDistPanel_ };

    // R21.2: MCP's door, editor/intent/hosts/McpLevelHost.h -- it takes from the editor what it names here.
    McpLevelHost mcpLevelHost_{ document_, levelStatus_,
        [this] { return pendingLevelAction_ != PendingLevelAction::None; },
        [this](LevelManager& levelManager, const std::string& path)
        {
            return RequestOpenLevelPath(levelManager, path, /*preserveCameraTransform=*/false,
                                        /*bypassUnsavedChangesConfirmation=*/true);
        } };

    // R21.2: MCP's door, editor/intent/hosts/McpPlayHost.h -- it takes from the editor what it names here.
    McpPlayHost mcpPlayHost_{ playing_, [this](bool play, bool fromCamera)
        {
            playRequest_ = PlayRequest{ play ? PlayRequest::Kind::Play : PlayRequest::Kind::Stop, fromCamera, false }; // a script does not take the owner's mouse
        } };
    PlayRequest playRequest_;
    bool playing_ = false;

    // R21.2: MCP's door, editor/intent/hosts/McpModelHost.h -- it takes from the editor what it names here.
    McpModelHost mcpModelHost_{ commandBar_, modelWarmed_ };

    // R21.2: MCP's door, editor/intent/hosts/McpThumbnailHost.h -- it takes from the editor what it names here.
    McpThumbnailHost mcpThumbnailHost_{ assetRegistry_, thumbnailCache_,
        [this](Scene& scene) { UpdateThumbnailEnvironment(scene); } };
    // The thumbnails' environment: the level's skybox, as the Content Browser hands it (both callers).
    void UpdateThumbnailEnvironment(Scene& scene);
    ViewportGizmo viewportGizmo_;
    EditorHotkeys hotkeys_;
    EditorExtensionRegistry extensions_;
    EditorAssetId selectedAsset_;
    EditorSceneDocument document_;
    EditorSelection selection_;
    EditorCommandStack commandStack_;
    std::vector<std::string> recentLevelPaths_;
    std::string objectClipboard_;
    std::string levelStatus_;
    std::string lastSavedCameraLevelPath_;
    Math::float3 lastSavedCameraPosition_{ 0.0f, 0.0f, 0.0f };
    float lastSavedCameraYaw_ = 0.0f;
    float lastSavedCameraPitch_ = 0.0f;
    std::array<bool, 9> cameraBookmarkSlots_{};
    bool lastSavedCameraStateValid_ = false;
    double nextCameraStateSaveTimeSec_ = 0.0;
    double nextAssetRegistryPollTimeSec_ = 0.0;
    PendingLevelAction pendingLevelAction_ = PendingLevelAction::None;
    std::string pendingLevelPath_;
    nlohmann::json pendingNewLevelJson_;
    bool confirmOpenLevelPopupRequested_ = false;
    bool confirmOpenLevelPreserveCamera_ = false;
    std::string confirmOpenLevelPath_;
    nlohmann::json lastObservedPanelState_;
    PanelStateSnapshot lastObservedPanelStateSnapshot_;
    bool panelStateLoaded_ = false;
    bool panelStateDirty_ = false;
    double nextPanelStateSaveTimeSec_ = 0.0;
    LevelFileDialogMode levelFileDialogMode_ = LevelFileDialogMode::None;
    char levelFileDialogDirectory_[1024] = {};
    char levelFileDialogFileName_[260] = {};
    std::string levelFileDialogStatus_;
};

#endif // WITH_EDITOR
