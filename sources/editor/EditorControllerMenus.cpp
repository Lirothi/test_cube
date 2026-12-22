#include "editor/EditorControllerInternal.h"
#if WITH_EDITOR

#include "core/vfs/Vfs.h"
#include "app/scene/GtaoSettingsJson.h"
#include "app/scene/SkyAtmosphereSettingsJson.h"
#include "app/scene/VolumetricCloudSettingsJson.h"
#include "app/scene/TimeOfDaySettingsJson.h"

#include <cctype>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "rendering/view/Camera.h"
#include "app/App.h"
#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "editor/commands/CreateDocumentObjectCommand.h"
#include "editor/scene/EditorZone.h"
#include "editor/scene/EditorPlayerStart.h"
#include "editor/scene/EditorJob.h" // J3: Create > Job
#include "editor/EditorFraming.h"   // J3: a job where the camera looks
#include "editor/commands/CreateEnvironmentCommand.h"
#include "editor/commands/SpawnMeshCommand.h"
#include "editor/intent/EditorActionRegistry.h"
#include "ocean/OceanRenderConfigJson.h"
#include "rendering/core/PhotographicSettingsJson.h"
#include "rendering/lighting/Skybox.h"
#include "ocean/OceanSimulation.h"
#include "app/Systems.h"

// R21.3: the Level Editor's menu bar, its hotkeys and the level's status lines.
namespace editorcontroller
{
    bool MenuItemWithDisabledReason(const char* label, bool enabled, const char* disabledReason)
    {
        const bool pressed = ImGui::MenuItem(label, nullptr, false, enabled);
        if (!enabled && disabledReason &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%s", disabledReason);
        }
        return pressed;
    }

    void ShowDisabledItemTooltip(bool disabled, const char* reason)
    {
        if (disabled && reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%s", reason);
        }
    }
} // namespace editorcontroller

// R21.3: the helpers live in namespace editorcontroller (EditorControllerInternal.h), split by responsibility over
// EditorController*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace editorcontroller;

// R21.1: Draw's phase -- this frame's hotkeys.
void EditorController::HandleHotkeys(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    Renderer& renderer = f.renderer;
    Scene& scene = f.scene;
    EditorContext& ctx = *f.ctx;
    const EditorActionContext& actionCtx = *f.actionCtx;
    const auto& markCameraStateSaved = f.markCameraStateSaved;
    const auto& saveLevel = f.saveLevel;
    const auto& beginSaveLevelAsDialog = f.beginSaveLevelAsDialog;
    const auto& copySelection = f.copySelection;
    const auto& pasteObject = f.pasteObject;
    const auto& recallCameraBookmark = f.recallCameraBookmark;
    const EditorHotkeyActions hotkeyActions = hotkeys_.Poll(viewportGizmo_);
    if (hotkeyActions.undo)
    {
        commandStack_.Undo(ctx);
    }
    if (hotkeyActions.redo)
    {
        commandStack_.Redo(ctx);
    }
    if (hotkeyActions.save)
    {
        if (document_.LevelPath().empty())
        {
            beginSaveLevelAsDialog();
        }
        else
        {
            saveLevel(document_.LevelPath());
        }
    }
    if (hotkeyActions.storeCameraBookmark >= 0)
    {
        const std::string levelPath = NormalizeLevelPath(document_.LevelPath());
        const int slot = hotkeyActions.storeCameraBookmark;
        if (levelPath.empty())
        {
            levelStatus_ = "Save the level before storing camera bookmarks";
        }
        else if (StoreCameraBookmark(levelPath, slot, scene.CameraRef()))
        {
            cameraBookmarkSlots_[static_cast<std::size_t>(slot)] = true;
            markCameraStateSaved(levelPath, CaptureLevelCameraState(scene.CameraRef()));
            levelStatus_ = "Stored camera bookmark " + std::to_string(slot + 1);
        }
        else
        {
            levelStatus_ = "Failed to store camera bookmark " + std::to_string(slot + 1);
        }
    }
    if (hotkeyActions.recallCameraBookmark >= 0)
    {
        recallCameraBookmark(hotkeyActions.recallCameraBookmark);
    }
    if (hotkeyActions.duplicateSelection)
    {
        DuplicateSelection(actionCtx, commandStack_, levelStatus_);
    }
    if (hotkeyActions.copySelection)
    {
        copySelection();
    }
    if (hotkeyActions.pasteObject)
    {
        pasteObject();
    }
    if (hotkeyActions.deleteSelection)
    {
        DeleteSelection(actionCtx, commandStack_, levelStatus_);
    }
    if (hotkeyActions.focusSelection)
    {
        if (!FrameSelection(renderer, scene, document_, selection_))
        {
            levelStatus_ = "Nothing to frame";
        }
    }
    if (hotkeyActions.frameScene)
    {
        if (!FrameVisibleScene(renderer, scene, document_))
        {
            levelStatus_ = "No visible objects to frame";
        }
    }
    if (hotkeyActions.burySelectionBelowSurface)
    {
        levelStatus_ = BurySelectionBelowSurface(actionCtx, commandStack_, buryDepthPercent_ * 0.01f);
    }
    if (hotkeyActions.clearSelection)
    {
        selection_.Clear();
    }
}

// R21.1: Draw's phase -- the Level Editor window's menu bar.
void EditorController::DrawMenuBar(DrawFrame& f)
{
    if (ImGui::BeginMenuBar())
    {
        DrawMenuFile(f);
        DrawMenuEdit(f);
        DrawMenuCreate(f);
        DrawMenuOcean(f);
        // Only what is looked at. The world runs in Play, and Keep is K there: the level stands still while it is edited (docs/play_mode_plan.md).
        if (ImGui::BeginMenu("Physics"))
        {
            physics::Settings& settings = physics::GameSettings();
            bool showShapes = settings.debug != 0;
            if (ImGui::MenuItem("Show Collision", nullptr, &showShapes)) { settings.debug = showShapes ? 1 : 0; }
            ImGui::EndMenu();
        }
        DrawMenuWindow(f);
        ImGui::EndMenuBar();
    }
}

// R25: DrawMenuBar's File menu, as it was there.
void EditorController::DrawMenuFile(DrawFrame& f)
{
    // Draw's locals this menu uses (DrawFrame).
    const auto& saveCurrentLevelCameraState = f.saveCurrentLevelCameraState;
    const auto& queueLevelPathLoad = f.queueLevelPathLoad;
    const auto& openLevel = f.openLevel;
    const auto& saveLevel = f.saveLevel;
    const auto& beginOpenLevelDialog = f.beginOpenLevelDialog;
    const auto& beginSaveLevelAsDialog = f.beginSaveLevelAsDialog;
    const auto& newLevel = f.newLevel;
    if (ImGui::BeginMenu("File"))
    {
        if (ImGui::MenuItem("New Level"))
        {
            newLevel();
        }
        if (ImGui::MenuItem("Open Level..."))
        {
            beginOpenLevelDialog();
        }
        if (ImGui::MenuItem("Save Level"))
        {
            if (document_.LevelPath().empty())
            {
                beginSaveLevelAsDialog();
            }
            else
            {
                saveLevel(document_.LevelPath());
            }
        }
        if (ImGui::MenuItem("Save Level As..."))
        {
            beginSaveLevelAsDialog();
        }
        if (MenuItemWithDisabledReason("Reload Level",
                !document_.LevelPath().empty(),
                "Save the level to a file before reloading it."))
        {
            saveCurrentLevelCameraState(true);
            const std::string reloadPath = NormalizeLevelPath(document_.LevelPath());
            if (!reloadPath.empty())
            {
                queueLevelPathLoad(reloadPath, true, PendingLevelAction::Reload, "Reloading " + reloadPath);
            }
        }
        const bool hasRecentLevels = !recentLevelPaths_.empty();
        if (ImGui::BeginMenu("Recent Levels", hasRecentLevels))
        {
            const std::vector<std::string> recentSnapshot = recentLevelPaths_;
            for (const std::string& recentPath : recentSnapshot)
            {
                if (ImGui::MenuItem(recentPath.c_str()))
                {
                    openLevel(recentPath);
                }
            }
            ImGui::EndMenu();
        }
        ShowDisabledItemTooltip(!hasRecentLevels, "No recently opened levels.");
        ImGui::Separator();
        // docs/distribution_build_plan.md §8.4: a profile, its levels, a build of the game (tools/build_dist.py).
        if (ImGui::MenuItem("Build Distribution...", nullptr, showBuildDistPanel_))
        {
            showBuildDistPanel_ = !showBuildDistPanel_;
        }
        ImGui::EndMenu();
    }
}

// R25: DrawMenuBar's Edit menu, as it was there.
void EditorController::DrawMenuEdit(DrawFrame& f)
{
    // Draw's locals this menu uses (DrawFrame).
    Scene& scene = f.scene;
    const EditorActionContext& actionCtx = *f.actionCtx;
    const auto& copySelection = f.copySelection;
    const auto& pasteObject = f.pasteObject;
    if (ImGui::BeginMenu("Edit"))
    {
        if (ImGui::MenuItem("Copy", "Ctrl+C"))
        {
            copySelection();
        }
        if (ImGui::MenuItem("Paste", "Ctrl+V"))
        {
            pasteObject();
        }
        ImGui::Separator();
        bool canSnapBelow = false;
        for (const EditorObjectId id : selection_.Ordered())
        {
            const EditorObject* snapObject = document_.Find(id);
            const RenderableObjectBase* snapRuntime = scene.FindEditorObject(id.value);
            if (snapObject && snapRuntime && snapRuntime->As<RenderableObject>())
            {
                canSnapBelow = true;
                break;
            }
        }
        if (ImGui::MenuItem("Bury Below Surface", "End", false, canSnapBelow))
        {
            levelStatus_ = BurySelectionBelowSurface(actionCtx, commandStack_, buryDepthPercent_ * 0.01f);
        }
        ShowDisabledItemTooltip(!canSnapBelow,
            "Select a mesh to sink it until every one of its vertices is under the surface below it.");
        ImGui::EndMenu();
    }
}

// R25: DrawMenuBar's Create menu, as it was there.
void EditorController::DrawMenuCreate(DrawFrame& f)
{
    // Draw's locals this menu uses (DrawFrame).
    Scene& scene = f.scene;
    EditorContext& ctx = *f.ctx;
    if (ImGui::BeginMenu("Create"))
    {
        if (ImGui::MenuItem("Player Start"))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateDocumentObjectCommand>(editorplayerstart::BuildObject(scene)));
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Where Play starts: its feet where the camera looks, facing as it faces. Without one Play starts from the camera.");
        }
        if (ImGui::BeginMenu("Job"))
        {
            // J3: what the player is paid for, taken at a job board; its beacon where the camera looks.
            for (const game::JobKind kind : game::kJobKindsPlayed)
            {
                std::string label = game::JobKindTitle(kind);
                label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
                if (ImGui::MenuItem(label.c_str()))
                {
                    commandStack_.Execute(ctx, std::make_unique<CreateDocumentObjectCommand>(
                        editorjob::BuildObject(document_, kind, editorframing::WhereTheCameraLooks(scene))));
                }
            }
            ImGui::EndMenu();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("A job: what the player is paid for, taken at a job board (an object marked Job board, Inspector > Game).\n"
                              "Race: against the level's race bots on a course. Time trial: alone, against the clock.\n"
                              "Lights: lamps the player buys. Delivery: boxes from one zone to another at a helm. Salvage: boxes taken up off the water.\n"
                              "Chase: a boat runs away along a course, caught before it has run its laps.\n"
                              "Its beacon stands where the camera looks; its keys are the Inspector's Job section.");
        }
        if (ImGui::BeginMenu("Camera"))
        {
            if (ImGui::MenuItem("Free Camera Start"))
            {
                commandStack_.Execute(ctx, std::make_unique<CreateDocumentObjectCommand>(
                    BuildFreeCameraStartObject(scene)));
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Zone"))
        {
            // Placed where the camera is looking, which is where anyone about to
            // draw a region is already looking. Named uniquely so two zones can be
            // told apart in a phrase; renaming is a rename away.
            const auto createZone = [&](editorzone::Shape shape, const char* prefix)
            {
                const Math::float3 centre = ZoneSpawnCentre(scene);
                int ordinal = 1;
                for (const EditorObject& object : document_.Objects())
                {
                    if (object.type == editorzone::kTypeName)
                    {
                        ++ordinal;
                    }
                }
                commandStack_.Execute(ctx, std::make_unique<CreateDocumentObjectCommand>(
                    editorzone::BuildObject(shape, centre, 25.0f,
                        std::string(prefix) + " " + std::to_string(ordinal))));
            };
            if (ImGui::MenuItem("Circle"))
            {
                createZone(editorzone::Shape::Circle, "Zone");
            }
            if (ImGui::MenuItem("Rectangle"))
            {
                createZone(editorzone::Shape::Rect, "Zone");
            }
            if (ImGui::MenuItem("Spline"))
            {
                createZone(editorzone::Shape::Spline, "Path");
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Mesh"))
        {
            const std::string defaultMesh = PickDefaultMesh(assetRegistry_);
            if (MenuItemWithDisabledReason("Static Mesh", !defaultMesh.empty(),
                    "No mesh assets are available."))
            {
                commandStack_.Execute(ctx, std::make_unique<SpawnMeshCommand>(
                    BuildStaticMeshObjectJson(scene, assetRegistry_)));
            }
            if (MenuItemWithDisabledReason("Transparent Mesh", !defaultMesh.empty(),
                    "No mesh assets are available."))
            {
                commandStack_.Execute(ctx, std::make_unique<SpawnMeshCommand>(
                    BuildTransparentMeshObjectJson(scene, assetRegistry_)));
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Light"))
        {
            const bool hasTimeOfDay = HasEnvironmentObject(document_, "timeOfDay");
            if (ImGui::MenuItem("Point Light"))
            {
                commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                    BuildPointLightObject(scene)));
            }
            if (ImGui::MenuItem("Spot Light"))
            {
                commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                    BuildSpotLightObject(scene)));
            }
            if (MenuItemWithDisabledReason("Time of Day", !hasTimeOfDay,
                    "This level already has a Time of Day (it drives the sun and the moon)."))
            {
                commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                    BuildTimeOfDayObject()));
            }
            ImGui::EndMenu();
        }
        const bool hasSkybox = HasEnvironmentObject(document_, "skybox");
        if (MenuItemWithDisabledReason("Skybox", !hasSkybox,
                "This level already has a skybox."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildSkyboxObject(assetRegistry_)));
        }
        // One wind per level: it is a global singleton driving BOTH the foliage sway and the
        // ocean's wave direction/force, so a second one would just fight the first.
        // B6.2: the procedural atmosphere is an OBJECT, as it is in UE -- adding it is
        // what makes the level procedural, removing it returns to the cubemap.
        const bool hasSkyAtmosphere = HasEnvironmentObject(document_, "skyAtmosphere");
        if (MenuItemWithDisabledReason("Sky Atmosphere", !hasSkyAtmosphere,
                "This level already has a sky atmosphere."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildSkyAtmosphereObject()));
        }
        const bool hasVolumetricCloud = HasEnvironmentObject(document_, "volumetricCloud");
        if (MenuItemWithDisabledReason("Volumetric Cloud", !hasVolumetricCloud,
                "This level already has volumetric clouds."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildVolumetricCloudObject()));
        }
        const bool hasWind = HasEnvironmentObject(document_, "wind");
        if (MenuItemWithDisabledReason("Wind", !hasWind,
                "This level already has a wind entity."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildWindObject()));
        }
        // One photographic camera per level: it is the camera, not a light.
        const bool hasCameraExposure = HasEnvironmentObject(document_, "cameraExposure");
        if (MenuItemWithDisabledReason("Camera Exposure", !hasCameraExposure,
                "This level already has camera exposure settings."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildCameraExposureObject()));
        }
        const bool hasGtao = HasEnvironmentObject(document_, "gtao");
        if (MenuItemWithDisabledReason("Ambient Occlusion (GTAO)", !hasGtao,
                "This level already has a GTAO block."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildGtaoObject(scene)));
        }
        const bool hasColorPipeline = HasEnvironmentObject(document_, "colorPipeline");
        if (MenuItemWithDisabledReason("Color Pipeline", !hasColorPipeline,
                "This level already has a color pipeline."))
        {
            commandStack_.Execute(ctx, std::make_unique<CreateEnvironmentCommand>(
                BuildColorPipelineObject()));
        }
        if (ImGui::BeginMenu("VFX"))
        {
            if (ImGui::MenuItem("Particle Emitter"))
            {
                commandStack_.Execute(ctx, std::make_unique<SpawnMeshCommand>(
                    BuildParticleEmitterObjectJson(scene)));
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
}

// R25: DrawMenuBar's Ocean menu, as it was there.
void EditorController::DrawMenuOcean(DrawFrame& f)
{
    // Draw's locals this menu uses (DrawFrame).
    Renderer& renderer = f.renderer;
    Scene& scene = f.scene;
    if (ImGui::BeginMenu("Ocean"))
    {
        bool hasOcean = false;
        for (const EditorObject& e : document_.Environment())
        {
            if (e.type == "ocean") { hasOcean = true; break; }
        }
        if (MenuItemWithDisabledReason("Create Ocean", !hasOcean,
                "This level already has an ocean."))
        {
            const std::string preset = DefaultOceanPresetPath();
            if (CreateLiveOcean(renderer, scene, preset, levelStatus_))
            {
                EditorObject oceanEntity;
                oceanEntity.id = document_.AllocateId();
                oceanEntity.type = "ocean";
                oceanEntity.name = "Ocean";
                oceanEntity.properties = nlohmann::json::object();
                oceanEntity.properties["enabled"] = true;
                oceanEntity.properties["preset"] = preset;
                if (const OceanSimulation* ocean = Systems::GetOceanSimulation())
                {
                    oceanEntity.properties["render"] =
                        OceanRenderConfigJson::ToJson(ocean->GetRenderConfig());
                }
                document_.Environment().push_back(std::move(oceanEntity));
                document_.SetDirty(true);
            }
        }
        if (MenuItemWithDisabledReason("Remove Ocean", hasOcean,
                "This level has no ocean to remove."))
        {
            DestroyLiveOcean(renderer, scene);
            std::vector<EditorObject>& env = document_.Environment();
            for (auto it = env.begin(); it != env.end(); ++it)
            {
                if (it->type == "ocean")
                {
                    selection_.Remove(it->id);
                    env.erase(it);
                    break;
                }
            }
            document_.SetDirty(true);
        }
        ImGui::Separator();
        if (MenuItemWithDisabledReason("Open Preset Editor...", hasOcean,
                "Create an ocean before opening its preset editor."))
        {
            openOceanPresetEditorRequested_ = true;
        }
        ImGui::EndMenu();
    }
}

// R25: DrawMenuBar's Window menu, as it was there.
void EditorController::DrawMenuWindow(DrawFrame& f)
{
    // Draw's locals this menu uses (DrawFrame).
    const bool logWindowOpen = f.logWindowOpen;
    if (ImGui::BeginMenu("Window"))
    {
        // R10.1: every registered panel that shows in the list, in its order (the registry's) -- no list of names.
        for (const std::unique_ptr<IEditorPanel>& panel : extensions_.Panels())
        {
            if (!panel->ShowInWindowList())
            {
                continue;
            }
            bool visible = panel->IsVisible();
            const std::string label(panel->Label());
            if (ImGui::MenuItem(label.c_str(), nullptr, &visible))
            {
                panel->SetVisible(visible);
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Session Log", nullptr, logWindowOpen))
        {
            toggleLogWindowRequested_ = true;
        }
        ImGui::EndMenu();
    }
}

// R21.1: Draw's phase -- the Level Editor window's Play buttons, the level's status and the camera bookmarks.
void EditorController::DrawLevelStatus(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    bool& requestOpenLevelDialog = f.requestOpenLevelDialog;
    bool& requestSaveLevelAsDialog = f.requestSaveLevelAsDialog;
    const auto& recallCameraBookmark = f.recallCameraBookmark;
    // UE's Play: Alt+P here or with the panels closed. The panels go, the world runs, Esc stops it and everything is back as it was. Under the menu bar and not in it: this
    // panel is narrow, and the bar is cut off before its end.
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.47f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.60f, 0.30f, 1.0f));
    if (ImGui::Button("Play")) { playRequest_ = PlayRequest{ PlayRequest::Kind::Play, false, true }; }
    ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Alt+P. From the level's Player Start, from the camera without one.\nWASD, the mouse, Space, Shift, C. Esc stops; F8 ejects; Shift+F1 frees the mouse.\n"
                          "K writes the bodies' poses into the LEVEL (UE's Keep Simulation Changes): Stop no longer puts\n"
                          "them back, Ctrl+Z after Stop does. Not an anchor.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Play From Camera")) { playRequest_ = PlayRequest{ PlayRequest::Kind::Play, true, true }; }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("UE's Play From Here: the player falls from where the camera stands, Player Start or not.");
    }

    if (requestOpenLevelDialog || requestSaveLevelAsDialog)
    {
        const bool saveAs = requestSaveLevelAsDialog;
        levelFileDialogMode_ = saveAs ? LevelFileDialogMode::SaveAs : LevelFileDialogMode::Open;
        StartLevelFileDialog(saveAs, document_.LevelPath(), levelFileDialogDirectory_, levelFileDialogFileName_, levelFileDialogStatus_);
        ImGui::OpenPopup("Level File");
    }

    const std::string levelPath = NormalizeLevelPath(document_.LevelPath());
    ImGui::Text("Level: %s", levelPath.empty() ? "(untitled)" : levelPath.c_str());
    if (document_.IsDirty())
    {
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.24f, 1.0f), "Unsaved Changes");
    }
    else
    {
        ImGui::TextDisabled("Saved");
    }
    ImGui::Text("Objects: %d", static_cast<int>(document_.Objects().size()));
    if (!levelStatus_.empty())
    {
        ImGui::TextDisabled("%s", levelStatus_.c_str());
    }

    std::size_t visibleBookmarkCount = 0;
    for (bool stored : cameraBookmarkSlots_)
    {
        visibleBookmarkCount += stored ? 1 : 0;
    }
    if (visibleBookmarkCount > 0)
    {
        ImGui::Separator();
        ImGui::TextUnformatted("Camera Bookmarks");
        std::size_t displayedBookmarkCount = 0;
        for (std::size_t index = 0; index < cameraBookmarkSlots_.size(); ++index)
        {
            if (!cameraBookmarkSlots_[index])
            {
                continue;
            }

            if (displayedBookmarkCount > 0)
            {
                ImGui::SameLine();
            }
            char label[16];
            std::snprintf(label, sizeof(label), "%zu", index + 1);
            if (ImGui::Button(label, ImVec2(28.0f, 0.0f)))
            {
                recallCameraBookmark(static_cast<int>(index));
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Recall camera bookmark %zu", index + 1);
            }
            ++displayedBookmarkCount;
        }
    }
}

#endif // WITH_EDITOR
