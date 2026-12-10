#pragma once
#if WITH_EDITOR

#include <memory>
#include <string>

class LevelManager;
class Renderer;
class Scene;
struct LevelChangeRequest;
namespace game { struct PlayerStart; struct LevelGameData; }

// The Level Editor as the app drives it (architecture plan R24): AppController owns one, App's boot and Developer
// Controls ask it -- through this interface, which editor/EditorController implements, so app/ includes nothing of
// editor/ (R3.3f's EditorScriptHost goes the same way). MakeEditor() (EditorController.cpp) makes it; the comments of
// the calls moved here verbatim from EditorController.h on 2026-12-03.
class EditorPort
{
public:
    virtual ~EditorPort() = default;

    // The MRU list is already persisted in editor_state.json after every successful open/save.
    // Startup uses its first valid entry unless an explicit --level override was supplied.
    virtual std::string LastOpenedLevelPath() const = 0;

    virtual bool IsOpen() const = 0;
    virtual void SetOpen(bool open) = 0;
    virtual void ToggleOpen() = 0;
    virtual void Draw(Renderer& renderer, Scene& scene, LevelManager& levelManager, bool logWindowOpen) = 0;
    // Shutdown, before the renderer's: the editor's GPU textures (thumbnails, icon atlases) go while the device is
    // there -- the controller itself outlives it, and the debug layer's exit report named them live.
    virtual void ReleaseGpuResources(Renderer& renderer) = 0;
    virtual bool RequestOpenLevelPath(LevelManager& levelManager,
        const std::string& path,
        bool preserveCameraTransform,
        bool bypassUnsavedChangesConfirmation = false) = 0;
    virtual void OnLevelChangeRequestCompleted(const LevelChangeRequest& request,
        bool loaded,
        Renderer& renderer,
        Scene& scene,
        LevelManager& levelManager) = 0;

    // The Ocean menu's "Preset Editor" item requests opening the F7 ocean controls
    // window (owned by DeveloperWindow). AppController routes this after Draw.
    virtual bool ConsumeOpenOceanPresetEditorRequest() = 0;

    // Window > Session Log toggles the viewer owned by DeveloperWindow. AppController routes the
    // request after Draw so the editor does not take ownership of an app-level window.
    virtual bool ConsumeToggleLogWindowRequest() = 0;

    // The play session (docs/play_mode_plan.md) is AppController's: it puts this editor away and gives it back. The Play buttons and MCP ask here, and it takes the request after Draw.
    struct PlayRequest
    {
        enum class Kind { None, Play, Stop } kind = Kind::None;
        bool fromCamera = false;
        bool takeMouse = true;
    };
    virtual PlayRequest ConsumePlayRequest() = 0;
    virtual void SetPlaying(bool playing) = 0;
    // The level's Player Start as the document has it now. False = none: Play starts from the camera.
    virtual bool FindPlayerStart(game::PlayerStart& out) const = 0;
    // The level's game data as the document has it now (the marks' "raceGate", the boats' "raceBot", the jobs, the
    // boards -- game::ReadGameKeys, the level file's reader): what Play starts with. `out.course.level` is left alone.
    virtual void FindGameData(game::LevelGameData& out) const = 0;
    // K in Play, UE's Keep Simulation Changes: the selection's bodies if any of them moved, else every body that moved, one undo entry. What happened, for the HUD.
    virtual std::string KeepSimulation(Renderer& renderer, Scene& scene, LevelManager& levelManager) = 0;
};

// The Level Editor (editor/EditorController.cpp). AppController makes its one at construction, where it held it by value.
std::unique_ptr<EditorPort> MakeEditor();

// "--seam-ratio=<geometry>[,<geometry>...]" (app/BootTools.cpp reads the switch): how OPEN each submesh's surface is,
// measured exactly as the importer measures it, the twoSided it would write and its leaf-card verdict, one log line a
// submesh (editor/assets/MaterialFileGen.cpp, materialgen's own answers). Returns the geometries that could not be read.
int RunSeamRatioTool(const std::string& list);

#endif // WITH_EDITOR
