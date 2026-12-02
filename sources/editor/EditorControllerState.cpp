#include "editor/EditorControllerInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include "rendering/view/Camera.h"
#include "app/App.h"
#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "editor/intent/LlmIntentSource.h"
#include "rendering/core/Renderer.h"

// R21.3: what the editor remembers between runs -- editor_state.json (the panels, the Content Browser, the
// Outliner, the gizmo, the Mesh Editor, recent levels), a level's camera and its bookmarks, the Command Bar's
// history, sessions and model settings.
namespace editorcontroller
{
    constexpr size_t kMaxRecentLevels = 8;

    constexpr const char* kEditorStatePath = "editor_state.json";

    // ITS OWN FOLDER, ONE FILE PER LEVEL. Not a section of `editor_state.json`: that file is
    // read at boot and rewritten WHOLE whenever anything in it changes -- the camera, a
    // panel, a phrase -- while what the model remembers changes on every phrase and runs to
    // tens of kilobytes per level. And not one big sessions file either: a sentence typed
    // about the atoll is no reason to rewrite what is remembered about every other level.
    constexpr const char* kCommandBarSessionsDir = "editor_sessions";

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
} // namespace editorcontroller

// R21.3: the helpers live in namespace editorcontroller (EditorControllerInternal.h), split by responsibility over
// EditorController*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace editorcontroller;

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

#endif // WITH_EDITOR
