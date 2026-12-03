#include "editor/EditorControllerInternal.h"
#if WITH_EDITOR

#include "core/vfs/Vfs.h"
#include "app/scene/GtaoSettingsJson.h"
#include "app/scene/SkyAtmosphereSettingsJson.h"
#include "app/scene/VolumetricCloudSettingsJson.h"
#include "app/scene/TimeOfDaySettingsJson.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "rendering/view/Camera.h"
#include "app/App.h"
#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "editor/serialization/LevelDocumentSerializer.h"
#include "rendering/core/PhotographicSettingsJson.h"
#include "rendering/core/Renderer.h"
#include "rendering/lighting/Skybox.h"

// R21.3: levels as files -- a new level's default objects and its JSON, the Level File dialog (open, save as, a
// folder's listing), and the frame's level operations (open, save, new).
namespace editorcontroller
{
    struct FileDialogEntry
    {
        std::string name;
        bool directory = false;
    };

    std::string DefaultLevelsDirectory()
    {
        return "data/levels";
    }

    std::string DefaultOceanPresetPath()
    {
        return "data/ocean/default.json";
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

    // The global wind entity. Defaults mirror vfx::WindState's authored fields (WindJson::Keys(), the
    // keys the loader and EnvironmentRuntime's ApplyWind read) with a gentle breeze rather than dead calm, so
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
} // namespace editorcontroller

// R21.3: the helpers live in namespace editorcontroller (EditorControllerInternal.h), split by responsibility over
// EditorController*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace editorcontroller;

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

#endif // WITH_EDITOR
