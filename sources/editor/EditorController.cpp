#include "editor/EditorController.h"
#include "core/threading/ThreadRole.h" // R16.10: a park instead of a GPU idle
#include "core/vfs/Vfs.h"

#include "core/diagnostics/BootProfile.h"
#include "core/logging/Log.h"
#include "app/scene/GtaoSettingsJson.h"
#include "app/scene/SkyAtmosphereSettingsJson.h"
#include "app/scene/VolumetricCloudSettingsJson.h"
#include "app/scene/TimeOfDaySettingsJson.h"
#include "core/JsonField.h" // R9.6: jsonfield::Value -- value()'s conversions, no throw outside the loader
#if WITH_EDITOR

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "rendering/view/Camera.h"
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
#include "editor/commands/CreateDocumentObjectCommand.h"
#include "editor/scene/EditorZone.h"
#include "editor/scene/EditorPlayerStart.h"
#include "editor/scene/EditorRaceTracks.h"
#include "app/game/RaceCourseJson.h"
#include "editor/commands/CreateEnvironmentCommand.h"
#include "editor/commands/CompositeCommand.h"
#include "editor/commands/DeleteObjectCommand.h"
#include "editor/commands/DuplicateObjectCommand.h"
#include "editor/commands/EditEnvironmentCommand.h"
#include "editor/commands/PasteObjectCommand.h"
#include "editor/commands/RenameObjectCommand.h"
#include "editor/commands/SetEnabledCommand.h"
#include "editor/commands/SetMaterialCommand.h"
#include "editor/commands/SetPhysicsCommand.h"
#include "editor/commands/SpawnMeshCommand.h"
#include "editor/commands/TransformObjectCommand.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/EditorIntentResolver.h"
#include "editor/intent/LlmIntentSource.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "editor/serialization/LevelDocumentSerializer.h"
#include "imgui.h"
#include "ocean/OceanRenderable.h"
#include "ocean/OceanRenderConfigJson.h"
#include "rendering/core/PhotographicSettingsJson.h"
#include "rendering/core/Renderer.h"
#include "rendering/core/UploadBatch.h"
#include "rendering/lighting/Skybox.h"
#include "ocean/OceanSimulation.h"
#include "app/Systems.h"
#include "app/harness/IntentHarness.h" // R3.3f: --intent / --chat / --then

namespace
{
    constexpr size_t kMaxRecentLevels = 8;
    constexpr const char* kEditorStatePath = "editor_state.json";
    // ITS OWN FOLDER, ONE FILE PER LEVEL. Not a section of `editor_state.json`: that file is
    // read at boot and rewritten WHOLE whenever anything in it changes -- the camera, a
    // panel, a phrase -- while what the model remembers changes on every phrase and runs to
    // tens of kilobytes per level. And not one big sessions file either: a sentence typed
    // about the atoll is no reason to rewrite what is remembered about every other level.
    constexpr const char* kCommandBarSessionsDir = "editor_sessions";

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

    struct FileDialogEntry
    {
        std::string name;
        bool directory = false;
    };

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

    std::string DefaultLevelsDirectory()
    {
        return "data/levels";
    }

    std::string DefaultOceanPresetPath()
    {
        return "data/ocean/default.json";
    }

    std::string NormalizeLevelPath(std::string path)
    {
        std::replace(path.begin(), path.end(), '\\', '/');
        return path;
    }

    std::string LevelPathString(const std::filesystem::path& path)
    {
        return NormalizeLevelPath(path.string());
    }

    nlohmann::json SpawnPositionJson(const Scene& scene)
    {
        const Math::float3& camPos = scene.CameraRef().GetPosition();
        const Math::float3& camDir = scene.CameraRef().GetDirection();
        return nlohmann::json::array({
            camPos.x + camDir.x * 5.0f,
            camPos.y + camDir.y * 5.0f,
            camPos.z + camDir.z * 5.0f });
    }

    // Where a new ZONE goes: the point the camera is looking at, on the ground. Not
    // SpawnPositionJson's five metres in front -- that is right for a mesh you are about to
    // nudge into place and useless for a region you are about to scatter inside, which
    // wants to land on the terrain under the view. The ground plane here is y = 0, which is
    // the waterline on the levels this is for; a zone is a footprint, and the gizmo moves
    // it in one drag if the guess is wrong.
    Math::float3 ZoneSpawnCentre(const Scene& scene)
    {
        const Math::float3& camPos = scene.CameraRef().GetPosition();
        const Math::float3& camDir = scene.CameraRef().GetDirection();
        constexpr float kFallbackDistance = 60.0f;
        if (camDir.y < -0.05f && camPos.y > 0.0f)
        {
            const float t = std::min(-camPos.y / camDir.y, 400.0f);
            return Math::float3(camPos.x + camDir.x * t, 0.0f, camPos.z + camDir.z * t);
        }
        return Math::float3(camPos.x + camDir.x * kFallbackDistance, 0.0f,
            camPos.z + camDir.z * kFallbackDistance);
    }

    nlohmann::json CameraDirectionJson(const Scene& scene)
    {
        const Math::float3& camDir = scene.CameraRef().GetDirection();
        return nlohmann::json::array({ camDir.x, camDir.y, camDir.z });
    }

    std::string PickDefaultMesh(const AssetRegistry& registry)
    {
        const EditorAssetRecord* first = nullptr;
        for (const EditorAssetRecord& rec : registry.Assets())
        {
            if (rec.id.type != EditorAssetType::Mesh)
            {
                continue;
            }
            if (rec.id.key == "models/box/box.mesh.json")
            {
                return rec.id.key;
            }
            if (!first)
            {
                first = &rec;
            }
        }
        return first ? first->id.key : std::string{};
    }

    std::string PickDefaultStaticMaterial(const AssetRegistry& registry)
    {
        const EditorAssetRecord* first = nullptr;
        for (const EditorAssetRecord& rec : registry.Assets())
        {
            if (rec.id.type != EditorAssetType::MaterialPreset)
            {
                continue;
            }
            if (rec.id.key == "damaged_plaster")
            {
                return rec.id.key;
            }
            if (!first)
            {
                first = &rec;
            }
        }
        return first ? first->id.key : std::string{};
    }

    std::string PickDefaultSkyboxTexture(const AssetRegistry& registry)
    {
        const EditorAssetRecord* preferredSkybox = nullptr;
        const EditorAssetRecord* firstCube = nullptr;
        for (const EditorAssetRecord& rec : registry.Assets())
        {
            if (rec.id.type != EditorAssetType::Texture)
            {
                continue;
            }
            const bool isCube = rec.texture.valid &&
                rec.texture.kind == EditorTextureKind::TextureCube;
            if (rec.id.key == "textures/skybox.dds")
            {
                if (isCube)
                {
                    return rec.id.key;
                }
                preferredSkybox = &rec;
            }
            if (!firstCube && isCube)
            {
                firstCube = &rec;
            }
        }
        if (firstCube)
        {
            return firstCube->id.key;
        }
        return preferredSkybox ? preferredSkybox->id.key : std::string("textures/skybox.dds");
    }

    bool HasEnvironmentObject(const EditorSceneDocument& document, const char* type)
    {
        for (const EditorObject& env : document.Environment())
        {
            if (env.type == type)
            {
                return true;
            }
        }
        return false;
    }

    nlohmann::json BuildStaticMeshObjectJson(const Scene& scene, const AssetRegistry& registry)
    {
        nlohmann::json o = nlohmann::json::object();
        o["name"] = "Static Mesh";
        o["type"] = "staticMesh";
        o["model"] = PickDefaultMesh(registry);
        o["position"] = SpawnPositionJson(scene);
        o["scale"] = nlohmann::json::array({ 1.0f, 1.0f, 1.0f });
        o["material"] = PickDefaultStaticMaterial(registry);
        o["shader"] = "shaders/gbuffer.hlsl";
        o["inputLayout"] = "PosNormTanUV";
        return o;
    }

    nlohmann::json BuildTransparentMeshObjectJson(const Scene& scene, const AssetRegistry& registry)
    {
        nlohmann::json o = nlohmann::json::object();
        o["name"] = "Transparent Mesh";
        o["type"] = "transparentMesh";
        o["model"] = PickDefaultMesh(registry);
        o["position"] = SpawnPositionJson(scene);
        o["scale"] = nlohmann::json::array({ 1.0f, 1.0f, 1.0f });
        o["tint"] = nlohmann::json::array({ 0.8f, 0.95f, 1.0f });
        o["absorption"] = nlohmann::json::array({ 0.15f, 0.06f, 0.02f });
        o["thickness"] = 0.15f;
        o["reflectionStrength"] = 0.35f;
        o["refractionDistortion"] = 0.03f;
        o["roughness"] = 0.04f;
        o["ior"] = 1.45f;
        return o;
    }

    nlohmann::json BuildParticleEmitterObjectJson(const Scene& scene)
    {
        // Inline default: a small buoyant additive puff (no texture -> procedural disc), so a
        // freshly created emitter is immediately visible for tuning. E4 supplies the fire/smoke/
        // sparks presets referenced via "preset" in level JSON.
        nlohmann::json o = nlohmann::json::object();
        o["name"] = "Particle Emitter";
        o["type"] = "particleEmitter";
        o["position"] = SpawnPositionJson(scene);
        o["maxParticles"] = 1024;
        o["spawnRate"] = 120.0f;
        o["lifetime"] = nlohmann::json::array({ 0.6f, 1.2f });
        o["speed"] = nlohmann::json::array({ 0.6f, 1.4f });
        o["gravity"] = -2.0f;
        o["coneAngleDeg"] = 25.0f;
        o["size"] = nlohmann::json::array({ 0.5f, 0.15f });
        o["additive"] = true;
        o["colorKeys"] = nlohmann::json::array({
            nlohmann::json::array({ 1.0f, 0.7f, 0.3f, 0.85f }),
            nlohmann::json::array({ 1.0f, 0.45f, 0.12f, 0.7f }),
            nlohmann::json::array({ 0.6f, 0.12f, 0.05f, 0.4f }),
            nlohmann::json::array({ 0.2f, 0.05f, 0.02f, 0.0f }),
        });
        return o;
    }

    EditorObject BuildPointLightObject(const Scene& scene)
    {
        EditorObject light;
        light.name = "Point Light";
        light.type = "pointLight";
        light.properties = {
            { "enabled", true },
            { "position", SpawnPositionJson(scene) },
            { "radius", 6.0f },
            { "color", nlohmann::json::array({ 1.0f, 0.92f, 0.78f }) },
            { "luminousFluxLm", 3000.0f }, // P16.5: a bright domestic fitting
            { "shadowsEnabled", false }
        };
        return light;
    }

    EditorObject BuildSpotLightObject(const Scene& scene)
    {
        EditorObject light;
        light.name = "Spot Light";
        light.type = "spotLight";
        light.properties = {
            { "enabled", true },
            { "position", SpawnPositionJson(scene) },
            { "direction", CameraDirectionJson(scene) },
            { "range", 14.0f },
            { "innerAngleDeg", 15.0f },
            { "outerAngleDeg", 28.0f },
            { "color", nlohmann::json::array({ 1.0f, 0.92f, 0.78f }) },
            { "luminousFluxLm", 12000.0f }, // P16.5: a small floodlight for a 14 m throw
            { "shadowNormalBias", 0.05f },
            { "shadowDepthBias", 0.0001f },
            { "shadowsEnabled", true }
        };
        return light;
    }

    // T3: the level's light is its Time of Day (the sun by day, the moon by night). A fresh one stands
    // at mid-afternoon, still; the sun section is what the old Directional Light was created with, at
    // the time of day's own outer-space illuminance (TimeOfDaySettingsJson::DefaultSun).
    nlohmann::json TimeOfDayDefaults()
    {
        return TimeOfDaySettingsJson::WithAllKeys({
            { "time", 15.0f },
            { "animate", false },
            { "sun", {
                { "enabled", true },
                { "color", nlohmann::json::array({ 1.0f, 0.9f, 0.85f }) },
                { "sunIlluminanceLux", 120000.0f },
                { "ambient", 0.05f } } },
        });
    }

    EditorObject BuildTimeOfDayObject()
    {
        EditorObject light;
        light.name = "Time of Day";
        light.type = "timeOfDay";
        light.properties = TimeOfDayDefaults();
        return light;
    }

    EditorObject BuildSkyboxObject(const AssetRegistry& registry)
    {
        EditorObject skybox;
        skybox.name = "Skybox";
        skybox.type = "skybox";
        skybox.properties = {
            { "texture", PickDefaultSkyboxTexture(registry) }
        };
        return skybox;
    }

    // The global wind entity. Defaults mirror vfx::WindState's authored fields (see ApplyWind in
    // EnvironmentRuntime for the exact keys it reads) with a gentle breeze rather than dead calm, so
    // creating it from the menu produces something visibly moving instead of a no-op entity. The
    // "gust" sub-object must be present or ApplyWind leaves the gust fields at their previous values.
    EditorObject BuildSkyAtmosphereObject()
    {
        EditorObject sky;
        sky.name = "Sky Atmosphere";
        sky.type = "skyAtmosphere";
        // The struct defaults, written out so the level states what it uses rather than inheriting
        // whatever the code default happens to be next year. SkyAtmosphereSettingsJson is the one
        // mapping; this is the same set it reads.
        sky.properties = SkyAtmosphereSettingsJson::ToJson(SkyAtmosphereSettings{});
        sky.properties["enabled"] = true;
        return sky;
    }

    // Plan part C: the clouds, the same shape as the atmosphere they need.
    EditorObject BuildVolumetricCloudObject()
    {
        EditorObject clouds;
        clouds.name = "Volumetric Cloud";
        clouds.type = "volumetricCloud";
        clouds.properties = VolumetricCloudSettingsJson::ToJson(VolumetricCloudSettings{});
        clouds.properties["enabled"] = true;
        return clouds;
    }

    EditorObject BuildWindObject()
    {
        EditorObject wind;
        wind.name = "Wind";
        wind.type = "wind";
        wind.properties = {
            { "directionDeg", 40.0f },
            { "strength", 0.5f },
            { "swayFrequency", 0.9f },
            { "foliageSwayMeters", 0.35f },
            { "gust", {
                { "amplitude", 0.5f },
                { "frequencyHz", 0.15f },
                { "seed", 3.0f }
            } }
        };
        return wind;
    }

    // P1: the photographic camera section. Seeded from the documented struct defaults, which means
    // adding it to a level is a no-op on the image until someone ticks Enabled.
    EditorObject BuildCameraExposureObject()
    {
        const render::CameraExposureSettings defaults{};
        EditorObject exposure;
        exposure.name = "Camera Exposure";
        exposure.type = "cameraExposure";
        exposure.properties = render::PhotographicSettingsJson::ToJson(defaults);
        return exposure;
    }

    // P3C: the display transform section (tone curve + colour grade).
    EditorObject BuildColorPipelineObject()
    {
        const render::ColorPipelineSettings defaults{};
        EditorObject color;
        color.name = "Color Pipeline";
        color.type = "colorPipeline";
        color.properties = render::PhotographicSettingsJson::ToJson(defaults);
        return color;
    }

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

    EditorObject BuildGtaoObject(const Scene& scene)
    {
        EditorObject gtao;
        gtao.name = "Ambient Occlusion (GTAO)";
        gtao.type = "gtao";
        gtao.properties = GtaoSettingsJson::ToJson(scene.GetGtao());
        return gtao;
    }

    // P7 has no BuildHeightFogObject on purpose: EditorSceneDocument materialises the "heightFog"
    // entity with addSingletonAlways, so every level already carries one and an "Add" menu item for
    // it could only ever render disabled.

    EditorObject BuildFreeCameraStartObject(const Scene& scene)
    {
        const Camera& camera = scene.CameraRef();

        EditorObject object;
        object.name = "FreeCameraStart";
        object.type = "freeCameraStart";
        object.enabled = true;
        object.transform.position = camera.GetPosition();
        object.transform.rotationDeg = Math::float3(
            camera.GetPitch() * Math::RAD2DEG,
            camera.GetYaw() * Math::RAD2DEG,
            0.0f);
        object.transform.scale = Math::float3(1.0f, 1.0f, 1.0f);
        object.properties = nlohmann::json::object();
        return object;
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

    bool TryReadFloat(const nlohmann::json& value, float& out)
    {
        if (!value.is_number())
        {
            return false;
        }

        const float parsed = value.get<float>();
        if (!std::isfinite(parsed))
        {
            return false;
        }

        out = parsed;
        return true;
    }

    bool TryReadFloat3(const nlohmann::json& value, Math::float3& out)
    {
        if (!value.is_array() || value.size() < 3)
        {
            return false;
        }

        Math::float3 parsed;
        if (!TryReadFloat(value[0], parsed.x) ||
            !TryReadFloat(value[1], parsed.y) ||
            !TryReadFloat(value[2], parsed.z))
        {
            return false;
        }

        out = parsed;
        return true;
    }

    bool IsFinite(const Math::float3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    bool IsReasonableCameraPose(const CameraPose& cameraState)
    {
        constexpr float kMaxCameraDistance = 1000000.0f;
        constexpr float kMaxStoredYawPitch = Math::TWO_PI * 1024.0f;
        return IsFinite(cameraState.position) &&
            std::fabs(cameraState.position.x) <= kMaxCameraDistance &&
            std::fabs(cameraState.position.y) <= kMaxCameraDistance &&
            std::fabs(cameraState.position.z) <= kMaxCameraDistance &&
            std::fabs(cameraState.yaw) <= kMaxStoredYawPitch &&
            std::fabs(cameraState.pitch) <= kMaxStoredYawPitch &&
            std::fabs(cameraState.roll) <= kMaxStoredYawPitch;
    }

    LevelCameraState CaptureLevelCameraState(const Camera& camera)
    {
        LevelCameraState state;
        state.position = camera.GetPosition();
        state.yaw = camera.GetYaw();
        state.pitch = camera.GetPitch();
        state.roll = camera.GetRoll();
        return state;
    }

    bool CameraStateMatches(const LevelCameraState& lhs, const LevelCameraState& rhs)
    {
        constexpr float kEpsilon = 0.0001f;
        return std::fabs(lhs.position.x - rhs.position.x) <= kEpsilon &&
            std::fabs(lhs.position.y - rhs.position.y) <= kEpsilon &&
            std::fabs(lhs.position.z - rhs.position.z) <= kEpsilon &&
            std::fabs(lhs.yaw - rhs.yaw) <= kEpsilon &&
            std::fabs(lhs.pitch - rhs.pitch) <= kEpsilon &&
            std::fabs(lhs.roll - rhs.roll) <= kEpsilon;
    }

    nlohmann::json CameraPoseToJson(const CameraPose& cameraState)
    {
        return {
            { "position", nlohmann::json::array({
                cameraState.position.x,
                cameraState.position.y,
                cameraState.position.z }) },
            { "orientation", {
                { "yawRad", cameraState.yaw },
                { "pitchRad", cameraState.pitch },
                { "rollRad", cameraState.roll }
            } }
        };
    }

    bool TryReadCameraPose(const nlohmann::json& stateJson, CameraPose& out)
    {
        if (!stateJson.is_object())
        {
            return false;
        }

        CameraPose parsed;
        const auto positionIt = stateJson.find("position");
        if (positionIt == stateJson.end() || !TryReadFloat3(*positionIt, parsed.position))
        {
            return false;
        }

        const auto orientationIt = stateJson.find("orientation");
        if (orientationIt == stateJson.end() || !orientationIt->is_object())
        {
            return false;
        }

        const auto yawIt = orientationIt->find("yawRad");
        const auto pitchIt = orientationIt->find("pitchRad");
        if (yawIt == orientationIt->end() ||
            pitchIt == orientationIt->end() ||
            !TryReadFloat(*yawIt, parsed.yaw) ||
            !TryReadFloat(*pitchIt, parsed.pitch))
        {
            return false;
        }
        // Roll is OPTIONAL: state files written before the camera could bank have no rollRad, and
        // rejecting them would silently discard everyone's saved camera positions and bookmarks.
        const auto rollIt = orientationIt->find("rollRad");
        if (rollIt != orientationIt->end() && !TryReadFloat(*rollIt, parsed.roll))
        {
            return false;
        }
        if (!IsReasonableCameraPose(parsed))
        {
            return false;
        }

        out = parsed;
        return true;
    }

    nlohmann::json LevelCameraStateToJson(const std::string& levelPath, const LevelCameraState& cameraState)
    {
        nlohmann::json stateJson = CameraPoseToJson(cameraState);
        stateJson["level"] = levelPath;

        nlohmann::json bookmarks = nlohmann::json::object();
        for (std::size_t index = 0; index < cameraState.bookmarks.size(); ++index)
        {
            const CameraBookmark& bookmark = cameraState.bookmarks[index];
            if (bookmark.stored)
            {
                bookmarks[std::to_string(index + 1)] = CameraPoseToJson(bookmark.pose);
            }
        }
        if (!bookmarks.empty())
        {
            stateJson["bookmarks"] = std::move(bookmarks);
        }
        return stateJson;
    }

    bool TryReadLevelCameraState(const nlohmann::json& stateJson, LevelCameraState& out)
    {
        if (!stateJson.is_object())
        {
            return false;
        }

        LevelCameraState parsed;
        CameraPose primaryPose;
        if (!TryReadCameraPose(stateJson, primaryPose))
        {
            return false;
        }
        parsed.position = primaryPose.position;
        parsed.yaw = primaryPose.yaw;
        parsed.pitch = primaryPose.pitch;

        const auto bookmarksIt = stateJson.find("bookmarks");
        if (bookmarksIt != stateJson.end() && bookmarksIt->is_object())
        {
            for (std::size_t index = 0; index < parsed.bookmarks.size(); ++index)
            {
                const auto bookmarkIt = bookmarksIt->find(std::to_string(index + 1));
                CameraPose bookmarkPose;
                if (bookmarkIt != bookmarksIt->end() &&
                    TryReadCameraPose(*bookmarkIt, bookmarkPose))
                {
                    parsed.bookmarks[index].stored = true;
                    parsed.bookmarks[index].pose = bookmarkPose;
                }
            }
        }

        out = parsed;
        return true;
    }

    template <size_t N>
    void SetTextBuffer(char (&buffer)[N], const std::string& text)
    {
        const std::string normalized = NormalizeLevelPath(text);
        std::snprintf(buffer, N, "%s", normalized.c_str());
    }

    template <size_t N>
    void NormalizeTextBuffer(char (&buffer)[N])
    {
        SetTextBuffer(buffer, buffer);
    }

    std::string LowerCopy(std::string text)
    {
        for (char& ch : text)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return text;
    }

    bool HasJsonExtension(const std::filesystem::path& path)
    {
        return LowerCopy(path.extension().string()) == ".json";
    }

    std::filesystem::path BuildDialogPath(const char* directoryText, const char* fileNameText)
    {
        std::filesystem::path filePath(fileNameText ? fileNameText : "");
        if (filePath.is_absolute())
        {
            return filePath.lexically_normal();
        }
        return (std::filesystem::path(directoryText ? directoryText : "") / filePath).lexically_normal();
    }

    std::filesystem::path EnsureJsonExtension(std::filesystem::path path)
    {
        if (!path.has_extension())
        {
            path += ".json";
        }
        return path;
    }

    std::vector<FileDialogEntry> ReadLevelDirectory(const std::string& directory, std::string& status)
    {
        std::vector<FileDialogEntry> entries;
        status.clear();

        std::error_code ec;
        std::filesystem::directory_iterator it(directory, ec);
        if (ec)
        {
            status = "Cannot read directory";
            return entries;
        }

        const std::filesystem::directory_iterator end;
        while (it != end)
        {
            const std::filesystem::directory_entry& entry = *it;
            std::error_code entryEc;
            const bool isDirectory = entry.is_directory(entryEc);
            const bool isRegularFile = entry.is_regular_file(entryEc);

            if (!entryEc && (isDirectory || (isRegularFile && HasJsonExtension(entry.path()))))
            {
                entries.push_back(FileDialogEntry{ LevelPathString(entry.path().filename()), isDirectory });
            }

            it.increment(ec);
            if (ec)
            {
                status = "Cannot read all directory entries";
                break;
            }
        }

        std::sort(entries.begin(), entries.end(), [](const FileDialogEntry& a, const FileDialogEntry& b)
        {
            if (a.directory != b.directory)
            {
                return a.directory && !b.directory;
            }
            return LowerCopy(a.name) < LowerCopy(b.name);
        });
        return entries;
    }

    void StartLevelFileDialog(bool saveAs,
        const std::string& currentPath,
        char (&directoryBuffer)[1024],
        char (&fileNameBuffer)[260],
        std::string& status)
    {
        const std::filesystem::path current(currentPath);
        std::filesystem::path directory = current.parent_path();
        if (directory.empty())
        {
            directory = DefaultLevelsDirectory();
        }

        std::string fileName;
        if (saveAs)
        {
            fileName = current.filename().empty() ? "untitled.json" : LevelPathString(current.filename());
        }

        SetTextBuffer(directoryBuffer, LevelPathString(directory));
        SetTextBuffer(fileNameBuffer, fileName);
        status.clear();
    }

    nlohmann::json BuildNewLevelJson()
    {
        nlohmann::json root = nlohmann::json::object();
        root["camera"] = {
            { "hfovDeg", 90.0f },
            { "zNear", 0.01f },
            { "zFar", 10000.0f }
        };
        // P16.6: a sky WITH F7 derivatives, and its lighting authored in lux. `skybox.dds` has no
        // derivatives and no source HDRI left, so it can never be measured -- a new level pointed at
        // it would light through the flat fallback and render a black background the moment the
        // exposure went physical. "Works out of the box" has to mean this file.
        root["skybox"] = {
            { "texture", "textures/citrus_orchard_puresky_4k/citrus_orchard_puresky_4k.dds" },
            { "illuminanceLux", 12000.0f } // clear-sky diffuse horizontal
        };
        // P16.2: a new level meters its own frame. It HAS to -- the sun below is authored at a
        // physical 100,000 lx, and with the camera off the exposure multiplier is exactly 1.0, so
        // the first thing anyone would see is a white screen. Physical light units presuppose a
        // metering camera; that is not a quirk here, it is why Unreal and Godot both ship one on.
        // An EXISTING level without this section still gets `enabled = false` from the struct
        // defaults, so nothing that already exists changes.
        // P16.6: a FIXED sunny-16 camera. Auto exposure is deliberately off -- with the lights in
        // real lux there is nothing to adapt to, and the whole point is that the defaults expose an
        // outdoor scene correctly with nobody typing a number.
        // R9.5: written in today's format, under "postProcess" (it was a top-level section the document folded).
        root["postProcess"]["cameraExposure"] = {
            { "enabled", true },
            { "autoExposure", false },
            { "apertureFStop", 16.0f },
            { "shutterSpeedSec", 1.0f / 125.0f },
            { "isoSensitivity", 100.0f },
            { "compensationEv", -0.15f }, // pairs with the default Filmic curve; see P3
            { "manualCompensationEv", 0.0f } // P16.13: manual trims from the EV the author solved
        };
        root["timeOfDay"] = TimeOfDayDefaults(); // T3, see BuildTimeOfDayObject
        root["spotLights"] = nlohmann::json::array();
        root["pointLights"] = nlohmann::json::array();
        root["objects"] = nlohmann::json::array({
            {
                { "name", "Floor" },
                { "type", "staticMesh" },
                { "mesh", "models/box/box.mesh.json" },
                { "material", "sandstone_cracks" },
                { "shader", "shaders/gbuffer.hlsl" },
                { "inputLayout", "PosNormTanUV" },
                { "texOffsScale", nlohmann::json::array({ 0.0f, 0.0f, 20.0f, 20.0f }) },
                { "position", nlohmann::json::array({ 0.0f, -0.1f, 0.0f }) },
                { "scale", nlohmann::json::array({ 40.0f, 0.1f, 40.0f }) },
                { "renderLayer", "Terrain" }
            }
        });
        return root;
    }

    void ResetDocumentFromGeneratedLevel(EditorSceneDocument& document,
        const std::string& path,
        const nlohmann::json& root)
    {
        document.ResetFromLevelJson(path, root);

        const auto objectsIt = root.find("objects");
        if (objectsIt == root.end() || !objectsIt->is_array())
        {
            return;
        }

        for (const nlohmann::json& objectJson : *objectsIt)
        {
            if (!objectJson.is_object())
            {
                continue;
            }

            const EditorObjectId objectId = document.ReadOrAllocateObjectId(objectJson);
            document.AddObjectFromJson(objectId, objectJson);
        }

        document.SetDirty(false);
    }

    std::string NewLevelScratchPath()
    {
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
        if (ec || dir.empty())
        {
            dir = "data/levels";
        }

        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        return LevelPathString(dir / ("test_cube_new_level_" + std::to_string(ticks) + ".json"));
    }

    nlohmann::json LoadEditorStateJson()
    {
        std::ifstream file(kEditorStatePath, std::ios::binary);
        if (!file)
        {
            return nlohmann::json::object();
        }

        nlohmann::json root = nlohmann::json::parse(file, nullptr, false, /*ignore_comments=*/true);
        if (!root.is_object())
        {
            return nlohmann::json::object();
        }
        return root;
    }

    bool SaveEditorStateJson(const nlohmann::json& root)
    {
        std::ofstream file(kEditorStatePath, std::ios::binary);
        if (!file)
        {
            return false;
        }
        file << root.dump(2) << '\n';
        return file.good();
    }

    constexpr size_t kMaxPersistedContentItems = 512;
    constexpr size_t kMaxPersistedCollections = 128;

    nlohmann::json AssetIdToJson(const EditorAssetId& id)
    {
        return nlohmann::json{
            { "type", static_cast<int>(id.type) },
            { "key", id.key }
        };
    }

    bool TryReadAssetId(const nlohmann::json& value, EditorAssetId& out)
    {
        if (!value.is_object())
        {
            return false;
        }

        const auto typeIt = value.find("type");
        const auto keyIt = value.find("key");
        if (typeIt == value.end() || keyIt == value.end() ||
            !typeIt->is_number_integer() || !keyIt->is_string())
        {
            return false;
        }

        const std::int64_t typeValue = typeIt->get<std::int64_t>();
        if (typeValue < static_cast<int>(EditorAssetType::Mesh) ||
            typeValue > static_cast<int>(EditorAssetType::Shader) ||
            keyIt->get_ref<const std::string&>().empty())
        {
            return false;
        }

        out.type = static_cast<EditorAssetType>(typeValue);
        out.key = keyIt->get<std::string>();
        return true;
    }

    bool SameAssetId(const EditorAssetId& a, const EditorAssetId& b)
    {
        return a.type == b.type && a.key == b.key;
    }

    bool ContainsAssetId(const std::vector<EditorAssetId>& ids, const EditorAssetId& id)
    {
        return std::any_of(ids.begin(), ids.end(),
            [&id](const EditorAssetId& candidate)
            {
                return SameAssetId(candidate, id);
            });
    }

    bool TryReadAssetIds(const nlohmann::json& value, std::vector<EditorAssetId>& out)
    {
        if (!value.is_array())
        {
            return false;
        }

        std::vector<EditorAssetId> ids;
        for (const nlohmann::json& item : value)
        {
            if (ids.size() >= kMaxPersistedContentItems)
            {
                break;
            }

            EditorAssetId id;
            if (TryReadAssetId(item, id) && !ContainsAssetId(ids, id))
            {
                ids.push_back(std::move(id));
            }
        }

        out = std::move(ids);
        return true;
    }

    bool TryReadFolderPaths(const nlohmann::json& value, std::vector<std::string>& out)
    {
        if (!value.is_array())
        {
            return false;
        }

        std::vector<std::string> folders;
        for (const nlohmann::json& item : value)
        {
            if (folders.size() >= kMaxPersistedContentItems)
            {
                break;
            }
            if (!item.is_string())
            {
                continue;
            }

            const std::string& folder = item.get_ref<const std::string&>();
            if (!folder.empty() &&
                std::find(folders.begin(), folders.end(), folder) == folders.end())
            {
                folders.push_back(folder);
            }
        }

        out = std::move(folders);
        return true;
    }

    nlohmann::json ContentBrowserStateToJson(const ContentBrowserPanel::PersistentState& state)
    {
        nlohmann::json typeFilters = nlohmann::json::array();
        for (bool enabled : state.activeTypeFilters)
        {
            typeFilters.push_back(enabled);
        }

        nlohmann::json favoriteAssets = nlohmann::json::array();
        for (const EditorAssetId& id : state.favoriteAssets)
        {
            favoriteAssets.push_back(AssetIdToJson(id));
        }

        nlohmann::json collections = nlohmann::json::array();
        for (const ContentBrowserCollection& collection : state.collections)
        {
            nlohmann::json collectionAssets = nlohmann::json::array();
            for (const EditorAssetId& id : collection.assets)
            {
                collectionAssets.push_back(AssetIdToJson(id));
            }
            collections.push_back({
                { "name", collection.name },
                { "assets", std::move(collectionAssets) },
                { "folders", collection.folders }
            });
        }

        return nlohmann::json{
            { "typeFilters", std::move(typeFilters) },
            { "selectedFolder", state.selectedFolder },
            { "includeSubfolders", state.includeSubfolders },
            { "viewMode", state.viewMode == ContentBrowserPanel::ViewMode::Tiles ? "tiles" : "list" },
            { "sourcesWidth", state.sourcesWidth },
            { "favorites", {
                { "assets", std::move(favoriteAssets) },
                { "folders", state.favoriteFolders }
            } },
            { "collections", std::move(collections) }
        };
    }

    void ReadBoolMember(const nlohmann::json& object, const char* key, bool& out)
    {
        const auto it = object.find(key);
        if (it != object.end() && it->is_boolean())
        {
            out = it->get<bool>();
        }
    }

    void ReadFloatMember(const nlohmann::json& object,
        const char* key,
        float minValue,
        float maxValue,
        float& out)
    {
        const auto it = object.find(key);
        if (it == object.end() || !it->is_number())
        {
            return;
        }

        const double value = it->get<double>();
        if (std::isfinite(value))
        {
            out = std::clamp(static_cast<float>(value), minValue, maxValue);
        }
    }

    void LoadContentBrowserState(const nlohmann::json& value, ContentBrowserPanel& panel)
    {
        if (!value.is_object())
        {
            return;
        }

        ContentBrowserPanel::PersistentState state = panel.GetPersistentState();
        const auto typeFiltersIt = value.find("typeFilters");
        if (typeFiltersIt != value.end() && typeFiltersIt->is_array() &&
            typeFiltersIt->size() == state.activeTypeFilters.size())
        {
            std::array<bool, 5> typeFilters{};
            bool valid = true;
            for (size_t i = 0; i < typeFilters.size(); ++i)
            {
                const nlohmann::json& item = (*typeFiltersIt)[i];
                if (!item.is_boolean())
                {
                    valid = false;
                    break;
                }
                typeFilters[i] = item.get<bool>();
            }
            if (valid)
            {
                state.activeTypeFilters = typeFilters;
            }
        }

        const auto folderIt = value.find("selectedFolder");
        if (folderIt != value.end() && folderIt->is_string() &&
            !folderIt->get_ref<const std::string&>().empty())
        {
            state.selectedFolder = folderIt->get<std::string>();
        }
        ReadBoolMember(value, "includeSubfolders", state.includeSubfolders);

        const auto viewModeIt = value.find("viewMode");
        if (viewModeIt != value.end() && viewModeIt->is_string())
        {
            const std::string& viewMode = viewModeIt->get_ref<const std::string&>();
            if (viewMode == "tiles")
            {
                state.viewMode = ContentBrowserPanel::ViewMode::Tiles;
            }
            else if (viewMode == "list")
            {
                state.viewMode = ContentBrowserPanel::ViewMode::List;
            }
        }

        const auto sourcesWidthIt = value.find("sourcesWidth");
        if (sourcesWidthIt != value.end() && sourcesWidthIt->is_number())
        {
            const double width = sourcesWidthIt->get<double>();
            if (std::isfinite(width) && width >= 160.0 && width <= 4096.0)
            {
                state.sourcesWidth = static_cast<float>(width);
            }
        }

        const auto favoritesIt = value.find("favorites");
        if (favoritesIt != value.end() && favoritesIt->is_object())
        {
            const auto assetsIt = favoritesIt->find("assets");
            if (assetsIt != favoritesIt->end())
            {
                TryReadAssetIds(*assetsIt, state.favoriteAssets);
            }
            const auto foldersIt = favoritesIt->find("folders");
            if (foldersIt != favoritesIt->end())
            {
                TryReadFolderPaths(*foldersIt, state.favoriteFolders);
            }
        }

        const auto collectionsIt = value.find("collections");
        if (collectionsIt != value.end() && collectionsIt->is_array())
        {
            std::vector<ContentBrowserCollection> collections;
            for (const nlohmann::json& item : *collectionsIt)
            {
                if (collections.size() >= kMaxPersistedCollections || !item.is_object())
                {
                    break;
                }

                const auto nameIt = item.find("name");
                if (nameIt == item.end() || !nameIt->is_string() ||
                    nameIt->get_ref<const std::string&>().empty())
                {
                    continue;
                }

                ContentBrowserCollection collection;
                collection.name = nameIt->get<std::string>();
                const auto assetsIt = item.find("assets");
                if (assetsIt != item.end())
                {
                    TryReadAssetIds(*assetsIt, collection.assets);
                }
                const auto foldersIt = item.find("folders");
                if (foldersIt != item.end())
                {
                    TryReadFolderPaths(*foldersIt, collection.folders);
                }
                collections.push_back(std::move(collection));
            }
            state.collections = std::move(collections);
        }

        panel.SetPersistentState(state);
    }

    nlohmann::json OutlinerStateToJson(const SceneOutlinerPanel::PersistentState& state)
    {
        return nlohmann::json{
            { "meshesExpanded", state.meshesGroupOpen },
            { "lightsExpanded", state.lightsGroupOpen },
            { "camerasExpanded", state.camerasGroupOpen },
            { "environmentExpanded", state.environmentGroupOpen },
            { "postProcessExpanded", state.postProcessGroupOpen },
            { "otherExpanded", state.otherGroupOpen },
            { "trackSelection", state.trackSelection }
        };
    }

    void LoadOutlinerState(const nlohmann::json& value, SceneOutlinerPanel& panel)
    {
        if (!value.is_object())
        {
            return;
        }

        SceneOutlinerPanel::PersistentState state = panel.GetPersistentState();
        ReadBoolMember(value, "meshesExpanded", state.meshesGroupOpen);
        ReadBoolMember(value, "lightsExpanded", state.lightsGroupOpen);
        ReadBoolMember(value, "camerasExpanded", state.camerasGroupOpen);
        ReadBoolMember(value, "environmentExpanded", state.environmentGroupOpen);
        ReadBoolMember(value, "postProcessExpanded", state.postProcessGroupOpen);
        ReadBoolMember(value, "otherExpanded", state.otherGroupOpen);
        ReadBoolMember(value, "trackSelection", state.trackSelection);
        panel.SetPersistentState(state);
    }

    nlohmann::json ViewportGizmoStateToJson(const ViewportGizmo::PersistentState& state)
    {
        return nlohmann::json{
            { "snapEnabled", state.snapEnabled },
            { "translationIncrement", state.translationIncrement },
            { "rotationIncrement", state.rotationIncrement },
            { "scaleIncrement", state.scaleIncrement },
            { "transformSpace", state.transformSpace == ViewportGizmo::TransformSpace::Local ?
                "local" : "world" }
        };
    }

    void LoadViewportGizmoState(const nlohmann::json& value, ViewportGizmo& viewportGizmo)
    {
        if (!value.is_object())
        {
            return;
        }

        ViewportGizmo::PersistentState state = viewportGizmo.GetPersistentState();
        ReadBoolMember(value, "snapEnabled", state.snapEnabled);
        ReadFloatMember(value, "translationIncrement", 0.001f, 10000.0f,
            state.translationIncrement);
        ReadFloatMember(value, "rotationIncrement", 0.1f, 180.0f,
            state.rotationIncrement);
        ReadFloatMember(value, "scaleIncrement", 0.001f, 10.0f,
            state.scaleIncrement);

        const auto transformSpaceIt = value.find("transformSpace");
        if (transformSpaceIt != value.end() && transformSpaceIt->is_string())
        {
            const std::string& transformSpace =
                transformSpaceIt->get_ref<const std::string&>();
            if (transformSpace == "local")
            {
                state.transformSpace = ViewportGizmo::TransformSpace::Local;
            }
            else if (transformSpace == "world")
            {
                state.transformSpace = ViewportGizmo::TransformSpace::World;
            }
        }

        viewportGizmo.SetPersistentState(state);
    }

    nlohmann::json MeshEditorStateToJson(const MeshEditorPanel::PersistentState& state)
    {
        return nlohmann::json{
            { "previewPaneRatio", state.previewPaneRatio },
            { "previewLight", {
                { "direction", {
                    state.previewLight.direction.x,
                    state.previewLight.direction.y,
                    state.previewLight.direction.z } },
                { "color", {
                    state.previewLight.color.x,
                    state.previewLight.color.y,
                    state.previewLight.color.z } },
                { "exposure", state.previewLight.exposure },
                { "ambient", state.previewLight.ambient },
                { "showPosition", state.previewLight.showPosition },
                { "positionDistance", state.previewLight.positionDistance },
                { "sky", state.previewLight.sky },
                { "skyIntensity", state.previewLight.skyIntensity },
                { "levelLighting", state.previewLight.levelLighting },
                { "autoExposure", state.previewLight.autoExposure },
                { "exposureCompensationEv", state.previewLight.exposureCompensationEv },
                { "manualEv100", state.previewLight.manualEv100 }
            } }
        };
    }

    void LoadMeshEditorState(const nlohmann::json& value, MeshEditorPanel& meshEditor)
    {
        if (!value.is_object())
        {
            return;
        }

        MeshEditorPanel::PersistentState state = meshEditor.GetPersistentState();
        ReadFloatMember(value, "previewPaneRatio", 0.1f, 0.9f, state.previewPaneRatio);
        const auto lightIt = value.find("previewLight");
        if (lightIt != value.end() && lightIt->is_object())
        {
            const auto directionIt = lightIt->find("direction");
            if (directionIt != lightIt->end())
            {
                TryReadFloat3(*directionIt, state.previewLight.direction);
            }
            const auto colorIt = lightIt->find("color");
            if (colorIt != lightIt->end())
            {
                TryReadFloat3(*colorIt, state.previewLight.color);
            }
            ReadFloatMember(*lightIt, "exposure", 0.0f, 100.0f,
                state.previewLight.exposure);
            ReadFloatMember(*lightIt, "ambient", 0.0f, 10.0f,
                state.previewLight.ambient);
            ReadBoolMember(*lightIt, "showPosition", state.previewLight.showPosition);
            ReadFloatMember(*lightIt, "positionDistance", 0.25f, 8.0f,
                state.previewLight.positionDistance);
            const auto skyIt = lightIt->find("sky");
            if (skyIt != lightIt->end() && skyIt->is_string())
            {
                state.previewLight.sky = skyIt->get<std::string>();
            }
            ReadFloatMember(*lightIt, "skyIntensity", 0.0f, 16.0f,
                state.previewLight.skyIntensity);
            ReadBoolMember(*lightIt, "levelLighting", state.previewLight.levelLighting);
            ReadBoolMember(*lightIt, "autoExposure", state.previewLight.autoExposure);
            ReadFloatMember(*lightIt, "exposureCompensationEv", -16.0f, 16.0f,
                state.previewLight.exposureCompensationEv);
            ReadFloatMember(*lightIt, "manualEv100", -16.0f, 24.0f,
                state.previewLight.manualEv100);
        }
        meshEditor.SetPersistentState(state);
    }

    nlohmann::json BuildPanelStateJson(bool showContentBrowser,
        bool showOutliner,
        bool showInspector,
        bool showCommandHistory,
        bool showCommandBar,
        bool showModelChat,
        const ContentBrowserPanel& contentBrowser,
        const SceneOutlinerPanel& outliner,
        const MeshEditorPanel& meshEditor,
        const ViewportGizmo& viewportGizmo)
    {
        return nlohmann::json{
            { "contentBrowserVisible", showContentBrowser },
            { "outlinerVisible", showOutliner },
            { "inspectorVisible", showInspector },
            { "commandHistoryVisible", showCommandHistory },
            { "commandBarVisible", showCommandBar },
            { "modelChatVisible", showModelChat },
            { "contentBrowser", ContentBrowserStateToJson(contentBrowser.GetPersistentState()) },
            { "outliner", OutlinerStateToJson(outliner.GetPersistentState()) },
            { "meshEditor", MeshEditorStateToJson(meshEditor.GetPersistentState()) },
            { "viewportGizmo", ViewportGizmoStateToJson(viewportGizmo.GetPersistentState()) }
        };
    }

    bool AssetIdsMatch(const std::vector<EditorAssetId>& a,
        const std::vector<EditorAssetId>& b)
    {
        if (a.size() != b.size())
        {
            return false;
        }

        for (size_t i = 0; i < a.size(); ++i)
        {
            if (a[i].type != b[i].type || a[i].key != b[i].key)
            {
                return false;
            }
        }
        return true;
    }

    bool CollectionsMatch(const std::vector<ContentBrowserCollection>& a,
        const std::vector<ContentBrowserCollection>& b)
    {
        if (a.size() != b.size())
        {
            return false;
        }

        for (size_t i = 0; i < a.size(); ++i)
        {
            if (a[i].name != b[i].name ||
                !AssetIdsMatch(a[i].assets, b[i].assets) ||
                a[i].folders != b[i].folders)
            {
                return false;
            }
        }
        return true;
    }

    bool ContentBrowserStatesMatch(const ContentBrowserPanel::PersistentState& a,
        const ContentBrowserPanel::PersistentState& b)
    {
        return a.activeTypeFilters == b.activeTypeFilters &&
            a.selectedFolder == b.selectedFolder &&
            a.includeSubfolders == b.includeSubfolders &&
            a.viewMode == b.viewMode &&
            a.sourcesWidth == b.sourcesWidth &&
            AssetIdsMatch(a.favoriteAssets, b.favoriteAssets) &&
            a.favoriteFolders == b.favoriteFolders &&
            CollectionsMatch(a.collections, b.collections);
    }

    bool OutlinerStatesMatch(const SceneOutlinerPanel::PersistentState& a,
        const SceneOutlinerPanel::PersistentState& b)
    {
        return a.meshesGroupOpen == b.meshesGroupOpen &&
            a.lightsGroupOpen == b.lightsGroupOpen &&
            a.camerasGroupOpen == b.camerasGroupOpen &&
            a.environmentGroupOpen == b.environmentGroupOpen &&
            a.postProcessGroupOpen == b.postProcessGroupOpen &&
            a.otherGroupOpen == b.otherGroupOpen &&
            a.trackSelection == b.trackSelection;
    }

    bool ViewportGizmoStatesMatch(const ViewportGizmo::PersistentState& a,
        const ViewportGizmo::PersistentState& b)
    {
        return a.snapEnabled == b.snapEnabled &&
            a.translationIncrement == b.translationIncrement &&
            a.rotationIncrement == b.rotationIncrement &&
            a.scaleIncrement == b.scaleIncrement &&
            a.transformSpace == b.transformSpace;
    }

    bool MeshEditorStatesMatch(const MeshEditorPanel::PersistentState& a,
        const MeshEditorPanel::PersistentState& b)
    {
        return a.previewPaneRatio == b.previewPaneRatio &&
            a.previewLight.direction.x == b.previewLight.direction.x &&
            a.previewLight.direction.y == b.previewLight.direction.y &&
            a.previewLight.direction.z == b.previewLight.direction.z &&
            a.previewLight.color.x == b.previewLight.color.x &&
            a.previewLight.color.y == b.previewLight.color.y &&
            a.previewLight.color.z == b.previewLight.color.z &&
            a.previewLight.exposure == b.previewLight.exposure &&
            a.previewLight.ambient == b.previewLight.ambient &&
            a.previewLight.showPosition == b.previewLight.showPosition &&
            a.previewLight.positionDistance == b.previewLight.positionDistance &&
            a.previewLight.sky == b.previewLight.sky &&
            a.previewLight.skyIntensity == b.previewLight.skyIntensity &&
            a.previewLight.levelLighting == b.previewLight.levelLighting &&
            a.previewLight.autoExposure == b.previewLight.autoExposure &&
            a.previewLight.exposureCompensationEv == b.previewLight.exposureCompensationEv &&
            a.previewLight.manualEv100 == b.previewLight.manualEv100;
    }

    void LoadEditorPanelState(bool& showContentBrowser,
        bool& showOutliner,
        bool& showInspector,
        bool& showCommandHistory,
        bool& showCommandBar,
        bool& showModelChat,
        ContentBrowserPanel& contentBrowser,
        SceneOutlinerPanel& outliner,
        MeshEditorPanel& meshEditor,
        ViewportGizmo& viewportGizmo)
    {
        const nlohmann::json root = LoadEditorStateJson();
        const auto levelEditorIt = root.find("levelEditor");
        if (levelEditorIt == root.end() || !levelEditorIt->is_object())
        {
            return;
        }

        const auto panelStateIt = levelEditorIt->find("panelState");
        if (panelStateIt == levelEditorIt->end() || !panelStateIt->is_object())
        {
            return;
        }

        const nlohmann::json& panelState = *panelStateIt;
        ReadBoolMember(panelState, "contentBrowserVisible", showContentBrowser);
        ReadBoolMember(panelState, "outlinerVisible", showOutliner);
        ReadBoolMember(panelState, "inspectorVisible", showInspector);
        ReadBoolMember(panelState, "commandHistoryVisible", showCommandHistory);
        ReadBoolMember(panelState, "commandBarVisible", showCommandBar);
        ReadBoolMember(panelState, "modelChatVisible", showModelChat);

        const auto contentBrowserIt = panelState.find("contentBrowser");
        if (contentBrowserIt != panelState.end())
        {
            LoadContentBrowserState(*contentBrowserIt, contentBrowser);
        }
        const auto outlinerIt = panelState.find("outliner");
        if (outlinerIt != panelState.end())
        {
            LoadOutlinerState(*outlinerIt, outliner);
        }
        const auto meshEditorIt = panelState.find("meshEditor");
        if (meshEditorIt != panelState.end())
        {
            LoadMeshEditorState(*meshEditorIt, meshEditor);
        }
        const auto viewportGizmoIt = panelState.find("viewportGizmo");
        if (viewportGizmoIt != panelState.end())
        {
            LoadViewportGizmoState(*viewportGizmoIt, viewportGizmo);
        }
    }

    bool SaveEditorPanelState(const nlohmann::json& panelState)
    {
        nlohmann::json root = LoadEditorStateJson();
        if (!root["levelEditor"].is_object())
        {
            root["levelEditor"] = nlohmann::json::object();
        }
        root["levelEditor"]["panelState"] = panelState;
        return SaveEditorStateJson(root);
    }

    bool LoadLevelCameraState(const std::string& levelPath, LevelCameraState& out)
    {
        const std::string normalizedPath = NormalizeLevelPath(levelPath);
        if (normalizedPath.empty())
        {
            return false;
        }

        const nlohmann::json root = LoadEditorStateJson();
        const auto levelEditorIt = root.find("levelEditor");
        if (levelEditorIt == root.end() || !levelEditorIt->is_object())
        {
            return false;
        }

        const auto cameraStatesIt = levelEditorIt->find("levelCameraStates");
        if (cameraStatesIt != levelEditorIt->end() && cameraStatesIt->is_object())
        {
            const auto cameraStateIt = cameraStatesIt->find(normalizedPath);
            if (cameraStateIt != cameraStatesIt->end() && TryReadLevelCameraState(*cameraStateIt, out))
            {
                return true;
            }
        }

        const auto lastCameraIt = levelEditorIt->find("lastLevelCamera");
        if (lastCameraIt != levelEditorIt->end() && lastCameraIt->is_object() &&
            NormalizeLevelPath(jsonfield::Value(*lastCameraIt, "level", std::string())) == normalizedPath)
        {
            return TryReadLevelCameraState(*lastCameraIt, out);
        }

        return false;
    }

    std::array<bool, kCameraBookmarkCount> LoadCameraBookmarkSlots(const std::string& levelPath)
    {
        std::array<bool, kCameraBookmarkCount> slots{};
        LevelCameraState state;
        if (!LoadLevelCameraState(levelPath, state))
        {
            return slots;
        }

        for (std::size_t index = 0; index < slots.size(); ++index)
        {
            slots[index] = state.bookmarks[index].stored;
        }
        return slots;
    }

    bool WriteLevelCameraState(const std::string& levelPath, const LevelCameraState& cameraState)
    {
        const std::string normalizedPath = NormalizeLevelPath(levelPath);
        if (normalizedPath.empty())
        {
            return false;
        }

        nlohmann::json root = LoadEditorStateJson();
        if (!root["levelEditor"].is_object())
        {
            root["levelEditor"] = nlohmann::json::object();
        }

        nlohmann::json& levelEditor = root["levelEditor"];
        if (!levelEditor["levelCameraStates"].is_object())
        {
            levelEditor["levelCameraStates"] = nlohmann::json::object();
        }

        const nlohmann::json stateJson = LevelCameraStateToJson(normalizedPath, cameraState);
        levelEditor["levelCameraStates"][normalizedPath] = stateJson;
        levelEditor["lastLevelCamera"] = stateJson;
        return SaveEditorStateJson(root);
    }

    bool SaveLevelCameraState(const std::string& levelPath, const Camera& camera)
    {
        const std::string normalizedPath = NormalizeLevelPath(levelPath);
        if (normalizedPath.empty())
        {
            return false;
        }

        LevelCameraState state;
        LoadLevelCameraState(normalizedPath, state);
        const LevelCameraState current = CaptureLevelCameraState(camera);
        state.position = current.position;
        state.yaw = current.yaw;
        state.pitch = current.pitch;
        return WriteLevelCameraState(normalizedPath, state);
    }

    bool StoreCameraBookmark(const std::string& levelPath, int slot, const Camera& camera)
    {
        if (slot < 0 || static_cast<std::size_t>(slot) >= kCameraBookmarkCount)
        {
            return false;
        }

        const std::string normalizedPath = NormalizeLevelPath(levelPath);
        if (normalizedPath.empty())
        {
            return false;
        }

        LevelCameraState state;
        LoadLevelCameraState(normalizedPath, state);
        const LevelCameraState current = CaptureLevelCameraState(camera);
        state.position = current.position;
        state.yaw = current.yaw;
        state.pitch = current.pitch;
        state.bookmarks[static_cast<std::size_t>(slot)].stored = true;
        state.bookmarks[static_cast<std::size_t>(slot)].pose = current;
        return WriteLevelCameraState(normalizedPath, state);
    }

    bool RecallCameraBookmark(Renderer& renderer,
        Scene& scene,
        const std::string& levelPath,
        int slot)
    {
        if (slot < 0 || static_cast<std::size_t>(slot) >= kCameraBookmarkCount)
        {
            return false;
        }

        LevelCameraState state;
        if (!LoadLevelCameraState(levelPath, state))
        {
            return false;
        }

        const CameraBookmark& bookmark = state.bookmarks[static_cast<std::size_t>(slot)];
        if (!bookmark.stored)
        {
            return false;
        }

        Camera& camera = scene.CameraRef();
        camera.SetPosition(bookmark.pose.position);
        camera.SetYawPitchRoll(bookmark.pose.yaw, bookmark.pose.pitch, bookmark.pose.roll);
        camera.CalcMatrices(&renderer);
        camera.ResetHistory();
        return true;
    }

    bool RestoreLevelCameraState(Renderer& renderer, Scene& scene, const std::string& levelPath)
    {
        LevelCameraState cameraState;
        if (!LoadLevelCameraState(levelPath, cameraState))
        {
            return false;
        }

        Camera& camera = scene.CameraRef();
        camera.SetPosition(cameraState.position);
        camera.SetYawPitchRoll(cameraState.yaw, cameraState.pitch, cameraState.roll);
        camera.CalcMatrices(&renderer);
        camera.ResetHistory();
        return true;
    }

    bool ApplyLevelCameraStateToLoadOptions(const std::string& levelPath, LevelLoadOptions& options)
    {
        LevelCameraState cameraState;
        if (!LoadLevelCameraState(levelPath, cameraState))
        {
            return false;
        }

        options.cameraOverride =
            LevelCameraOverride{ cameraState.position, cameraState.yaw, cameraState.pitch, cameraState.roll };
        return true;
    }

    void LoadEditorState(std::vector<std::string>& recentLevelPaths, int& selectionOutlineRadius,
        float& buryDepthPercent)
    {
        recentLevelPaths.clear();
        const nlohmann::json root = LoadEditorStateJson();
        const auto levelEditorIt = root.find("levelEditor");
        if (levelEditorIt == root.end() || !levelEditorIt->is_object())
        {
            return;
        }

        const auto outlineRadiusIt = levelEditorIt->find("selectionOutlineRadius");
        if (outlineRadiusIt != levelEditorIt->end() && outlineRadiusIt->is_number_integer())
        {
            selectionOutlineRadius = std::clamp(outlineRadiusIt->get<int>(), 1, 8);
        }

        const auto buryIt = levelEditorIt->find("buryDepthPercent");
        if (buryIt != levelEditorIt->end() && buryIt->is_number())
        {
            buryDepthPercent = std::clamp(buryIt->get<float>(), 0.05f, 25.0f);
        }

        const auto recentIt = levelEditorIt->find("recentLevels");
        if (recentIt == levelEditorIt->end() || !recentIt->is_array())
        {
            return;
        }

        for (const nlohmann::json& item : *recentIt)
        {
            if (!item.is_string())
            {
                continue;
            }

            const std::string normalizedPath = NormalizeLevelPath(item.get<std::string>());
            if (normalizedPath.empty() ||
                std::find(recentLevelPaths.begin(), recentLevelPaths.end(), normalizedPath) != recentLevelPaths.end())
            {
                continue;
            }

            recentLevelPaths.push_back(normalizedPath);
            if (recentLevelPaths.size() >= kMaxRecentLevels)
            {
                break;
            }
        }
    }

    // The local model's paths live beside the other editor preferences. They are read
    // once at first open and written back whenever the settings UI changes them; the
    // fetch script prints the same block so it can be pasted instead.
    LlmIntentSettings LoadIntentModelSettings()
    {
        const nlohmann::json root = LoadEditorStateJson();
        const auto levelEditorIt = root.find("levelEditor");
        if (levelEditorIt == root.end() || !levelEditorIt->is_object())
        {
            return LlmIntentSettings{};
        }
        return LlmIntentSource::LoadSettings(*levelEditorIt);
    }

    std::vector<std::string> LoadCommandBarHistory()
    {
        std::vector<std::string> history;
        const nlohmann::json root = LoadEditorStateJson();
        const auto levelEditorIt = root.find("levelEditor");
        if (levelEditorIt == root.end() || !levelEditorIt->is_object())
        {
            return history;
        }
        const auto historyIt = levelEditorIt->find("commandBarHistory");
        if (historyIt == levelEditorIt->end() || !historyIt->is_array())
        {
            return history;
        }
        for (const nlohmann::json& entry : *historyIt)
        {
            if (entry.is_string())
            {
                history.push_back(entry.get<std::string>());
            }
        }
        return history;
    }

    bool SaveCommandBarHistory(const std::vector<std::string>& history)
    {
        nlohmann::json root = LoadEditorStateJson();
        if (!root["levelEditor"].is_object())
        {
            root["levelEditor"] = nlohmann::json::object();
        }
        root["levelEditor"]["commandBarHistory"] = history;
        return SaveEditorStateJson(root);
    }

    // WHAT THE MODEL REMEMBERS, PER LEVEL, kept across restarts. Stored compact -- `u` and
    // `a` rather than user/assistant -- because a level's memory runs to a few thousand
    // characters and this file is read on every boot.
    // A level path becomes a file name. The whole path goes in, separators and all, because
    // two levels can share a stem and a memory attached to the wrong atoll is worse than no
    // memory. The level path is kept INSIDE the file as well, so a file whose name got
    // mangled by a filesystem is still readable for what it is.
    std::string SessionFileName(const std::string& levelPath)
    {
        // The level's own ".json" comes off first, or the file is called atoll.json.json.
        std::string stem = levelPath;
        if (stem.size() > 5 && stem.compare(stem.size() - 5, 5, ".json") == 0)
        {
            stem.erase(stem.size() - 5);
        }
        std::string name;
        name.reserve(stem.size() + 5);
        for (const char ch : stem)
        {
            const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_';
            name.push_back(safe ? ch : '_');
        }
        return name + ".json";
    }

    bool SaveCommandBarSession(const std::string& levelPath,
        const std::vector<IntentTurn>* turns)
    {
        std::error_code ec;
        std::filesystem::create_directories(kCommandBarSessionsDir, ec);
        const std::filesystem::path path =
            std::filesystem::path(kCommandBarSessionsDir) / SessionFileName(levelPath);
        if (!turns || turns->empty())
        {
            // AN EMPTY MEMORY IS A DELETED FILE, not a file holding an empty list. Otherwise
            // a level whose memory was cleared keeps a file forever, and the next reader has
            // to know that `[]` and "never talked about" are the same thing.
            std::filesystem::remove(path, ec);
            return true;
        }
        nlohmann::json list = nlohmann::json::array();
        for (const IntentTurn& turn : *turns)
        {
            list.push_back({ { "u", turn.user }, { "a", turn.assistant } });
        }
        nlohmann::json root = nlohmann::json::object();
        root["level"] = levelPath;
        root["turns"] = std::move(list);
        std::ofstream file(path, std::ios::binary);
        if (!file)
        {
            return false;
        }
        file << root.dump(2) << '\n';
        return file.good();
    }

    std::map<std::string, std::vector<IntentTurn>> LoadCommandBarSessions()
    {
        std::map<std::string, std::vector<IntentTurn>> sessions;
        std::error_code ec;
        if (!std::filesystem::is_directory(kCommandBarSessionsDir, ec))
        {
            return sessions;
        }
        for (std::filesystem::directory_iterator it(kCommandBarSessionsDir, ec), end;
             it != end; it.increment(ec))
        {
            if (ec || !it->is_regular_file(ec) || it->path().extension() != ".json")
            {
                continue;
            }
            std::ifstream file(it->path(), std::ios::binary);
            if (!file)
            {
                continue;
            }
            const nlohmann::json root =
                nlohmann::json::parse(file, nullptr, false, /*ignore_comments=*/true);
            if (!root.is_object())
            {
                continue;
            }
            // The path inside the file is authoritative -- the NAME is a flattening of it
            // and cannot be turned back into a path.
            const std::string level = jsonfield::Value(root, "level", std::string{});
            const auto stored = root.find("turns");
            if (level.empty() || stored == root.end() || !stored->is_array())
            {
                continue;
            }
            std::vector<IntentTurn> turns;
            for (const nlohmann::json& entry : *stored)
            {
                if (!entry.is_object())
                {
                    continue;
                }
                IntentTurn turn;
                turn.user = jsonfield::Value(entry, "u", std::string{});
                turn.assistant = jsonfield::Value(entry, "a", std::string{});
                if (!turn.user.empty() || !turn.assistant.empty())
                {
                    turns.push_back(std::move(turn));
                }
            }
            if (!turns.empty())
            {
                sessions[level] = std::move(turns);
            }
        }
        return sessions;
    }

    bool SaveIntentModelSettings(const LlmIntentSettings& settings)
    {
        nlohmann::json root = LoadEditorStateJson();
        if (!root["levelEditor"].is_object())
        {
            root["levelEditor"] = nlohmann::json::object();
        }
        root["levelEditor"]["intentModel"] = LlmIntentSource::SaveSettings(settings);
        return SaveEditorStateJson(root);
    }

    bool SaveEditorState(const std::vector<std::string>& recentLevelPaths, int selectionOutlineRadius,
        float buryDepthPercent)
    {
        nlohmann::json root = LoadEditorStateJson();
        nlohmann::json recent = nlohmann::json::array();
        for (const std::string& path : recentLevelPaths)
        {
            const std::string normalizedPath = NormalizeLevelPath(path);
            if (!normalizedPath.empty())
            {
                recent.push_back(normalizedPath);
            }
        }

        if (!root["levelEditor"].is_object())
        {
            root["levelEditor"] = nlohmann::json::object();
        }
        root["levelEditor"]["recentLevels"] = std::move(recent);
        root["levelEditor"]["selectionOutlineRadius"] = std::clamp(selectionOutlineRadius, 1, 8);
        root["levelEditor"]["buryDepthPercent"] = std::clamp(buryDepthPercent, 0.05f, 25.0f);
        return SaveEditorStateJson(root);
    }

    bool RememberRecentLevel(std::vector<std::string>& recentLevelPaths, const std::string& path)
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (normalizedPath.empty())
        {
            return false;
        }

        const std::vector<std::string> oldRecentLevelPaths = recentLevelPaths;

        for (auto it = recentLevelPaths.begin(); it != recentLevelPaths.end();)
        {
            if (*it == normalizedPath)
            {
                it = recentLevelPaths.erase(it);
            }
            else
            {
                ++it;
            }
        }

        recentLevelPaths.insert(recentLevelPaths.begin(), normalizedPath);
        if (recentLevelPaths.size() > kMaxRecentLevels)
        {
            recentLevelPaths.resize(kMaxRecentLevels);
        }
        return recentLevelPaths != oldRecentLevelPaths;
    }

    bool ForgetRecentLevel(std::vector<std::string>& recentLevelPaths, const std::string& path)
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (normalizedPath.empty())
        {
            return false;
        }

        const auto oldSize = recentLevelPaths.size();
        recentLevelPaths.erase(std::remove(recentLevelPaths.begin(), recentLevelPaths.end(), normalizedPath), recentLevelPaths.end());
        return recentLevelPaths.size() != oldSize;
    }

    bool LevelFileExists(const std::string& path)
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (normalizedPath.empty())
        {
            return false;
        }

        std::error_code ec;
        const std::filesystem::path fsPath(normalizedPath);
        const bool exists = std::filesystem::exists(fsPath, ec);
        const bool regularFile = exists && std::filesystem::is_regular_file(fsPath, ec);
        return !ec && regularFile;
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
}

std::string EditorController::LoadLastOpenedLevelPath()
{
    const nlohmann::json root = LoadEditorStateJson();
    const auto levelEditorIt = root.find("levelEditor");
    if (levelEditorIt == root.end() || !levelEditorIt->is_object())
    {
        return {};
    }

    const auto recentIt = levelEditorIt->find("recentLevels");
    if (recentIt == levelEditorIt->end() || !recentIt->is_array() || recentIt->empty() ||
        !(*recentIt)[0].is_string())
    {
        return {};
    }

    const std::string path = NormalizeLevelPath((*recentIt)[0].get<std::string>());
    if (!LevelFileExists(path))
    {
        return {};
    }

    // JsonLevel::Load currently has a void contract, so validate here before choosing the boot
    // path. Otherwise malformed remembered JSON would leave the initial scene half-loaded and the
    // LevelManager could not report the failure back to App::InitScene for a demo-level fallback.
    std::ifstream file(path, std::ios::binary);
    const nlohmann::json level = nlohmann::json::parse(
        file,
        nullptr,
        false,
        /*ignore_comments=*/true);
    return level.is_object() ? path : std::string();
}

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

void EditorController::FindRaceCourse(game::RaceCourse& out) const
{
    for (const EditorObject& object : document_.Objects())
    {
        if (object.enabled) { game::ReadRaceKeys(object.properties, object.transform.position, out); }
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

bool EditorController::McpLevelHost::Save(std::string& outText)
{
    EditorSceneDocument& document = owner_.document_;
    const std::string path = NormalizeLevelPath(document.LevelPath());
    if (path.empty())
    {
        outText = "the level has no file yet; Save As is the person's (File > Save As)";
        return false;
    }
    if (!LevelDocumentSerializer::SaveToFile(document, path))
    {
        owner_.levelStatus_ = "Save failed";
        outText = "writing " + path + " failed; the level is unchanged on disk";
        return false;
    }
    document.SetDirty(false);
    owner_.levelStatus_ = "Saved " + path + " (MCP)";
    LOG_INFO(logging::LogCategory::Editor, "MCP: saved {} ({} objects)", path, document.Objects().size());
    outText = "Saved " + path + " (" + std::to_string(document.Objects().size()) + " objects, " +
        std::to_string(document.Environment().size()) + " environment entries)";
    return true;
}

bool EditorController::McpLevelHost::Open(const std::string& path, bool discardChanges, std::string& outText)
{
    if (!levelManager)
    {
        outText = "the editor has not drawn a frame yet; try again";
        return false;
    }
    const std::string normalized = NormalizeLevelPath(path);
    if (normalized.empty() || !LevelFileExists(normalized))
    {
        outText = "no level file at " + path;
        return false;
    }
    if (owner_.document_.IsDirty() && !discardChanges)
    {
        outText = "the open level (" + owner_.document_.LevelPath() + ") has unsaved edits -- the person's: save_level "
                  "if they asked, or open_level with discardChanges: true if they agreed to lose them";
        return false;
    }
    if (!owner_.RequestOpenLevelPath(*levelManager, normalized, /*preserveCameraTransform=*/false,
                                     /*bypassUnsavedChangesConfirmation=*/true))
    {
        outText = owner_.levelStatus_.empty() ? "opening " + normalized + " failed" : owner_.levelStatus_;
        return false;
    }
    LOG_INFO(logging::LogCategory::Editor, "MCP: opening {}", normalized);
    outText = "Opening " + normalized + " -- the load runs at the next frame; get_camera answers from it once it is in.";
    return true;
}

editormcp::LevelHost::Status EditorController::McpLevelHost::Describe()
{
    Status status;
    status.path = NormalizeLevelPath(owner_.document_.LevelPath());
    status.loading = owner_.pendingLevelAction_ != PendingLevelAction::None; // cleared when the request completes
    status.dirty = owner_.document_.IsDirty();
    return status;
}

editormcp::ModelHost::Status EditorController::McpModelHost::Describe() const
{
    Status s;
    LlmIntentSource& model = owner_.commandBar_.Model();
    s.configured = owner_.commandBar_.ModelSettings().Configured();
    s.warmed = owner_.modelWarmed_;
    s.busy = model.Busy() || model.BusyInBackground();
    s.serverUp = model.ServerIsUp();
    s.ownsServer = model.OwnsRunningServer();
    s.previewAwaitsRun = owner_.commandBar_.PreviewAwaitsRun();
    s.askPending = !pendingPhrase.empty();
    s.serverLine = model.StatusLine();
    s.boxStatus = owner_.commandBar_.StatusText();
    s.lastAnswer = model.LastRawAnswer();
    return s;
}

bool EditorController::McpModelHost::RunPreview(std::string& outStatus)
{
    if (!owner_.commandBar_.PreviewAwaitsRun()) { return false; }
    pendingRun = true; // pressed at the frame's harness step, through the button's own call
    outStatus = "from this frame's end; model {action: status} shows the box's outcome";
    return true;
}

bool EditorController::McpModelHost::StopServer(std::string& outStatus)
{
    return owner_.commandBar_.Model().StopServer(outStatus); // what "Stop server" calls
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

std::string EditorController::McpThumbnailHost::Request(const std::vector<std::string>& assets)
{
    nlohmann::json out = nlohmann::json::array();
    for (const std::string& asset : assets)
    {
        auto it = status_.find(asset);
        if (it == status_.end())
        {
            if (!owner_.assetRegistry_.FindByPath(asset))
            {
                out.push_back({ { "asset", asset }, { "state", "not found" },
                    { "png", "" } });
                continue;
            }
            it = status_.emplace(asset, Status{}).first;
        }
        if (it->second.state == "queued" &&
            std::find(pending_.begin(), pending_.end(), asset) == pending_.end())
        {
            pending_.push_back(asset);
        }
        out.push_back({ { "asset", asset }, { "state", it->second.state }, { "png", it->second.png } });
        // A finished answer is handed out once; the next call bakes afresh (a changed source re-signs).
        if (it->second.state != "queued")
        {
            status_.erase(it);
        }
    }
    return out.dump();
}

void EditorController::McpThumbnailHost::Tick(Renderer& renderer, Scene& scene)
{
    if (pending_.empty())
    {
        return;
    }
    owner_.UpdateThumbnailEnvironment(scene);
    owner_.thumbnailCache_.BeginFrame(renderer);
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        Status& status = status_[*it];
        const EditorAssetRecord* record = owner_.assetRegistry_.FindByPath(*it);
        if (!record)
        {
            status.state = "not found";
            it = pending_.erase(it);
            continue;
        }
        const AssetThumbnailCache::View view =
            owner_.thumbnailCache_.Request(renderer, *record, owner_.assetRegistry_.Revision());
        if (view.state == AssetThumbnailCache::State::Ready)
        {
            status.state = "ready";
            status.png = owner_.thumbnailCache_.CachePath(record->id.key);
            LOG_INFO(logging::LogCategory::Editor, "MCP: thumbnail of {} ready ({})", *it, status.png);
            it = pending_.erase(it);
        }
        else if (view.state == AssetThumbnailCache::State::Failed || view.state == AssetThumbnailCache::State::Missing)
        {
            status.state = view.state == AssetThumbnailCache::State::Failed
                ? std::string("failed: ") + (view.failureReason ? view.failureReason : "?")
                : std::string("no preview for this asset type");
            it = pending_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    owner_.thumbnailCache_.ProcessPending(renderer);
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

EditorController::PanelStateSnapshot EditorController::CapturePanelState() const
{
    CPU_SCOPE(ProfilerScopes::kEditorPanelStateCapture);
    return PanelStateSnapshot{
        showContentBrowser_,
        showOutliner_,
        showInspector_,
        showCommandHistory_,
        showCommandBar_,
        showModelChat_,
        contentBrowser_.GetPersistentState(),
        outliner_.GetPersistentState(),
        meshEditor_.GetPersistentState(),
        viewportGizmo_.GetPersistentState()
    };
}

bool EditorController::PanelStateMatches(const PanelStateSnapshot& a,
    const PanelStateSnapshot& b)
{
    return a.showContentBrowser == b.showContentBrowser &&
        a.showOutliner == b.showOutliner &&
        a.showInspector == b.showInspector &&
        a.showCommandHistory == b.showCommandHistory &&
        a.showCommandBar == b.showCommandBar &&
        a.showModelChat == b.showModelChat &&
        ContentBrowserStatesMatch(a.contentBrowser, b.contentBrowser) &&
        OutlinerStatesMatch(a.outliner, b.outliner) &&
        MeshEditorStatesMatch(a.meshEditor, b.meshEditor) &&
        ViewportGizmoStatesMatch(a.viewportGizmo, b.viewportGizmo);
}

void EditorController::ReleaseGpuResources(Renderer& renderer)
{
    thumbnailCache_.ReleaseAll(renderer);
    contentBrowser_.ReleaseGpuResources();
    viewportGizmo_.ReleaseGpuResources();
    meshEditor_.ReleaseGpuResources(renderer);
}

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

// R21.1: Draw's phase -- the editor's panels into the extension registry, once.
void EditorController::RegisterPanels()
{
    EditorExtensionRegistry::RegisterBuiltins(extensions_);

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "contentBrowser",
        "Content Browser",
        &showContentBrowser_,
        true,
        [this](EditorContext& panelCtx)
        {
            UpdateThumbnailEnvironment(panelCtx.scene);

            const ContentBrowserAction action =
                contentBrowser_.Draw(assetRegistry_, selectedAsset_, extensions_,
                    document_, selection_.Primary(), panelCtx.renderer, thumbnailCache_,
                    &showContentBrowser_);
            if (!action.HasAction())
            {
                return;
            }

            // Opening the importer needs no asset — handle before the asset lookup.
            if (action.type == ContentBrowserAction::Type::OpenImportWindow)
            {
                showImportPanel_ = true;
                return;
            }

            const EditorAssetRecord* asset = assetRegistry_.FindById(action.asset);
            if (!asset)
            {
                return;
            }

            if (action.type == ContentBrowserAction::Type::ReimportAsset)
            {
                showImportPanel_ = true;
                importPanel_.BeginReimport(*asset, assetRegistry_);
            }
            else if (action.type == ContentBrowserAction::Type::EditMesh)
            {
                showMeshEditor_ = true;
                meshEditor_.Open(asset->path);
            }
            else if (action.type == ContentBrowserAction::Type::EditMaterial)
            {
                // I2: material id.key is the NAME (file stem); asset->path is the file.
                showMaterialEditor_ = true;
                materialEditor_.Open(asset->id.key, asset->path);
            }
            else if (action.type == ContentBrowserAction::Type::SpawnObject)
            {
                const IEditorObjectFactory* factory = extensions_.FindObjectFactory(action.objectFactoryType);
                if (!factory || !factory->CanBuildFromAsset(asset))
                {
                    return;
                }

                nlohmann::json objectJson = factory->BuildDefaultJson(asset, panelCtx, assetRegistry_);
                commandStack_.Execute(panelCtx, std::make_unique<SpawnMeshCommand>(std::move(objectJson)));
            }
            else if (action.type == ContentBrowserAction::Type::AssignMaterial)
            {
                const EditorObjectId primary = selection_.Primary();
                EditorObject* selected = document_.Find(primary);
                if (asset->id.type != EditorAssetType::MaterialPreset ||
                    !selected ||
                    selected->type != "staticMesh")
                {
                    levelStatus_ = "Select a static mesh before assigning a material";
                    return;
                }

                commandStack_.Execute(panelCtx,
                    std::make_unique<SetMaterialCommand>(primary, asset->id.key));
            }
            else if (action.type == ContentBrowserAction::Type::OpenLevel ||
                action.type == ContentBrowserAction::Type::OpenLevelPreservingCamera)
            {
                if (asset->id.type != EditorAssetType::Level)
                {
                    return;
                }
                const bool preserveCamera =
                    action.type == ContentBrowserAction::Type::OpenLevelPreservingCamera;
                RequestOpenLevelPath(panelCtx.levelManager, asset->path, preserveCamera);
            }
        }, 10)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "importAssets",
        "Import Assets",
        &showImportPanel_,
        true,
        [this](EditorContext& panelCtx)
        {
            // H3: importer window. It refreshes the AssetRegistry itself on completion; the
            // 2s poll picks up the new DDS/models entries too.
            if (importPanel_.Draw(assetRegistry_, &showImportPanel_))
            {
                // Everything a re-import invalidates in a session that is already running:
                // the path-keyed caches drop the entries whose file was rewritten, and the
                // objects standing on them get respawned. See ApplyImportInvalidation.
                ApplyImportInvalidation(panelCtx,
                    importPanel_.LastImportedName(),
                    importPanel_.LastImportedFiles());
                // The Mesh Editor edits an IN-MEMORY copy of its .mesh.json, loaded when the
                // asset was opened. The import just rewrote that file, and the panel's next
                // Save would dump the pre-import document back over it — erasing the LOD
                // settings the import persisted and re-baking the geometry to defaults
                // (user-hit 2026-08-21: coconut LOD3 339 -> 511 tris, 100% repro with both
                // windows open). Re-open so the panel edits what the import actually wrote;
                // covers split sidecars too via the models/<name> prefix.
                const std::string& imported = importPanel_.LastImportedName();
                if (!imported.empty() && !meshEditor_.CurrentPath().empty())
                {
                    // Copy, not a reference: Open() resets panel state including path_.
                    const std::string reopen = meshEditor_.CurrentPath();
                    const std::string current =
                        std::filesystem::path(reopen).generic_string();
                    if (current.rfind("models/" + imported, 0) == 0)
                    {
                        meshEditor_.Open(reopen);
                    }
                }
            }
        }, 60)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "meshEditor",
        "Mesh Editor",
        &showMeshEditor_,
        true,
        [this](EditorContext& panelCtx)
        {
            // J: edit a models/<name>/<name>.mesh.json's render defaults (materials/renderLayer/
            // spawnScale/texOffsScale). Opened by double-clicking the mesh asset in the browser.
            // Save live-applies to placed instances via panelCtx (scene/document/renderer).
            meshEditor_.Draw(panelCtx, assetRegistry_, &showMeshEditor_,
                [this](const std::string& materialName, const std::string& materialPath)
                {
                    materialEditor_.Open(materialName, materialPath);
                    showMaterialEditor_ = true;
                });
        }, 70)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "materialEditor",
        "Material Editor",
        &showMaterialEditor_,
        true,
        [this](EditorContext& panelCtx)
        {
            // I2: edit a data/materials/<name>.json (textures/params/flags/shader). Save
            // re-registers the preset, evicts its cache, and respawns referencing objects.
            materialEditor_.Draw(panelCtx, assetRegistry_, &showMaterialEditor_);
        }, 80)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "buildDistribution",
        "Build Distribution",
        &showBuildDistPanel_,
        true,
        [this](EditorContext& /*panelCtx*/)
        {
            BuildDistributionPanel::Hooks hooks;
            hooks.levelDirty = [this] { return document_.IsDirty(); };
            hooks.saveLevel = [this](std::string& why)
            {
                if (!mcpLevelHost_.levelManager) { why = "the level manager is not up yet"; return false; }
                return mcpLevelHost_.Save(why);
            };
            hooks.playing = [this] { return playing_; };
            hooks.selectObject = [this](const std::string& level, const std::string& object, std::string& why)
            {
                // The cook names a content path; the document may hold an absolute one.
                std::string open = NormalizeLevelPath(document_.LevelPath());
                std::string named = NormalizeLevelPath(level);
                const auto lower = [](std::string& s) { for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); } };
                lower(open);
                lower(named);
                const bool same = open == named ||
                    (open.size() > named.size() && open.compare(open.size() - named.size(), named.size(), named) == 0 &&
                     open[open.size() - named.size() - 1u] == '/');
                if (!same)
                {
                    why = "'" + object + "' is in " + level + ": open that level first";
                    return false;
                }
                for (const EditorObject& obj : document_.Objects())
                {
                    if (obj.name != object) { continue; }
                    selection_.Replace(obj.id);
                    showInspector_ = true;
                    return true;
                }
                why = "the open level has no object named '" + object + "' (renamed or deleted since the check)";
                return false;
            };
            buildDistPanel_.Draw(&showBuildDistPanel_, hooks);
        }, 100)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "levelErrors",
        "Level Errors",
        &showLevelErrors_,
        true,
        [this](EditorContext& /*panelCtx*/)
        {
            // J: list every placed object with a missing asset (geometry / material / texture).
            // The objects still exist and are grouped under "Bad Assets" in the outliner; they
            // just render nothing. Clicking a row selects the object.
            if (!ImGui::Begin("Level Errors", &showLevelErrors_))
            {
                ImGui::End();
                return;
            }
            if (assetErrors_.empty())
            {
                ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1.0f), "No asset errors in this level.");
                ImGui::End();
                return;
            }
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "%zu object(s) with missing assets:",
                assetErrors_.size());
            ImGui::Separator();
            for (const EditorObject& obj : document_.Objects())
            {
                const auto it = assetErrors_.find(obj.id.value);
                if (it == assetErrors_.end()) { continue; }
                ImGui::PushID(static_cast<int>(obj.id.value));
                const std::string header = (obj.name.empty() ? obj.type : obj.name) +
                    "  (" + std::to_string(it->second.size()) + ")";
                if (ImGui::Selectable(header.c_str()))
                {
                    selection_.Clear();
                    selection_.Add(obj.id, false);
                }
                ImGui::Indent();
                for (const std::string& msg : it->second)
                {
                    ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.5f, 1.0f), "- %s", msg.c_str());
                }
                ImGui::Unindent();
                ImGui::PopID();
            }
            ImGui::End();
        }, 90)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "sceneOutliner",
        "Scene Outliner",
        &showOutliner_,
        true,
        [this](EditorContext& panelCtx)
        {
            const OutlinerAction outlinerAction = outliner_.Draw(document_, selection_, assetErrors_, &showOutliner_);
            if (outlinerAction.type == OutlinerAction::Type::DeleteObject)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                DeleteSelection(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_, levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::DuplicateObject)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                DuplicateSelection(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_, levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::FrameSelection)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                if (!FrameSelection(panelCtx.renderer,
                        panelCtx.scene,
                        document_,
                        selection_))
                {
                    levelStatus_ = "Nothing to frame";
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::GroupSelection)
            {
                // Right-clicking a row outside the selection selects it first, as every
                // other entry in that menu does -- otherwise "Group" would act on
                // something other than what is highlighted, which is the one thing a
                // context menu must never do.
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                EditorIntent intent;
                intent.kind = EditorIntentKind::Command;
                intent.action = "group";
                intent.sourceLabel = "outliner";
                intent.target.scope = EditorIntentScope::Selected;
                intent.params["name"] = outlinerAction.nameValue;
                // THROUGH THE SAME ACTION THE MODEL USES, not a second implementation of
                // grouping: one undo entry, one set of rules about what a group name may
                // be, and a menu that cannot drift from the phrase that does the same.
                const EditorActionContext actionCtx{ panelCtx, assetRegistry_, extensions_ };
                const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
                if (!ExecuteIntent(actionCtx, commandStack_, preview, levelStatus_))
                {
                    levelStatus_ = preview.problem.empty() ? levelStatus_ : preview.problem;
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::RenameObject)
            {
                const EditorObject* object = document_.Find(outlinerAction.target);
                if (object)
                {
                    commandStack_.Execute(panelCtx, std::make_unique<RenameObjectCommand>(
                        outlinerAction.target,
                        object->name,
                        outlinerAction.nameValue));
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::SetEnabled ||
                outlinerAction.type == OutlinerAction::Type::SetEnvEnabled)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                SetSelectionEnabled(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_,
                    outlinerAction.enabledValue,
                    levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::SetGroupEnabled)
            {
                // The category's own box: its rows, not the selection -- switching a folder off is not a
                // request to select a hundred lamps. The rows' own action, so one undo entry and the same
                // rules (rows already in the asked-for state are left out of it).
                nlohmann::json params;
                params["enabled"] = outlinerAction.enabledValue;
                RunEditorAction(EditorActionContext{ panelCtx, assetRegistry_, extensions_ }, commandStack_,
                    MakeActionIntent("setEnabled", params), outlinerAction.targets, levelStatus_);
            }
        }, 20)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "inspector",
        "Inspector",
        &showInspector_,
        true,
        [this](EditorContext& panelCtx)
        {
            inspector_.Draw(panelCtx, commandStack_, assetRegistry_, extensions_, &showInspector_);
            // A course's "Race the bots" (EditorRaceTracks.h): the grid is set, the session starts at this frame's end.
            if (editorrace::TakeBotRacePlay()) { playRequest_ = PlayRequest{ PlayRequest::Kind::Play, false, true }; }
        }, 30)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "commandHistory",
        "Command History",
        &showCommandHistory_,
        true,
        [this](EditorContext& panelCtx)
        {
            commandHistory_.Draw(panelCtx, commandStack_, &showCommandHistory_);
        }, 40)); // R10.1: its order

    // E8: registered only when something can actually parse a phrase. With no source
    // available the panel is not hidden or greyed out -- it is not there at all, because
    // a text box that answers nothing is a control that lies about what the editor does.
    if (commandBar_.AnySourceAvailable())
    {
        extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
            "commandBar",
            "Command Bar",
            &showCommandBar_,
            true,
            [this](EditorContext& panelCtx)
            {
                commandBar_.Draw(panelCtx, commandStack_, assetRegistry_, extensions_,
                    buryDepthPercent_, &showCommandBar_);
            }, 50)); // R10.1: its order
    }

    // THE MODEL CHAT PANEL IS GONE, folded into the Command Bar. It was the same model
    // behind a second input box, and the person had to know which box a sentence
    // belonged in -- a distinction the thing that understands the sentence can make
    // better than the person writing it. The Command Bar now answers conversation too
    // (EditorIntentKind::Chat), in the same transcript, and offers a button when it
    // thinks the editor could carry something out.

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "viewportGizmo",
        "Viewport/Gizmo",
        nullptr,
        false,
        [this](EditorContext& panelCtx)
        {
            viewportGizmo_.Update(panelCtx, commandStack_, assetRegistry_, extensions_);
        }, 0, EditorPanelSlot::AfterWindows)); // R10.1: its order (drawn after the windows)

    extensionsRegistered_ = true;
}

// R21.1: Draw's phase -- the level file's operations, the dialogs' requests, clipboard, bookmarks -- into the record.
void EditorController::BindLevelFileOps(DrawFrame& f)
{
    f.queueLevelPathLoad = [this, &levelManager = f.levelManager](const std::string& path,
        bool preserveCameraTransform,
        PendingLevelAction action,
        std::string status) -> bool
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (normalizedPath.empty())
        {
            return false;
        }

        LevelLoadOptions options;
        options.preserveCameraTransform = preserveCameraTransform;
        options.editorDocument = &document_;
        if (!preserveCameraTransform)
        {
            ApplyLevelCameraStateToLoadOptions(normalizedPath, options);
        }

        levelManager.RequestLevelPathChange(normalizedPath, options);
        pendingLevelAction_ = action;
        pendingLevelPath_ = normalizedPath;
        levelStatus_ = std::move(status);
        return true;
    };
    f.openLevel = [this, &levelManager = f.levelManager,
        &saveCurrentLevelCameraState = f.saveCurrentLevelCameraState](const std::string& path) -> bool
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (normalizedPath.empty())
        {
            return false;
        }
        if (!LevelFileExists(normalizedPath))
        {
            if (ForgetRecentLevel(recentLevelPaths_, normalizedPath))
            {
                SaveEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
            }
            levelStatus_ = "Level file not found: " + normalizedPath;
            return false;
        }

        saveCurrentLevelCameraState(true);
        return RequestOpenLevelPath(levelManager, normalizedPath, false);
    };
    f.saveLevel = [this, &scene = f.scene,
        &markCameraStateSaved = f.markCameraStateSaved](const std::string& path) -> bool
    {
        const std::string normalizedPath = NormalizeLevelPath(path);
        if (!LevelDocumentSerializer::SaveToFile(document_, normalizedPath))
        {
            levelStatus_ = "Save failed";
            return false;
        }

        document_.SetLevelPath(normalizedPath);
        document_.SetDirty(false);
        if (RememberRecentLevel(recentLevelPaths_, normalizedPath))
        {
            SaveEditorState(recentLevelPaths_, selectionOutlineRadius_, buryDepthPercent_);
        }

        if (SaveLevelCameraState(normalizedPath, scene.CameraRef()))
        {
            markCameraStateSaved(normalizedPath, CaptureLevelCameraState(scene.CameraRef()));
        }
        cameraBookmarkSlots_ = LoadCameraBookmarkSlots(normalizedPath);

        levelStatus_ = "Saved " + normalizedPath;
        return true;
    };
    f.beginOpenLevelDialog = [this, &requestOpenLevelDialog = f.requestOpenLevelDialog]()
    {
        requestOpenLevelDialog = true;
    };
    f.beginSaveLevelAsDialog = [this, &requestSaveLevelAsDialog = f.requestSaveLevelAsDialog]()
    {
        requestSaveLevelAsDialog = true;
    };
    f.newLevel = [this, &saveCurrentLevelCameraState = f.saveCurrentLevelCameraState,
        &queueLevelPathLoad = f.queueLevelPathLoad]() -> bool
    {
        saveCurrentLevelCameraState(true);
        const nlohmann::json root = BuildNewLevelJson();
        ResetDocumentFromGeneratedLevel(document_, std::string(), root);

        const std::string scratchPath = NewLevelScratchPath();
        if (!LevelDocumentSerializer::SaveToFile(document_, scratchPath))
        {
            levelStatus_ = "New level failed";
            return false;
        }

        pendingNewLevelJson_ = root;
        return queueLevelPathLoad(scratchPath, false, PendingLevelAction::New, "Creating new level");
    };
    f.copySelection = [this]()
    {
        CopySelectionToClipboard(document_, selection_, objectClipboard_, levelStatus_);
    };
    f.pasteObject = [this, &ctx = *f.ctx]()
    {
        PasteObjectFromClipboard(ctx, commandStack_, objectClipboard_, levelStatus_);
    };
    f.recallCameraBookmark = [this, &renderer = f.renderer, &scene = f.scene,
        &markCameraStateSaved = f.markCameraStateSaved](int slot)
    {
        const std::string levelPath = NormalizeLevelPath(document_.LevelPath());
        if (levelPath.empty())
        {
            levelStatus_ = "Save the level before recalling camera bookmarks";
        }
        else if (RecallCameraBookmark(renderer, scene, levelPath, slot))
        {
            if (SaveLevelCameraState(levelPath, scene.CameraRef()))
            {
                markCameraStateSaved(levelPath, CaptureLevelCameraState(scene.CameraRef()));
            }
            levelStatus_ = "Recalled camera bookmark " + std::to_string(slot + 1);
        }
        else
        {
            levelStatus_ = "Camera bookmark " + std::to_string(slot + 1) + " is empty";
        }
    };
}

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
    // Draw's locals this phase uses (DrawFrame).
    Renderer& renderer = f.renderer;
    Scene& scene = f.scene;
    const bool logWindowOpen = f.logWindowOpen;
    EditorContext& ctx = *f.ctx;
    const EditorActionContext& actionCtx = *f.actionCtx;
    const auto& saveCurrentLevelCameraState = f.saveCurrentLevelCameraState;
    const auto& queueLevelPathLoad = f.queueLevelPathLoad;
    const auto& openLevel = f.openLevel;
    const auto& saveLevel = f.saveLevel;
    const auto& beginOpenLevelDialog = f.beginOpenLevelDialog;
    const auto& beginSaveLevelAsDialog = f.beginSaveLevelAsDialog;
    const auto& newLevel = f.newLevel;
    const auto& copySelection = f.copySelection;
    const auto& pasteObject = f.pasteObject;
    if (ImGui::BeginMenuBar())
    {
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
        // Only what is looked at. The world runs in Play, and Keep is K there: the level stands still while it is edited (docs/play_mode_plan.md).
        if (ImGui::BeginMenu("Physics"))
        {
            physics::Settings& settings = physics::GameSettings();
            bool showShapes = settings.debug != 0;
            if (ImGui::MenuItem("Show Collision", nullptr, &showShapes)) { settings.debug = showShapes ? 1 : 0; }
            ImGui::EndMenu();
        }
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
        ImGui::EndMenuBar();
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

// R21.1: Draw's phase -- the Level File dialog (open, save as).
void EditorController::DrawLevelFileDialog(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    const auto& openLevel = f.openLevel;
    const auto& saveLevel = f.saveLevel;
    if (levelFileDialogMode_ != LevelFileDialogMode::None)
    {
        ImGui::SetNextWindowSize(ImVec2(680.0f, 540.0f), ImGuiCond_Appearing);
        ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 440.0f), ImVec2(10000.0f, 10000.0f));
    }
    bool levelFileDialogOpen = levelFileDialogMode_ != LevelFileDialogMode::None;
    if (ImGui::BeginPopupModal("Level File", &levelFileDialogOpen, ImGuiWindowFlags_NoSavedSettings))
    {
        const bool saveAs = levelFileDialogMode_ == LevelFileDialogMode::SaveAs;
        const auto cancelDialog = [this]()
        {
            levelFileDialogMode_ = LevelFileDialogMode::None;
            levelFileDialogStatus_.clear();
            ImGui::CloseCurrentPopup();
        };

        ImGui::TextUnformatted(saveAs ? "Save Level As" : "Open Level");
        ImGui::Separator();

        ImGui::TextUnformatted("Directory");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputText("##levelFileDirectory", levelFileDialogDirectory_, sizeof(levelFileDialogDirectory_)))
        {
            NormalizeTextBuffer(levelFileDialogDirectory_);
        }
        if (ImGui::Button("Up"))
        {
            const std::filesystem::path directoryPath(levelFileDialogDirectory_);
            const std::filesystem::path parentPath = directoryPath.parent_path();
            if (!parentPath.empty() && parentPath != directoryPath)
            {
                SetTextBuffer(levelFileDialogDirectory_, parentPath.string());
                levelFileDialogStatus_.clear();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Data Levels"))
        {
            SetTextBuffer(levelFileDialogDirectory_, DefaultLevelsDirectory());
            levelFileDialogStatus_.clear();
        }

        ImGui::TextUnformatted(saveAs ? "File name" : "File");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputText("##levelFileName", levelFileDialogFileName_, sizeof(levelFileDialogFileName_)))
        {
            NormalizeTextBuffer(levelFileDialogFileName_);
        }

        std::string directoryStatus;
        const std::vector<FileDialogEntry> entries = ReadLevelDirectory(levelFileDialogDirectory_, directoryStatus);
        std::filesystem::path selectedPath = BuildDialogPath(levelFileDialogDirectory_, levelFileDialogFileName_);
        if (saveAs && levelFileDialogFileName_[0] != '\0')
        {
            selectedPath = EnsureJsonExtension(selectedPath);
        }
        const std::string selectedPathText = LevelPathString(selectedPath);
        const std::string shownStatus = levelFileDialogStatus_.empty() ? directoryStatus : levelFileDialogStatus_;
        const float footerLineHeight = ImGui::GetTextLineHeightWithSpacing();
        const float footerButtonHeight = ImGui::GetFrameHeightWithSpacing();
        const float footerReserveHeight = footerButtonHeight +
            footerLineHeight * (shownStatus.empty() ? 1.0f : 2.0f) +
            ImGui::GetStyle().ItemSpacing.y * 2.0f;
        const float fileListHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerReserveHeight);

        const auto commitDialog = [&]() -> bool
        {
            if (levelFileDialogFileName_[0] == '\0')
            {
                levelFileDialogStatus_ = "Choose a level file";
                return false;
            }

            std::filesystem::path path = BuildDialogPath(levelFileDialogDirectory_, levelFileDialogFileName_);
            if (saveAs)
            {
                path = EnsureJsonExtension(path);
            }
            if (!HasJsonExtension(path))
            {
                levelFileDialogStatus_ = "Level files must use .json";
                return false;
            }

            if (!saveAs)
            {
                std::error_code ec;
                const bool exists = std::filesystem::exists(path, ec);
                const bool regularFile = exists && std::filesystem::is_regular_file(path, ec);
                if (ec || !regularFile)
                {
                    levelFileDialogStatus_ = "Level file not found";
                    return false;
                }
            }

            const std::string normalizedPath = LevelPathString(path);
            const bool ok = saveAs ? saveLevel(normalizedPath) : openLevel(normalizedPath);
            if (ok)
            {
                levelFileDialogMode_ = LevelFileDialogMode::None;
                levelFileDialogStatus_.clear();
                ImGui::CloseCurrentPopup();
            }
            else
            {
                levelFileDialogStatus_ = saveAs ? "Save failed" : "Open failed";
            }
            return ok;
        };

        ImGui::BeginChild("LevelFileEntries", ImVec2(0.0f, fileListHeight), true);
        for (const FileDialogEntry& entry : entries)
        {
            const std::string label = entry.directory ? ("[Dir] " + entry.name) : entry.name;
            const bool selected = !entry.directory && entry.name == levelFileDialogFileName_;
            if (ImGui::Selectable(label.c_str(), selected))
            {
                if (!entry.directory)
                {
                    SetTextBuffer(levelFileDialogFileName_, entry.name);
                }
            }

            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            {
                if (entry.directory)
                {
                    const std::filesystem::path nextDirectory =
                        (std::filesystem::path(levelFileDialogDirectory_) / entry.name).lexically_normal();
                    SetTextBuffer(levelFileDialogDirectory_, nextDirectory.string());
                    SetTextBuffer(levelFileDialogFileName_, std::string());
                    levelFileDialogStatus_.clear();
                }
                else
                {
                    SetTextBuffer(levelFileDialogFileName_, entry.name);
                    commitDialog();
                }
            }
        }
        ImGui::EndChild();

        ImGui::TextDisabled("Path: %s", selectedPathText.c_str());
        if (!shownStatus.empty())
        {
            ImGui::TextDisabled("%s", shownStatus.c_str());
        }

        if (ImGui::Button(saveAs ? "Save" : "Open"))
        {
            commitDialog();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            cancelDialog();
        }
        if (!levelFileDialogOpen)
        {
            cancelDialog();
        }
        ImGui::EndPopup();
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

// R21.1: Draw's phase -- the registry's panels in their slots, and the unsaved-changes popup between them.
void EditorController::DrawPanelsAndPopups(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    LevelManager& levelManager = f.levelManager;
    EditorContext& ctx = *f.ctx;
    // R10.1: the panels in the slot, each visible one in its order (the registry's). Until R10.1 this was a list of names
    // beside the registration, and registering a panel was not drawing it: a panel left out of the list existed, toggled
    // from the Window menu, persisted its visibility -- and never appeared (twice, until a screenshot showed the gap); a
    // panel that went (the model chat, folded into the Command Bar) stayed named in it.
    const auto drawPanels = [this, &ctx](EditorPanelSlot slot)
    {
        for (const std::unique_ptr<IEditorPanel>& panel : extensions_.Panels())
        {
            if (panel->Slot() == slot && panel->IsVisible())
            {
                DrawPanelGuarded(*panel, ctx); // R10.2 (В10): one that throws is closed, the editor goes on
            }
        }
    };
    drawPanels(EditorPanelSlot::Window);
    constexpr float kOpenDirtyConfirmContentWidth = 440.0f;
    if (confirmOpenLevelPopupRequested_)
    {
        ImGui::OpenPopup("Unsaved Changes###ContentBrowserOpenDirtyConfirm");
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImVec2 popupPos = ImGui::GetMousePos();
        popupPos.x += 12.0f;
        popupPos.y += 12.0f;
        if (viewport)
        {
            const float minX = viewport->WorkPos.x + 8.0f;
            const float minY = viewport->WorkPos.y + 8.0f;
            const float maxX = viewport->WorkPos.x + viewport->WorkSize.x -
                kOpenDirtyConfirmContentWidth - 40.0f;
            const float maxY = viewport->WorkPos.y + viewport->WorkSize.y - 170.0f;
            popupPos.x = std::clamp(popupPos.x, minX, std::max(minX, maxX));
            popupPos.y = std::clamp(popupPos.y, minY, std::max(minY, maxY));
        }
        ImGui::SetNextWindowPos(popupPos, ImGuiCond_Appearing);
        ImGui::SetNextWindowContentSize(ImVec2(kOpenDirtyConfirmContentWidth, 0.0f));
        confirmOpenLevelPopupRequested_ = false;
    }
    if (ImGui::BeginPopupModal("Unsaved Changes###ContentBrowserOpenDirtyConfirm",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextWrapped("The current level has unsaved changes.");
        ImGui::TextWrapped("Loading another level will discard those changes.");
        ImGui::Separator();
        ImGui::Text("Level: %s", confirmOpenLevelPath_.c_str());
        if (ImGui::Button("Load Anyway"))
        {
            const std::string path = confirmOpenLevelPath_;
            const bool preserveCamera = confirmOpenLevelPreserveCamera_;
            confirmOpenLevelPath_.clear();
            confirmOpenLevelPreserveCamera_ = false;
            RequestOpenLevelPath(levelManager, path, preserveCamera, true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            confirmOpenLevelPath_.clear();
            confirmOpenLevelPreserveCamera_ = false;
            levelStatus_ = "Open level canceled";
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    drawPanels(EditorPanelSlot::AfterWindows); // the viewport's gizmo: after the windows, so the mouse's capture is current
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

#endif // WITH_EDITOR
