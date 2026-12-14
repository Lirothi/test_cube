#include "editor/EditorController.h"
#include "core/threading/ThreadRole.h" // R16.10: a park instead of a GPU idle
#include "core/vfs/Vfs.h"
#include "core/diagnostics/BootProfile.h"
#include "core/logging/Log.h"
#if WITH_EDITOR

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/App.h"
#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "app/scene/SceneObjectFactory.h"
#include "assets/AssetInvalidation.h"      // what one import rewrote, so the caches can drop it
#include "core/diagnostics/ArtifactWriter.h"    // the invalidation verdict rides the import's own log
#include "materials/MaterialDataManager.h" // built MaterialData is path-keyed too
#include "materials/Texture2D.h"           // shared-texture index: evicted per path on re-import
#include "materials/TextureDecodeCache.h"  // decoded images, same
#include "rendering/meshes/MeshManager.h" // import completion drops the geometry cache
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "editor/EditorContext.h"
#include "editor/EditorFraming.h"
#include "editor/EditorControllerInternal.h"
#include "editor/scene/EditorPlayerStart.h"
#include "app/game/JobJson.h" // J2: ReadGameKeys -- the race's keys, a job, a board
#include "editor/commands/CompositeCommand.h"
#include "editor/commands/PasteObjectCommand.h"
#include "editor/commands/SetPhysicsCommand.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/McpUiDriver.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "ocean/OceanRenderable.h"
#include "rendering/core/Renderer.h"
#include "rendering/core/UploadBatch.h"
#include "rendering/lighting/Skybox.h"
#include "ocean/OceanSimulation.h"
#include "app/Systems.h"
#include "app/harness/IntentHarness.h" // R3.3f: --intent / --chat / --then

namespace editorcontroller
{
    // P6B. Seeded from the SCENE's current values, not from struct defaults: the dev window edits
    // the scene copy live, so "add the object" should capture what is on screen rather than snapping
    // the level back to neutral.
    // Placed static meshes whose geometry comes from under `assetPrefix` ("models/<name>"). The
    // prefix covers both models/<name>/<name>.mesh.json and the split-node
    // models/<name>/<name>_node_<part>.mesh.json that "Split by top-level nodes" produces.
    std::vector<EditorObjectId> PlacedMeshesUnderAsset(EditorContext& ctx,
        const std::string& assetPrefix)
    {
        const auto normalize = [](std::string s)
        {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        };
        const std::string want = normalize(assetPrefix);

        std::vector<EditorObjectId> targets;
        for (const EditorObject& obj : ctx.document.Objects())
        {
            if (obj.type != "staticMesh") { continue; }
            const std::string m = normalize(jsonfield::Value(obj.properties, "mesh", std::string()));
            if (!m.empty() && m.rfind(want, 0) == 0) { targets.push_back(obj.id); }
        }
        return targets;
    }

    // Placed static meshes whose EFFECTIVE material (after mesh-asset + slot resolution) is one of
    // `names`, so both inline `material`/`materials` overrides and materials inherited from a
    // `.mesh.json` count. Mirrors MaterialEditorPanel::ApplyToScene's selection.
    std::vector<EditorObjectId> PlacedMeshesUsingMaterials(EditorContext& ctx,
        const std::vector<std::string>& names)
    {
        std::vector<EditorObjectId> targets;
        if (names.empty()) { return targets; }

        const auto wanted = [&names](const nlohmann::json& value)
        {
            return value.is_string() &&
                   std::find(names.begin(), names.end(), value.get<std::string>()) != names.end();
        };
        for (const EditorObject& obj : ctx.document.Objects())
        {
            if (obj.type != "staticMesh") { continue; }
            const nlohmann::json eff =
                SceneObjectFactory::ResolveMeshAsset(EditorSceneDocument::ObjectToJson(obj));
            bool hit = eff.contains("material") && wanted(eff["material"]);
            if (!hit && eff.contains("materials") && eff["materials"].is_array())
            {
                for (const auto& slot : eff["materials"])
                {
                    if (wanted(slot)) { hit = true; break; }
                }
            }
            if (hit) { targets.push_back(obj.id); }
        }
        return targets;
    }

    // Rebuild the runtime objects for `targets` from the document. This bypasses the command stack,
    // so it owns the two follow-ups: masked groups cache MaterialData-owned SRVs in the shadow
    // caster data, and the RT bindless caches them per mesh.
    int RespawnPlacedMeshes(EditorContext& ctx, const std::vector<EditorObjectId>& targets)
    {
        if (targets.empty()) { return 0; }

        // One park and one upload batch for the whole set, not per object: a grove is dozens
        // of instances. (The GPU idles once after, in RefreshGpuSceneForEditor.)
        threading::ParkRenderForGame("EditorController"); // R16.10: a park, no GPU idle
        UploadBatch uploads;
        if (!uploads.Begin(&ctx.renderer)) { return 0; }

        int applied = 0;
        for (const EditorObjectId id : targets)
        {
            // No live runtime: the document is all there is. NOT "disabled" -- the editor loads a
            // disabled object too, hidden, and respawning it must keep it hidden.
            if (ctx.scene.FindEditorObject(id.value) == nullptr) { continue; }
            const EditorObject* obj = ctx.document.Find(id);
            if (!obj) { continue; }
            const nlohmann::json json = EditorSceneDocument::ObjectToJson(*obj);
            std::unique_ptr<RenderableObjectBase> runtime =
                SceneObjectFactory::CreateStaticMeshFromJson(json);
            if (!runtime) { continue; }
            ctx.scene.RemoveEditorObject(id.value);
            ctx.scene.AddInitializedEditorObject(ctx.renderer, uploads, id.value, std::move(runtime),
                obj->enabled);
            ++applied;
        }
        (void)uploads.Submit(&ctx.renderer); // R16.10: with the hand-over (render::deferred)
        if (applied > 0)
        {
            ctx.scene.RefreshGpuSceneForEditor(ctx.renderer);
            ctx.scene.InvalidateRaytracing();
        }
        return applied;
    }

    // Appended to the import's OWN log, so one file tells the whole story: what was converted, and
    // then what the running session dropped because of it. Counts rather than a "done" line -- a
    // zero where a number belongs is how you find out the eviction matched nothing, which is
    // exactly the failure this code exists to prevent and the one that looks like success.
    void LogImportInvalidation(const std::string& line)
    {
        diag::WriteArtifactf("asset_import.log", diag::ArtifactMode::Append, "%s\n", line.c_str());
    }

    // A material definition the preset table keys by FILE STEM: data/materials/<name>.json, flat.
    // A nested one (data/materials/_sweep/a0.json) is excluded on purpose -- the level may name it
    // with its subfolder, so the stem is not its preset key, and guessing wrong would register a
    // second entry under the wrong name. The importer only writes flat ones anyway.
    bool IsMaterialDefinition(const std::string& path)
    {
        const std::string p = assets::NormalizeAssetPath(path);
        static const std::string kPrefix = "data/materials/";
        if (p.rfind(kPrefix, 0) != 0) { return false; }
        if (p.find('/', kPrefix.size()) != std::string::npos) { return false; }
        return p.size() > kPrefix.size() + 5 && p.compare(p.size() - 5, 5, ".json") == 0;
    }

    // The sky is not held in any cache -- the live Skybox object IS the retention: it uploads the
    // cube, its two F7 IBL derivatives and the shared BRDF LUT once in Init and then keeps them for
    // its own lifetime. So a re-imported sky needs the cube's version of a respawn, which is
    // re-applying the environment entity (ApplySkybox builds a fresh Skybox straight from disk).
    // This is the case that cost the debugging time: the .dds on disk was verifiably correct and
    // the viewport kept showing the previous import.
    bool RefreshSkyboxIfRewritten(EditorContext& ctx, const assets::InvalidationSet& rewritten)
    {
        const Skybox* sky = ctx.scene.GetSkybox();
        if (!sky || sky->GetPath().empty()) { return false; }

        std::filesystem::path stem(sky->GetPath());
        stem.replace_extension();
        const bool stale =
            rewritten.Contains(sky->GetPath()) ||
            rewritten.Contains(stem.wstring() + L"_spec.dds") ||
            rewritten.Contains(stem.wstring() + L"_diffuse.dds") ||
            rewritten.Contains(std::wstring(L"textures/brdf_lut.dds"));
        if (!stale) { return false; }

        for (const EditorObject& env : ctx.document.Environment())
        {
            if (env.type == "skybox")
            {
                EnvironmentRuntime::Apply(ctx, env);
                return true;
            }
        }
        return false;
    }

    // A re-import REWRITES files the running session is already holding: baked geometry, texture
    // bytes, material definitions, the sky cube. Nothing keyed on a path notices by itself, so the
    // asset ends up verifiably correct on disk while the viewport keeps showing the previous import
    // until a restart. `written` is the importer's own list of what it produced (see
    // ImportPanel::LastImportedFiles), which is what lets each cache drop exactly those entries
    // instead of stat-ing every file on every lookup.
    //
    // DROPPING THE CACHES IS ONLY HALF. It fixes the next LOAD; objects already standing in the
    // level own the geometry and MaterialData they were built with, so without the respawn below
    // the level disagrees with itself -- new spawns updated, placed copies stale -- which is worse
    // than not updating at all.
    void ApplyImportInvalidation(EditorContext& ctx, const std::string& importedName,
        const std::vector<std::string>& written)
    {
        assets::InvalidationSet rewritten;
        for (const std::string& file : written) { rewritten.Add(file); }
        const auto touched = [&rewritten](const std::wstring& path) { return rewritten.Contains(path); };

        // Geometry. MeshManager keys its cache on models/<name>.mesh.bin and has no per-path
        // evict; a full clear only costs re-reading whatever the level touches next, and it was
        // already the behaviour here. Symptom without it: re-baking a rock to metres still spawned
        // it at the original size.
        if (MeshManager* meshes = ctx.renderer.GetMeshManager()) { meshes->Clear(); }
        // ...and the buoyancy analysis of it, keyed on the same unchanged path.
        buoyancy::ForgetGeometry("");

        std::size_t droppedTextures = 0;
        std::size_t droppedDecodes = 0;
        if (rewritten.Empty())
        {
            // The import named no outputs (a finalize that wrote nothing we could name). Fall back
            // to the wholesale drop rather than silently invalidating nothing: flushing a weak
            // index costs the next load, being wrong costs a restart.
            Texture2D::ClearCache();
            texdecode::Clear();
        }
        else
        {
            droppedTextures = Texture2D::EvictIf(touched);
            droppedDecodes = texdecode::EvictIf(touched);
        }

        std::vector<std::string> staleMaterials;
        if (MaterialDataManager* materials = ctx.renderer.GetMaterialDataManager())
        {
            // Definitions the import rewrote: re-read the file, THEN drop what was built from the
            // old one. Order matters (register -> evict -> respawn) -- the same sequence
            // MaterialEditorPanel::Save follows, and for the same reason.
            for (const std::string& file : written)
            {
                if (!IsMaterialDefinition(file)) { continue; }
                materials->LoadPresetFromFile(vfs::Widen(file));
                const std::string name = std::filesystem::path(file).stem().string();
                materials->EvictCached(name);
                staleMaterials.push_back(name);
            }
            // And everything BUILT from a rewritten texture whose definition never changed -- the
            // common case for a texture-set re-import, where only the pixels moved.
            materials->EvictCachedForTextures(touched, &staleMaterials);
        }

        // One respawn for both reasons, so a grove of props pays a single park and caster refresh.
        //
        // The "gltf::<selector>@<ordinal>" keys in staleMaterials deliberately match nothing here:
        // a document names a glTF auto-material as "auto", not by selector. Those objects are
        // covered by the asset-prefix pass instead, because a glTF material's textures live under
        // models/<name>/ and that is the import that rewrote them.
        std::vector<EditorObjectId> targets;
        if (!importedName.empty())
        {
            targets = PlacedMeshesUnderAsset(ctx, "models/" + importedName);
        }
        for (const EditorObjectId id : PlacedMeshesUsingMaterials(ctx, staleMaterials))
        {
            const bool already = std::any_of(targets.begin(), targets.end(),
                [id](EditorObjectId t) { return t.value == id.value; });
            if (!already) { targets.push_back(id); }
        }
        const int respawned = RespawnPlacedMeshes(ctx, targets);

        const bool skyRebuilt = RefreshSkyboxIfRewritten(ctx, rewritten);

        LogImportInvalidation(
            "[reimport] invalidated: files=" + std::to_string(rewritten.Size()) +
            " tex2d=" + std::to_string(droppedTextures) +
            " decoded=" + std::to_string(droppedDecodes) +
            " materials=" + std::to_string(staleMaterials.size()) +
            " respawned=" + std::to_string(respawned) +
            " skybox=" + (skyRebuilt ? "rebuilt" : "unchanged"));
    }

    void DestroyLiveOcean(Renderer& renderer, Scene& scene)
    {
        renderer.WaitForPreviousFrame();
        scene.RemoveOceanObjects();
        Systems::DestroyOceanSimulation();
    }

    bool CreateLiveOcean(Renderer& renderer, Scene& scene, const std::string& presetPath, std::string& levelStatus)
    {
        const std::string normalizedPreset = NormalizeLevelPath(presetPath.empty() ? DefaultOceanPresetPath() : presetPath);

        renderer.WaitForPreviousFrame();
        scene.RemoveOceanObjects();
        Systems::DestroyOceanSimulation();

        OceanSimulation* ocean = Systems::CreateOceanSimulation(vfs::Widen(normalizedPreset));
        if (!ocean)
        {
            levelStatus = "Ocean create failed";
            return false;
        }

        auto renderable = std::make_unique<OceanRenderable>(&scene.CameraRef(), scene.FrameDataAddress(), ocean);
        UploadBatch uploads;
        if (!uploads.Begin(&renderer))
        {
            Systems::DestroyOceanSimulation();
            levelStatus = "Ocean upload batch failed";
            return false;
        }

        if (!scene.AddInitializedObject(renderer, uploads, std::move(renderable)))
        {
            Systems::DestroyOceanSimulation();
            levelStatus = "Ocean scene add failed";
            return false;
        }

        uploads.SubmitAndWait(&renderer);
        levelStatus = "Ocean: " + normalizedPreset;
        return true;
    }

    // Camera framing lives in editor/EditorFraming.h: the F key and the typed phrase
    // "show me the palms" must move the camera the same way, and two copies of "where is
    // this object and how big is it" would eventually disagree.
    bool FrameSelection(Renderer& renderer,
        Scene& scene,
        const EditorSceneDocument& document,
        const EditorSelection& selection)
    {
        return editorframing::FrameObjects(renderer, scene, document, selection);
    }

    bool FrameVisibleScene(Renderer& renderer, Scene& scene, const EditorSceneDocument& document)
    {
        return editorframing::FrameVisibleScene(renderer, scene, document);
    }

    // End -- BURY the selection. The measuring and the command building live in the action
    // registry ("bury"), because the natural-language command bar reaches the same action over
    // an arbitrary set of objects and two copies of a 200-line ray probe would drift apart.
    // This wrapper only supplies the selection and the selection-specific wording.
    std::string BurySelectionBelowSurface(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        float footingFraction)
    {
        if (actionCtx.editor.selection.Empty())
        {
            return "Select a mesh to bury";
        }

        nlohmann::json params;
        params["depthPercent"] = footingFraction * 100.0f;

        std::string status;
        RunEditorAction(actionCtx, commandStack, MakeActionIntent("bury", params),
            actionCtx.editor.selection.Ordered(), status);
        return status;
    }

    const EditorObject* FindEnvironmentObject(
        const EditorSceneDocument& document,
        EditorObjectId id)
    {
        for (const EditorObject& environment : document.Environment())
        {
            if (environment.id.value == id.value)
            {
                return &environment;
            }
        }
        return nullptr;
    }

    bool TryBuildClipboardObject(const EditorSceneDocument& document,
        EditorObjectId selection,
        nlohmann::json& outJson,
        std::string& outName,
        std::string& outStatus)
    {
        if (const EditorObject* object = document.Find(selection))
        {
            if (object->type == "ocean")
            {
                outStatus = "Ocean objects cannot be copied";
                return false;
            }
            outJson = EditorSceneDocument::ObjectToJson(*object);
            outName = object->name;
            return true;
        }

        if (const EditorObject* environment = FindEnvironmentObject(document, selection))
        {
            if (environment->type != "pointLight" && environment->type != "spotLight")
            {
                outStatus = environment->name.empty() ?
                    "Selected environment entity cannot be copied" :
                    environment->name + " cannot be copied";
                return false;
            }

            outJson = environment->properties;
            outJson["id"] = environment->id.value;
            outJson["name"] = environment->name;
            outJson["type"] = environment->type;
            outName = environment->name;
            return true;
        }

        outStatus = "Nothing selected to copy";
        return false;
    }

    bool CopySelectionToClipboard(const EditorSceneDocument& document,
        const EditorSelection& selection,
        std::string& editorClipboard,
        std::string& outStatus)
    {
        if (selection.Empty())
        {
            outStatus = "Nothing selected to copy";
            return false;
        }

        nlohmann::json objects = nlohmann::json::array();
        std::string copiedName;
        for (const EditorObjectId id : selection.Ordered())
        {
            nlohmann::json objectJson;
            std::string objectName;
            if (!TryBuildClipboardObject(document, id, objectJson, objectName, outStatus))
            {
                return false;
            }
            objects.push_back(std::move(objectJson));
            if (copiedName.empty())
            {
                copiedName = std::move(objectName);
            }
        }

        nlohmann::json clipboardJson;
        if (objects.size() == 1)
        {
            clipboardJson = std::move(objects[0]);
        }
        else
        {
            clipboardJson = {
                { "editorClipboard", "objectSelection" },
                { "version", 1 },
                { "objects", std::move(objects) }
            };
        }

        editorClipboard = clipboardJson.dump();
        ImGui::SetClipboardText(editorClipboard.c_str());
        outStatus = selection.Size() == 1 ?
            (copiedName.empty() ? "Copied object" : "Copied " + copiedName) :
            "Copied " + std::to_string(selection.Size()) + " objects";
        return true;
    }

    bool PasteObjectFromClipboard(EditorContext& ctx,
        EditorCommandStack& commandStack,
        std::string& editorClipboard,
        std::string& outStatus)
    {
        const char* osClipboard = ImGui::GetClipboardText();
        std::string clipboardText = osClipboard && osClipboard[0] != '\0' ?
            std::string(osClipboard) : editorClipboard;
        if (clipboardText.empty())
        {
            outStatus = "Nothing to paste";
            return false;
        }

        nlohmann::json clipboardJson =
            nlohmann::json::parse(clipboardText, nullptr, false);
        if (clipboardJson.is_discarded())
        {
            outStatus = "Paste failed: clipboard does not contain valid JSON";
            return false;
        }

        std::vector<nlohmann::json> objects;
        if (clipboardJson.is_object() &&
            jsonfield::Value(clipboardJson, "editorClipboard", std::string()) == "objectSelection" &&
            jsonfield::Value(clipboardJson, "version", 0) == 1)
        {
            const auto objectsIt = clipboardJson.find("objects");
            if (objectsIt == clipboardJson.end() || !objectsIt->is_array() || objectsIt->empty())
            {
                outStatus = "Paste failed: object selection is empty";
                return false;
            }
            for (const nlohmann::json& objectJson : *objectsIt)
            {
                objects.push_back(objectJson);
            }
        }
        else
        {
            objects.push_back(std::move(clipboardJson));
        }

        for (const nlohmann::json& objectJson : objects)
        {
            std::string reason;
            if (!PasteObjectCommand::Validate(objectJson, reason))
            {
                outStatus = "Paste failed: " + reason;
                return false;
            }
        }

        bool pasted = false;
        if (objects.size() == 1)
        {
            pasted = commandStack.Execute(ctx,
                std::make_unique<PasteObjectCommand>(objects.front()));
        }
        else
        {
            auto composite = std::make_unique<CompositeCommand>(
                "Paste " + std::to_string(objects.size()) + " Objects");
            for (std::size_t i = 0; i < objects.size(); ++i)
            {
                composite->Add(std::make_unique<PasteObjectCommand>(objects[i], i != 0));
            }
            pasted = commandStack.Execute(ctx, std::move(composite));
        }

        if (!pasted)
        {
            outStatus = "Paste failed: object could not be created";
            return false;
        }

        editorClipboard = std::move(clipboardText);
        outStatus = objects.size() == 1 ?
            "Pasted " + jsonfield::Value(objects.front(), "type", std::string("object")) :
            "Pasted " + std::to_string(objects.size()) + " objects";
        return true;
    }

    // The three bulk selection operations below are wrappers, not implementations. What
    // they do lives in the action registry, because the typed-phrase command bar reaches
    // the same actions over a set of objects that is not the selection -- and an action
    // that exists twice is an action whose two copies eventually disagree about which
    // objects it refuses to touch. The registry owns the rules; these own the wording for
    // the case where the object set came from the selection.

    bool DuplicateSelection(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        std::string& outStatus)
    {
        if (actionCtx.editor.selection.Empty())
        {
            outStatus = "Nothing selected to duplicate";
            return false;
        }
        return RunEditorAction(actionCtx, commandStack, MakeActionIntent("duplicate"),
            actionCtx.editor.selection.Ordered(), outStatus);
    }

    bool DeleteSelection(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        std::string& outStatus)
    {
        if (actionCtx.editor.selection.Empty())
        {
            outStatus = "Nothing selected to delete";
            return false;
        }
        return RunEditorAction(actionCtx, commandStack, MakeActionIntent("delete"),
            actionCtx.editor.selection.Ordered(), outStatus);
    }

    bool SetSelectionEnabled(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        bool enabled,
        std::string& outStatus)
    {
        if (actionCtx.editor.selection.Empty())
        {
            outStatus = "Nothing selected";
            return false;
        }
        nlohmann::json params;
        params["enabled"] = enabled;
        return RunEditorAction(actionCtx, commandStack, MakeActionIntent("setEnabled", params),
            actionCtx.editor.selection.Ordered(), outStatus);
    }
} // namespace editorcontroller

// R21.3: the helpers live in namespace editorcontroller (EditorControllerInternal.h), split by responsibility over
// EditorController*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace editorcontroller;

void EditorController::OnLevelChangeRequestCompleted(const LevelChangeRequest& request,
    bool loaded,
    Renderer& renderer,
    Scene& scene,
    LevelManager& levelManager)
{
    (void)renderer;
    (void)levelManager;

    if (pendingLevelAction_ == PendingLevelAction::None || !request.loadFromPath)
    {
        return;
    }

    const std::string requestPath = NormalizeLevelPath(request.sourcePath);
    if (requestPath != pendingLevelPath_)
    {
        return;
    }

    const PendingLevelAction completedAction = pendingLevelAction_;
    pendingLevelAction_ = PendingLevelAction::None;
    pendingLevelPath_.clear();

    // The model's grammar lists this level's assets literally, so a different level means
    // a different grammar. Rebuilt lazily on the next phrase, not here.
    commandBar_.OnLevelChanged();

    if (!loaded)
    {
        pendingNewLevelJson_ = nlohmann::json();
        switch (completedAction)
        {
        case PendingLevelAction::Save: levelStatus_ = "Save failed"; break;
        case PendingLevelAction::Reload: levelStatus_ = "Reload failed"; break;
        case PendingLevelAction::New: levelStatus_ = "New level failed"; break;
        default: levelStatus_ = "Open failed"; break;
        }
        return;
    }

    commandStack_.Clear();
    selection_.Clear();

    if (completedAction == PendingLevelAction::New)
    {
        ResetDocumentFromGeneratedLevel(document_, std::string(), pendingNewLevelJson_);
        pendingNewLevelJson_ = nlohmann::json();
        cameraBookmarkSlots_.fill(false);
        levelStatus_ = "New unsaved level";
        lastSavedCameraStateValid_ = false;
        return;
    }

    pendingNewLevelJson_ = nlohmann::json();

    const std::string levelPath = NormalizeLevelPath(document_.LevelPath());
    cameraBookmarkSlots_ = LoadCameraBookmarkSlots(levelPath);
    if (RememberRecentLevel(recentLevelPaths_, levelPath))
    {
        SaveEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
    }

    if (SaveLevelCameraState(levelPath, scene.CameraRef()))
    {
        const LevelCameraState cameraState = CaptureLevelCameraState(scene.CameraRef());
        lastSavedCameraLevelPath_ = levelPath;
        lastSavedCameraPosition_ = cameraState.position;
        lastSavedCameraYaw_ = cameraState.yaw;
        lastSavedCameraPitch_ = cameraState.pitch;
        lastSavedCameraStateValid_ = true;
        nextCameraStateSaveTimeSec_ = ImGui::GetTime() + 1.0;
    }

    switch (completedAction)
    {
    case PendingLevelAction::Save:
        levelStatus_ = "Saved " + levelPath;
        break;
    case PendingLevelAction::Reload:
        levelStatus_ = "Reloaded " + levelPath;
        break;
    default:
        levelStatus_ = "Opened " + levelPath;
        break;
    }
}

bool EditorController::FindPlayerStart(game::PlayerStart& out) const
{
    const EditorObject* object = editorplayerstart::Find(document_);
    if (!object) { return false; }
    editorplayerstart::FromObject(*object, out);
    return true;
}

void EditorController::FindGameData(game::LevelGameData& out) const
{
    // The level file's reader (PlayWorld::LevelObject), over the document: its id is the object's.
    for (const EditorObject& object : document_.Objects())
    {
        if (!object.enabled) { continue; }
        const game::ObjectPlace place{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale };
        game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, place, out);
    }
}

std::string EditorController::KeepSimulation(Renderer& renderer, Scene& scene, LevelManager& levelManager)
{
    EditorContext ctx{ renderer, scene, levelManager, document_, selection_ };
    const std::vector<EditorObjectId> only = selection_.Ordered();
    std::string status;
    auto keep = only.empty() ? nullptr : BuildKeepSimulationCommand(ctx, &only, status);
    // Nothing in the selection moved -- it is whatever was last touched, often the Player Start itself: then what is meant is everything that did.
    if (!keep) { keep = BuildKeepSimulationCommand(ctx, nullptr, status); }
    if (keep) { commandStack_.Execute(ctx, std::move(keep)); }
    return status;
}

void EditorController::UpdateThumbnailEnvironment(Scene& scene)
{
    const Skybox* skybox = scene.GetSkybox();
    std::string skyboxPath;
    std::uint64_t skyboxWriteTime = 0;
    if (skybox)
    {
        skyboxPath = std::filesystem::path(skybox->GetPath()).generic_string();
        if (const EditorAssetRecord* skyboxAsset = assetRegistry_.FindByPath(skyboxPath))
        {
            skyboxWriteTime = skyboxAsset->fileWriteTime;
        }
    }
    thumbnailCache_.SetEnvironment(
        skybox ? skybox->GetTex() : nullptr,
        skyboxPath,
        skyboxWriteTime,
        // Trim, not GetExposure(): the preview has no tonemapper. See Skybox.h.
        skybox ? skybox->GetIntensity() : 1.0f);
}

void EditorController::RefreshAssetErrors()
{
    const bool wasClean = assetErrors_.empty();
    assetErrors_.clear();
    // ONE cache for the whole pass: without it every object re-opens and re-parses the same
    // mesh.json and material .json files. Measured at 926 ms for a single pass over wind_test.
    SceneObjectFactory::MeshAssetScanCache scanCache;
    for (const EditorObject& obj : document_.Objects())
    {
        if (obj.type != "staticMesh" && obj.type != "transparentMesh") { continue; }
        std::vector<std::string> errs =
            SceneObjectFactory::MeshAssetErrors(EditorSceneDocument::ObjectToJson(obj), &scanCache);
        if (!errs.empty()) { assetErrors_.emplace(obj.id.value, std::move(errs)); }
    }
    // Pop the window open the moment a scan first surfaces problems (e.g. right after a level load).
    if (wasClean && !assetErrors_.empty()) { showLevelErrors_ = true; }
}

void EditorController::RefreshAssetErrorsIfStale()
{
    CPU_SCOPE(ProfilerScopes::kEditorAssetErrorsScan);

    const std::uint64_t v = document_.ContentVersion();
    const std::string& lvl = document_.LevelPath();
    const std::size_t n = document_.Objects().size();
    if (v == assetErrorsVersion_ && lvl == assetErrorsLevel_ && n == assetErrorsCount_) { return; }

    // DEBOUNCED, and that is the whole point. RefreshAssetErrors serialises EVERY mesh object to
    // JSON and then stats the filesystem for each of its assets — while `ContentVersion` bumps on
    // every inspector edit, i.e. once per frame for the whole time a slider is being dragged.
    // Measured on wind_test: 930 ms of a 946 ms frame. demo was tolerable only because it has far
    // fewer mesh objects, which is exactly the level-dependence that gave this away.
    //
    // Structural changes (a different level, objects added or removed) still scan immediately —
    // those are one-shot and the error list must be right at once. A value edit waits until the
    // user stops moving, because a scan mid-drag is thrown away by the next frame anyway.
    const bool structural = (lvl != assetErrorsLevel_) || (n != assetErrorsCount_);
    if (!structural)
    {
        constexpr double kQuietSeconds = 0.25;
        const double now = ImGui::GetTime();
        if (v != assetErrorsPendingVersion_)
        {
            assetErrorsPendingVersion_ = v;
            assetErrorsDueTimeSec_ = now + kQuietSeconds;
            return;
        }
        if (now < assetErrorsDueTimeSec_)
        {
            return;
        }
    }

    assetErrorsVersion_ = v; assetErrorsLevel_ = lvl; assetErrorsCount_ = n;
    assetErrorsPendingVersion_ = v;
    RefreshAssetErrors();
}

bool EditorController::RequestOpenLevelPath(LevelManager& levelManager,
    const std::string& path,
    bool preserveCameraTransform,
    bool bypassUnsavedChangesConfirmation)
{
    const std::string normalizedPath = NormalizeLevelPath(path);
    if (normalizedPath.empty())
    {
        return false;
    }
    if (!LevelFileExists(normalizedPath))
    {
        levelStatus_ = "Level file not found: " + normalizedPath;
        return false;
    }

    if (document_.IsDirty() && !bypassUnsavedChangesConfirmation)
    {
        confirmOpenLevelPath_ = normalizedPath;
        confirmOpenLevelPreserveCamera_ = preserveCameraTransform;
        confirmOpenLevelPopupRequested_ = true;
        levelStatus_ = "Confirm opening " + normalizedPath;
        open_ = true;
        return true;
    }

    LevelLoadOptions options;
    options.preserveCameraTransform = preserveCameraTransform;
    options.editorDocument = &document_;
    if (!preserveCameraTransform)
    {
        ApplyLevelCameraStateToLoadOptions(normalizedPath, options);
    }
    levelManager.RequestLevelPathChange(normalizedPath, options);
    pendingLevelAction_ = PendingLevelAction::Open;
    pendingLevelPath_ = normalizedPath;
    levelStatus_ = "Opening " + normalizedPath;
    return true;
}

void EditorController::ReleaseGpuResources(Renderer& renderer)
{
    thumbnailCache_.ReleaseAll(renderer);
    contentBrowser_.ReleaseGpuResources();
    viewportGizmo_.ReleaseGpuResources();
    meshEditor_.ReleaseGpuResources(renderer);
}

void EditorController::Draw(
    Renderer& renderer,
    Scene& scene,
    LevelManager& levelManager,
    bool logWindowOpen)
{
    CPU_SCOPE(ProfilerScopes::kEditorDraw);
    // R21.1: Draw is the list of its phases; what they share for the frame is the record (DrawFrame).
    DrawFrame f{ renderer, scene, levelManager, logWindowOpen };
    BindCameraState(f);

    // First-frame init, run even while the editor UI is closed: scan assets, load
    // the active level's object metadata, and restore the per-level camera from
    // editor_state.json. Doing this before the open_ check below means the camera
    // is restored at startup, not only after the editor is first opened with F2.
    // If there is no saved record, the camera keeps the loader's zero baseline.
    if (!firstOpenInitialized_)
    {
        InitFirstFrame(f);
    }

    selectionOutlineRadius_ = std::clamp(selectionOutlineRadius_, 1, 8);
    scene.SetEditorSelectionOutlineRadius(static_cast<std::uint32_t>(selectionOutlineRadius_));
    std::vector<Scene::SceneObjectId> selectedSceneObjects;
    if (open_)
    {
        selectedSceneObjects.reserve(selection_.Size());
        for (const EditorObjectId id : selection_.Ordered())
        {
            selectedSceneObjects.push_back(id.value);
        }
    }
    scene.SetSelectedEditorObjectIds(selectedSceneObjects);
    if (!open_)
    {
        // Claude Code's calls (MCP) are served with the editor CLOSED too. Closing the panels is how
        // the bare frame is looked at, and every call made then used to sit out its 60 s timeout
        // waiting for the editor to reopen -- four in a row on 2026-10-15 while the owner looked at a
        // dawn sky, the screenshots (served by the frame loop) the only thing still answering. Once
        // the editor has been open (its extensions are registered), the same document road serves
        // them; the panel callbacks a closed editor has not set answer with an error, not a crash.
        ServeMcpWhileClosed(f);
        return;
    }

    PollAssetRegistry();

    EditorContext ctx{ renderer, scene, levelManager, document_, selection_ };
    // "models/x/x.mesh.json#buoyancy" opens the asset with that section expanded (the Inspector's
    // "Edit pontoons" button, and --edit-mesh=...#buoyancy for a headless capture of it).
    ctx.openMeshEditor = [this](const std::string& meshPath)
    {
        const size_t anchor = meshPath.find('#');
        meshEditor_.Open(meshPath.substr(0, anchor));
        if (anchor != std::string::npos) { meshEditor_.ExpandSection(meshPath.substr(anchor + 1)); }
        showMeshEditor_ = true;
    };
    f.ctx = &ctx;
    ApplyBootRequests(f);
    ctx.openMaterialEditor = [this](const std::string& materialName, const std::string& materialPath)
    {
        materialEditor_.Open(materialName, materialPath);
        showMaterialEditor_ = true;
    };
    // What the action registry needs on top of the document: the asset registry (to
    // resolve an asset name) and the extension registry (to build one). Every road into
    // an action -- menu, hotkey, typed phrase -- passes the same one.
    const EditorActionContext actionCtx{ ctx, assetRegistry_, extensions_ };
    if (!extensionsRegistered_)
    {
        RegisterPanels();
    }
    f.actionCtx = &actionCtx;
    BindLevelFileOps(f);
    HandleHotkeys(f);

    // Main editor window: status, undo/redo, and per-window visibility toggles.
    // Closing it (its X) closes the whole editor interface.
    ImGui::SetNextWindowSize(ImVec2(360.0f, 180.0f), ImGuiCond_FirstUseEver);
    bool open = open_;
    const char* editorWindowTitle = document_.IsDirty() ?
        "Level Editor *###LevelEditor" :
        "Level Editor###LevelEditor";
    if (ImGui::Begin(editorWindowTitle, &open, ImGuiWindowFlags_MenuBar))
    {
        DrawMenuBar(f);
        DrawLevelStatus(f);
        DrawLevelFileDialog(f);
        DrawSelectionAndPlacement();
    }
    ImGui::End();
    open_ = open;

    // J: keep the missing-asset scan current (cheap file-exists checks, only re-run when the loaded
    // level or an edit changed the document) so the outliner group + errors window are fresh.
    RefreshAssetErrorsIfStale();

    ServeMcp(f);
    WarmModelAndRunScripts(f);
    DrawPanelsAndPopups(f);
    {
        CPU_SCOPE(ProfilerScopes::kEditorSyncSceneSelection);
        selectionOutlineRadius_ = std::clamp(selectionOutlineRadius_, 1, 8);
        scene.SetEditorSelectionOutlineRadius(static_cast<std::uint32_t>(selectionOutlineRadius_));
        selectedSceneObjects.clear();
        if (open_)
        {
            for (const EditorObjectId id : selection_.Ordered())
            {
                selectedSceneObjects.push_back(id.value);
            }
        }
        scene.SetSelectedEditorObjectIds(selectedSceneObjects);
    }
    SyncPanelState();
    f.saveCurrentLevelCameraState(false);
}

// R21.1: Draw's phase -- the per-level camera's save helpers, Draw's first two lambdas, into the record.
void EditorController::BindCameraState(DrawFrame& f)
{
    f.markCameraStateSaved = [this](const std::string& levelPath, const LevelCameraState& cameraState)
    {
        lastSavedCameraLevelPath_ = NormalizeLevelPath(levelPath);
        lastSavedCameraPosition_ = cameraState.position;
        lastSavedCameraYaw_ = cameraState.yaw;
        lastSavedCameraPitch_ = cameraState.pitch;
        lastSavedCameraStateValid_ = true;
        nextCameraStateSaveTimeSec_ = ImGui::GetTime() + 1.0;
    };
    f.saveCurrentLevelCameraState = [this, &scene = f.scene,
        &markCameraStateSaved = f.markCameraStateSaved](bool force) -> bool
    {
        const std::string levelPath = NormalizeLevelPath(document_.LevelPath());
        if (levelPath.empty())
        {
            return false;
        }

        const LevelCameraState cameraState = CaptureLevelCameraState(scene.CameraRef());
        const LevelCameraState lastSavedState{
            lastSavedCameraPosition_,
            lastSavedCameraYaw_,
            lastSavedCameraPitch_
        };
        const bool changed = !lastSavedCameraStateValid_ ||
            lastSavedCameraLevelPath_ != levelPath ||
            !CameraStateMatches(lastSavedState, cameraState);
        if (!force && (!changed || ImGui::GetTime() < nextCameraStateSaveTimeSec_))
        {
            return false;
        }

        if (!SaveLevelCameraState(levelPath, scene.CameraRef()))
        {
            return false;
        }

        markCameraStateSaved(levelPath, cameraState);
        return true;
    };
}

// R21.1: Draw's phase -- the first frame's init: assets, editor state, the level's document and camera.
void EditorController::InitFirstFrame(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    Renderer& renderer = f.renderer;
    Scene& scene = f.scene;
    LevelManager& levelManager = f.levelManager;
    const auto& markCameraStateSaved = f.markCameraStateSaved;
    // Runs inside FRAME 1, after InitScene, so it lands between the two boot dumps. It is a
    // recursive directory scan of the whole asset tree plus editor-state I/O, and under a Debug
    // STL that is not free -- it belongs on the boot timeline even though it is not "boot".
    BOOT_SCOPE("Editor first-frame init");
    {
        BOOT_SCOPE("AssetRegistry::Refresh");
        assetRegistry_.Refresh();
    }
    nextAssetRegistryPollTimeSec_ = ImGui::GetTime() + 2.0;
    LoadEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
    commandBar_.SetModelSettings(LoadIntentModelSettings());
    commandBar_.SetPhraseHistory(LoadCommandBarHistory());
    for (auto& [level, turns] : LoadCommandBarSessions())
    {
        commandBar_.SetSession(level, std::move(turns));
    }
    LoadEditorPanelState(showContentBrowser_, showOutliner_, showInspector_, showCommandHistory_,
        showCommandBar_, showModelChat_,
        contentBrowser_, outliner_, meshEditor_, viewportGizmo_);
    lastObservedPanelStateSnapshot_ = CapturePanelState();
    lastObservedPanelState_ = BuildPanelStateJson(showContentBrowser_, showOutliner_,
        showInspector_, showCommandHistory_, showCommandBar_, showModelChat_,
        contentBrowser_, outliner_,
        meshEditor_, viewportGizmo_);
    panelStateLoaded_ = true;
    const std::string activeLevelPath =
        NormalizeLevelPath(std::string(levelManager.GetActiveLevelSourcePath()));
    if (!activeLevelPath.empty() && document_.LoadFromLevelFile(activeLevelPath))
    {
        // App applies --cam-pos/--cam-rot after level loading. A saved editor pose must not
        // silently overwrite that explicit headless-test camera during the editor's first
        // initialization. Mark it as observed either way so the temporary CLI pose is not
        // autosaved back into editor_state.json.
        if (!Boot().frame.camOverride && RestoreLevelCameraState(renderer, scene, document_.LevelPath()))
        {
            markCameraStateSaved(document_.LevelPath(), CaptureLevelCameraState(scene.CameraRef()));
        }
        else if (Boot().frame.camOverride)
        {
            markCameraStateSaved(document_.LevelPath(), CaptureLevelCameraState(scene.CameraRef()));
        }
        cameraBookmarkSlots_ = LoadCameraBookmarkSlots(document_.LevelPath());
        levelStatus_ = "Loaded " + NormalizeLevelPath(document_.LevelPath());
    }
    else if (activeLevelPath.empty())
    {
        levelStatus_ = "Active level has no source path";
    }
    else
    {
        levelStatus_ = "Failed to load " + activeLevelPath;
    }
    firstOpenInitialized_ = true;
}

// R21.1: Draw's phase -- Claude Code's calls (MCP) with the editor closed, once its extensions are registered.
void EditorController::ServeMcpWhileClosed(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    Renderer& renderer = f.renderer;
    Scene& scene = f.scene;
    LevelManager& levelManager = f.levelManager;
    if (extensionsRegistered_)
    {
        EditorContext closedCtx{ renderer, scene, levelManager, document_, selection_ };
        const EditorActionContext closedActionCtx{ closedCtx, assetRegistry_, extensions_ };
        editormcp::SetImportHost(&mcpImportHost_);
        editormcp::SetDistHost(&mcpDistHost_);
        mcpLevelHost_.levelManager = &levelManager;
        editormcp::SetLevelHost(&mcpLevelHost_);
        editormcp::SetPlayHost(&mcpPlayHost_);
        editormcp::SetModelHost(&mcpModelHost_);
        editormcp::SetThumbnailHost(&mcpThumbnailHost_);
        mcpui::Install(); // R21.3: MCP's `ui` tool, ImGui's frames
        mcpImportHost_.Tick();
        mcpThumbnailHost_.Tick(renderer, scene);
        commandBar_.ServiceMcp(closedActionCtx, commandStack_);
    }
}

// R21.1: Draw's phase -- the asset registry rescanned when the files changed on disk (asked every 2 s).
void EditorController::PollAssetRegistry()
{
    const double now = ImGui::GetTime();
    if (now >= nextAssetRegistryPollTimeSec_)
    {
        CPU_SCOPE(ProfilerScopes::kEditorAssetRegistryPoll);
        nextAssetRegistryPollTimeSec_ = now + 2.0;
        if (assetRegistry_.HasChangedOnDisk())
        {
            assetRegistry_.Refresh();
            if (!selectedAsset_.key.empty() && !assetRegistry_.FindById(selectedAsset_))
            {
                selectedAsset_ = {};
            }
            contentBrowser_.NotifyAutoRefresh(now);
        }
    }
}

// R21.1: Draw's phase -- the switches that open a window once: --edit-mesh, --build-dist, --show-import, --inspect.
void EditorController::ApplyBootRequests(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    EditorContext& ctx = *f.ctx;
    // "--edit-mesh=<path>": once, on the first frame that has a context to open it with.
    if (!Boot().editor.editMesh.empty())
    {
        ctx.openMeshEditor(Boot().editor.editMesh);
        LOG_INFO(logging::LogCategory::Editor, "--edit-mesh: opened {}", Boot().editor.editMesh);
        Boot().editor.editMesh.clear();
    }
    // "--build-dist": once, the Build Distribution window open (a headless capture of it).
    if (Boot().dist.buildDist)
    {
        showBuildDistPanel_ = true;
        Boot().dist.buildDist = false;
        if (!Boot().dist.buildDistProfile.empty()) { buildDistPanel_.OpenOn(Boot().dist.buildDistProfile); }
        LOG_INFO(logging::LogCategory::Editor, "--build-dist: opened Build Distribution");
    }
    // "--show-import[=<name>]": once, the Import Assets window open with <name> selected.
    if (Boot().editor.showImport)
    {
        showImportPanel_ = true;
        if (Boot().editor.importItem.empty() || importPanel_.Reveal(Boot().editor.importItem))
        {
            LOG_INFO(logging::LogCategory::Editor, "--show-import: opened{}{}",
                Boot().editor.importItem.empty() ? "" : " on ", Boot().editor.importItem);
        }
        else
        {
            LOG_WARNING(logging::LogCategory::Editor, "--show-import: import_staging has no '{}'",
                Boot().editor.importItem);
        }
        Boot().editor.showImport = false;
    }
    // "--inspect=<type>[#<group>]": once the level's environment holds that type, select it and scroll the Inspector to
    // the group. Waits for the document (a few frames at boot); gives up with a warning after 600.
    if (!Boot().editor.inspect.empty())
    {
        static int waited = 0;
        const size_t anchor = Boot().editor.inspect.find('#');
        const std::string type = Boot().editor.inspect.substr(0, anchor);
        for (const EditorObject& env : document_.Environment())
        {
            if (env.type != type) { continue; }
            selection_.Replace(env.id);
            showInspector_ = true;
            if (anchor != std::string::npos) { inspector_.ScrollToGroup(Boot().editor.inspect.substr(anchor + 1)); }
            LOG_INFO(logging::LogCategory::Editor, "--inspect: selected '{}'{}{}", env.name,
                anchor != std::string::npos ? ", group " : "", anchor != std::string::npos ? Boot().editor.inspect.substr(anchor + 1) : "");
            Boot().editor.inspect.clear();
            break;
        }
        // Not an environment type: a level object of that name (the Inspector then scrolls to its end for any group).
        for (const EditorObject& obj : document_.Objects())
        {
            if (Boot().editor.inspect.empty()) { break; }
            if (obj.name != type) { continue; }
            selection_.Replace(obj.id);
            showInspector_ = true;
            if (anchor != std::string::npos) { inspector_.ScrollToGroup(Boot().editor.inspect.substr(anchor + 1)); }
            LOG_INFO(logging::LogCategory::Editor, "--inspect: selected object '{}'{}", obj.name,
                anchor != std::string::npos ? ", scrolled to the end" : "");
            Boot().editor.inspect.clear();
            break;
        }
        if (!Boot().editor.inspect.empty() && ++waited > 600)
        {
            LOG_WARNING(logging::LogCategory::Editor, "--inspect: the level has no environment object of type, nor an object named, '{}'", type);
            Boot().editor.inspect.clear();
        }
    }
}

// R21.1: Draw's phase -- the selection outline's width, the bury depth and the gizmo's mode buttons.
void EditorController::DrawSelectionAndPlacement()
{
    ImGui::Separator();
    ImGui::TextUnformatted("Selection");
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::SliderInt("Outline width", &selectionOutlineRadius_, 1, 8))
    {
        selectionOutlineRadius_ = std::clamp(selectionOutlineRadius_, 1, 8);
        SaveEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Placement");
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::SliderFloat("Bury depth (%)", &buryDepthPercent_, 0.05f, 25.0f, "%.2f",
            ImGuiSliderFlags_Logarithmic))
    {
        buryDepthPercent_ = std::clamp(buryDepthPercent_, 0.05f, 25.0f);
        SaveEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "How deep End buries the selection, as a percent of the object's own height --\n"
            "a fraction of the OBJECT so it means the same for a palm and for a pebble.\n"
            "It is the extra depth PAST contact: something left hovering still drops all the\n"
            "way down first. Raise it until the footing stops showing a gap on rough ground;\n"
            "much past a few percent and tall objects start visibly sinking.\n"
            "Logarithmic, because everything useful lives near the bottom of the range.");
    }

    ImGui::Separator();
    viewportGizmo_.DrawModeButtons(EditorHotkeys::HintText());
}

// R21.1: Draw's phase -- Claude Code's calls (MCP), every frame the editor is open.
void EditorController::ServeMcp(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    LevelManager& levelManager = f.levelManager;
    EditorContext& ctx = *f.ctx;
    const EditorActionContext& actionCtx = *f.actionCtx;
    // Claude Code's calls (MCP), every frame. Here rather than in the command bar's Draw so a
    // closed panel cannot leave a caller waiting out its timeout for a frame that never comes.
    editormcp::SetImportHost(&mcpImportHost_);
    editormcp::SetDistHost(&mcpDistHost_);
    mcpLevelHost_.levelManager = &levelManager;
    editormcp::SetLevelHost(&mcpLevelHost_);
    editormcp::SetPlayHost(&mcpPlayHost_);
    editormcp::SetModelHost(&mcpModelHost_);
    editormcp::SetThumbnailHost(&mcpThumbnailHost_);
    mcpui::Install(); // R21.3: MCP's `ui` tool, ImGui's frames
    mcpImportHost_.Tick();
    mcpThumbnailHost_.Tick(ctx.renderer, ctx.scene);
    commandBar_.ServiceMcp(actionCtx, commandStack_);
}

// R21.1: Draw's phase -- the model's warmup, then the harness's scripts and MCP's model phrase and Run.
void EditorController::WarmModelAndRunScripts(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    const EditorActionContext& actionCtx = *f.actionCtx;
    // Warm the model while the user is still looking at the level they just opened. The
    // first phrase of a session costs 53 s against 1.5 s for the next one, and almost all of
    // that is starting the server and prefilling a prompt that never changes -- both of
    // which can happen before anyone types anything. Retried each frame until it takes, and
    // a no-op when the model is not on disk.
    //
    // BEFORE the harness block, and that ordering is the whole point: llama-server answers
    // one request at a time, so a phrase submitted first does not race the warmup, it makes
    // the warmup wait -- which is how the first attempt at this measured SLOWER than no
    // warmup at all.
    if (!modelWarmed_ && ++modelWarmupFrames_ >= 30)
    {
        modelWarmed_ = commandBar_.Model().BeginWarmup(
            EditorIntentWorld{ document_, assetRegistry_ });
    }

    // "--intent=<phrase>", "--chat=", "--then=": the harness's steps (app/harness/IntentHarness, architecture plan R3.3f)
    // run here, where a command may run, and reach this editor through EditorScriptHost -- its model and its command box
    // over this frame's action context. The harness's state is its own, not the editor's.
    struct ScriptHost final : harness::EditorScriptHost
    {
        EditorController& editor;
        const EditorActionContext& actionCtx;
        ScriptHost(EditorController& e, const EditorActionContext& a) : editor(e), actionCtx(a) {}
        bool ModelWarmed() const override { return editor.modelWarmed_; }
        bool ModelBusy() const override
        {
            return editor.commandBar_.Model().Busy() || editor.commandBar_.Model().BusyInBackground();
        }
        void BeginIntent(const std::string& phrase) override
        {
            editor.commandBar_.BeginHeadless(actionCtx, phrase, editor.buryDepthPercent_);
        }
        bool PollIntent(bool run, std::string& verdict) override
        {
            return editor.commandBar_.PollHeadless(actionCtx, editor.commandStack_, run, verdict) !=
                CommandBarPanel::HeadlessState::Pending;
        }
        void ShowCommandBar() override { editor.showCommandBar_ = true; }
        void SubmitPhrase(const std::string& phrase) override
        {
            editor.commandBar_.SubmitPhrase(actionCtx, phrase, editor.buryDepthPercent_);
        }
        bool PreviewAwaitsRun() const override { return editor.commandBar_.PreviewAwaitsRun(); }
        void RunPendingPreview() override { editor.commandBar_.RunPendingPreview(actionCtx, editor.commandStack_); }
        std::string LevelPath() const override { return NormalizeLevelPath(editor.document_.LevelPath()); }
    } scriptHost(*this, actionCtx);
    harness::EditorIntentFrame(scriptHost);
    // R17.5: a script's phrase and Run (MCP model) take the box's own road here, as --chat's do -- the phrase once the
    // model is warm and idle (a phrase sent first would only make the warmup wait).
    if (!mcpModelHost_.pendingPhrase.empty() && modelWarmed_ && !scriptHost.ModelBusy())
    {
        LOG_INFO(logging::LogCategory::Editor, "MCP model: sent \"{}\"", mcpModelHost_.pendingPhrase);
        scriptHost.SubmitPhrase(std::exchange(mcpModelHost_.pendingPhrase, std::string()));
    }
    if (std::exchange(mcpModelHost_.pendingRun, false) && commandBar_.PreviewAwaitsRun())
    {
        LOG_INFO(logging::LogCategory::Editor, "MCP model: pressed Run");
        scriptHost.RunPendingPreview();
    }

    // The frame loop reads this to stop rendering flat out while the model works. Set every
    // frame rather than on transitions, so a request that ends in any of its several ways
    // cannot leave the editor throttled.
    g_modelBusy.store(commandBar_.Model().Busy(), std::memory_order_relaxed);
    g_modelBusyBackground.store(commandBar_.Model().BusyInBackground(),
        std::memory_order_relaxed);

    harness::EditorChatFrame(scriptHost);
}

// R21.1: Draw's phase -- the panels' layout and the command bar's settings, history, sessions saved when changed.
void EditorController::SyncPanelState()
{
    CPU_SCOPE(ProfilerScopes::kEditorPanelStateSync);
    PanelStateSnapshot panelStateSnapshot = CapturePanelState();
    if (!panelStateLoaded_ || !PanelStateMatches(panelStateSnapshot, lastObservedPanelStateSnapshot_))
    {
        CPU_SCOPE(ProfilerScopes::kEditorPanelStateBuildJson);
        lastObservedPanelState_ = BuildPanelStateJson(showContentBrowser_, showOutliner_,
            showInspector_, showCommandHistory_, showCommandBar_, showModelChat_,
        contentBrowser_, outliner_,
            meshEditor_, viewportGizmo_);
        lastObservedPanelStateSnapshot_ = std::move(panelStateSnapshot);
        panelStateLoaded_ = true;
        panelStateDirty_ = true;
        nextPanelStateSaveTimeSec_ = ImGui::GetTime() + 0.25;
    }
    // The command bar's phrase history, saved on the same beat as the panel layout and
    // only when it actually changed -- a phrase that took three attempts to word is
    // worth more than the session it was worded in.
    // The model's settings, which until now were loaded at boot and never written
    // back: SaveIntentModelSettings was dead code the whole time.
    if (commandBar_.TakeModelSettingsDirty())
    {
        SaveIntentModelSettings(commandBar_.ModelSettings());
    }
    if (commandBar_.TakeHistoryDirty())
    {
        SaveCommandBarHistory(commandBar_.PhraseHistory());
    }
    // And what the model remembers, for the ONE level whose memory changed.
    if (const std::string level = commandBar_.TakeDirtySessionLevel(); !level.empty())
    {
        SaveCommandBarSession(level, commandBar_.SessionFor(level));
    }
    if (panelStateDirty_ && (!open_ || ImGui::GetTime() >= nextPanelStateSaveTimeSec_))
    {
        CPU_SCOPE(ProfilerScopes::kEditorPanelStateSave);
        if (SaveEditorPanelState(lastObservedPanelState_))
        {
            panelStateDirty_ = false;
        }
        else
        {
            nextPanelStateSaveTimeSec_ = ImGui::GetTime() + 1.0;
        }
    }
}

// R24: the app's one way to make the editor (app/EditorPort.h); AppController held it by value before.
std::unique_ptr<EditorPort> MakeEditor()
{
    return std::make_unique<EditorController>();
}

#endif // WITH_EDITOR
