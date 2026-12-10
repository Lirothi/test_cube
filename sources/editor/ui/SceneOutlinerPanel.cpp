#include "editor/ui/SceneOutlinerPanel.h"
#include "core/JsonField.h" // R9.6: jsonfield::Value -- value()'s conversions, no throw outside the loader
#if WITH_EDITOR

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

#include "app/game/RaceCourse.h"
#include "core/StringMatch.h"
#include "editor/EditorObjectMatch.h"
#include "editor/commands/SetRaceKeyCommand.h"
#include "editor/scene/EditorRaceTracks.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace
{
    enum class OutlinerTypeFilter
    {
        All,
        Meshes,
        StaticMesh,
        TransparentMesh,
        InstancedModels,
        Lights,
        Cameras,
        Skybox,
        Ocean,
        Wind,
        Jobs,
        Other
    };

    enum OutlinerColumnId
    {
        OutlinerColumn_Name = 1,
        OutlinerColumn_Type,
        OutlinerColumn_Id,
        OutlinerColumn_Enabled
    };

    enum class OutlinerGroup
    {
        BadAssets,
        Meshes,
        Lights,
        Cameras,
        Environment,
        // P6B+: the post-process block. These are not placed in the world and have no transform;
        // they are the level-wide look settings, and there is one of each. Grouping them apart
        // from Environment keeps a list that only grows (P7 fog, P8 bloom, P9 GI are all coming)
        // from burying the objects that DO sit somewhere.
        PostProcess,
        Jobs, // J3: what the player is paid for (game::kJobType)
        Other
    };

    struct TypeFilterOption
    {
        const char* label;
        OutlinerTypeFilter filter;
    };

    constexpr TypeFilterOption kTypeFilters[] = {
        { "All Types",        OutlinerTypeFilter::All },
        { "Meshes",           OutlinerTypeFilter::Meshes },
        { "Static Mesh",      OutlinerTypeFilter::StaticMesh },
        { "Transparent Mesh", OutlinerTypeFilter::TransparentMesh },
        { "Instanced Models", OutlinerTypeFilter::InstancedModels },
        { "Lights",           OutlinerTypeFilter::Lights },
        { "Cameras",          OutlinerTypeFilter::Cameras },
        { "Skybox",           OutlinerTypeFilter::Skybox },
        { "Ocean",            OutlinerTypeFilter::Ocean },
        { "Wind",             OutlinerTypeFilter::Wind },
        { "Jobs",             OutlinerTypeFilter::Jobs },
        { "Other",            OutlinerTypeFilter::Other },
    };

    std::string LowerCopy(std::string text)
    {
        for (char& ch : text)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return text;
    }

    void DrawSearchInputWithClear(const char* id, const char* hint, char* buffer, size_t bufferSize)
    {
        ImGui::SetNextItemWidth(-1.0f);
        const ImVec2 inputMin = ImGui::GetCursorScreenPos();
        const float inputWidth = ImGui::CalcItemWidth();
        const float frameHeight = ImGui::GetFrameHeight();
        const float buttonSize = frameHeight > 4.0f ? frameHeight - 4.0f : frameHeight;
        ImVec2 buttonPos(
            inputMin.x + inputWidth - buttonSize - 3.0f,
            inputMin.y + (frameHeight - buttonSize) * 0.5f);
        ImVec2 buttonMax(buttonPos.x + buttonSize, buttonPos.y + buttonSize);

        if (buffer[0] != '\0' &&
            ImGui::IsMouseHoveringRect(buttonPos, buttonMax, true) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            buffer[0] = '\0';
            ImGui::ClearActiveID();
        }

        ImGui::InputTextWithHint(id, hint, buffer, bufferSize);
        if (buffer[0] == '\0')
        {
            return;
        }

        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const float actualFrameHeight = itemMax.y - itemMin.y;
        const float actualButtonSize = actualFrameHeight > 4.0f ? actualFrameHeight - 4.0f : actualFrameHeight;
        buttonPos = ImVec2(
            itemMax.x - actualButtonSize - 3.0f,
            itemMin.y + (actualFrameHeight - actualButtonSize) * 0.5f);
        buttonMax = ImVec2(buttonPos.x + actualButtonSize, buttonPos.y + actualButtonSize);

        const bool clearHovered = ImGui::IsMouseHoveringRect(buttonPos, buttonMax, true);
        const ImU32 color = ImGui::GetColorU32(clearHovered ? ImGuiCol_Text : ImGuiCol_TextDisabled);
        const float pad = actualButtonSize > 12.0f ? 5.0f : 4.0f;
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->AddLine(
            ImVec2(buttonPos.x + pad, buttonPos.y + pad),
            ImVec2(buttonPos.x + actualButtonSize - pad, buttonPos.y + actualButtonSize - pad),
            color,
            1.5f);
        drawList->AddLine(
            ImVec2(buttonPos.x + actualButtonSize - pad, buttonPos.y + pad),
            ImVec2(buttonPos.x + pad, buttonPos.y + actualButtonSize - pad),
            color,
            1.5f);
    }

    bool IsLightType(const std::string& type)
    {
        return type == "pointLight" || type == "spotLight";
    }

    bool SupportsEnvironmentEnable(const EditorObject& object)
    {
        return IsLightType(object.type) || object.type == "ocean";
    }

    bool RowEnabledValue(const EditorObject& object, bool environment)
    {
        if (environment)
        {
            return SupportsEnvironmentEnable(object) && jsonfield::Value(object.properties, "enabled", true);
        }
        return object.enabled;
    }

    bool IsCameraType(const std::string& type)
    {
        return type == "camera" || type == "freeCameraStart" || type == "playerStart";
    }

    bool IsMeshType(const std::string& type)
    {
        return type == "staticMesh" || type == "transparentMesh" || type == "instancedModels";
    }

    bool IsKnownType(const std::string& type)
    {
        return IsMeshType(type) || IsLightType(type) || IsCameraType(type) ||
            type == "skybox" || type == "ocean" || type == "wind" || type == "skyAtmosphere" ||
            type == "volumetricCloud" || type == "job";
    }

    OutlinerGroup GroupForObject(const EditorObject& object)
    {
        if (IsMeshType(object.type))
        {
            return OutlinerGroup::Meshes;
        }
        if (IsLightType(object.type))
        {
            return OutlinerGroup::Lights;
        }
        if (IsCameraType(object.type))
        {
            return OutlinerGroup::Cameras;
        }
        if (object.type == "skybox" || object.type == "ocean" || object.type == "wind" ||
            object.type == "skyAtmosphere" || object.type == "volumetricCloud")
        {
            return OutlinerGroup::Environment;
        }
        if (object.type == "cameraExposure" || object.type == "colorPipeline" ||
            object.type == "gtao" || object.type == "heightFog" ||
            object.type == "bloom" || object.type == "postProcess")
        {
            return OutlinerGroup::PostProcess;
        }
        if (object.type == "job")
        {
            return OutlinerGroup::Jobs;
        }
        return OutlinerGroup::Other;
    }

    bool SupportsDuplicate(const EditorObject& object, bool environment)
    {
        return environment ?
            (object.type == "pointLight" || object.type == "spotLight") :
            object.type != "ocean";
    }

    bool SupportsFrameSelection(const EditorObject& object, bool environment)
    {
        if (!environment)
        {
            return true;
        }

        const auto position = object.properties.find("position");
        return position != object.properties.end() &&
            position->is_array() &&
            position->size() >= 3;
    }

    bool MatchesTypeFilter(const EditorObject& object, OutlinerTypeFilter filter)
    {
        const std::string& type = object.type;
        switch (filter)
        {
        case OutlinerTypeFilter::All:             return true;
        case OutlinerTypeFilter::Meshes:          return IsMeshType(type);
        case OutlinerTypeFilter::StaticMesh:      return type == "staticMesh";
        case OutlinerTypeFilter::TransparentMesh: return type == "transparentMesh";
        case OutlinerTypeFilter::InstancedModels: return type == "instancedModels";
        case OutlinerTypeFilter::Lights:          return IsLightType(type);
        case OutlinerTypeFilter::Cameras:         return IsCameraType(type);
        case OutlinerTypeFilter::Skybox:          return type == "skybox";
        case OutlinerTypeFilter::Ocean:           return type == "ocean";
        case OutlinerTypeFilter::Wind:            return type == "wind";
        case OutlinerTypeFilter::Jobs:            return type == "job";
        case OutlinerTypeFilter::Other:           return !IsKnownType(type);
        }
        return true;
    }

    // The predicate itself lives in editor/EditorObjectMatch.h: the natural-language
    // command bar resolves its selector through the same one, so a phrase and a typed
    // search select the same objects (docs/editor_llm_plan.md, E5).
    bool MatchesSearch(const EditorObject& object, const std::string& lowerNeedle)
    {
        return editormatch::MatchesSearch(object, lowerNeedle);
    }

    void PushEditorObjectId(EditorObjectId id)
    {
        char idText[32];
        std::snprintf(idText, sizeof(idText), "%llu",
            static_cast<unsigned long long>(id.value));
        ImGui::PushID(idText);
    }

    int CompareCaseInsensitive(const std::string& a, const std::string& b)
    {
        return textmatch::CompareCaseInsensitive(a, b);
    }

    int CompareRows(const EditorObject* a,
        bool aEnvironment,
        const EditorObject* b,
        bool bEnvironment,
        ImGuiID columnId)
    {
        if (!a || !b)
        {
            return a ? -1 : (b ? 1 : 0);
        }

        int result = 0;
        switch (columnId)
        {
        case OutlinerColumn_Name:
            result = CompareCaseInsensitive(a->name, b->name);
            break;
        case OutlinerColumn_Type:
            result = CompareCaseInsensitive(a->type, b->type);
            break;
        case OutlinerColumn_Id:
            if (a->id.value < b->id.value) { result = -1; }
            else if (a->id.value > b->id.value) { result = 1; }
            break;
        case OutlinerColumn_Enabled:
        {
            const bool aEnabled = RowEnabledValue(*a, aEnvironment);
            const bool bEnabled = RowEnabledValue(*b, bEnvironment);
            if (aEnabled != bEnabled)
            {
                result = aEnabled ? 1 : -1;
            }
            break;
        }
        default:
            break;
        }

        if (result == 0)
        {
            if (a->id.value < b->id.value) { result = -1; }
            else if (a->id.value > b->id.value) { result = 1; }
        }
        return result;
    }

}

void SceneOutlinerPanel::SortRows(std::vector<OutlinerRowRef>& rows,
    const ImGuiTableSortSpecs* sortSpecs)
{
    if (!sortSpecs || sortSpecs->SpecsCount <= 0)
    {
        return;
    }

    std::stable_sort(rows.begin(), rows.end(),
        [sortSpecs](const OutlinerRowRef& a, const OutlinerRowRef& b)
        {
            for (int n = 0; n < sortSpecs->SpecsCount; ++n)
            {
                const ImGuiTableColumnSortSpecs& spec = sortSpecs->Specs[n];
                int result = CompareRows(a.object,
                    a.environment,
                    b.object,
                    b.environment,
                    spec.ColumnUserID);
                if (result == 0)
                {
                    continue;
                }
                if (spec.SortDirection == ImGuiSortDirection_Descending)
                {
                    result = -result;
                }
                return result < 0;
            }
            return false;
        });
}

SceneOutlinerPanel::PersistentState SceneOutlinerPanel::GetPersistentState() const
{
    return PersistentState{
        meshesGroupOpen_,
        lightsGroupOpen_,
        camerasGroupOpen_,
        environmentGroupOpen_,
        postProcessGroupOpen_,
        otherGroupOpen_,
        trackSelection_
    };
}

void SceneOutlinerPanel::SetPersistentState(const PersistentState& state)
{
    meshesGroupOpen_ = state.meshesGroupOpen;
    lightsGroupOpen_ = state.lightsGroupOpen;
    camerasGroupOpen_ = state.camerasGroupOpen;
    environmentGroupOpen_ = state.environmentGroupOpen;
    postProcessGroupOpen_ = state.postProcessGroupOpen;
    otherGroupOpen_ = state.otherGroupOpen;
    trackSelection_ = state.trackSelection;
}

// R25: SceneOutlinerPanel::Draw's table was 692 lines of one function: four lambdas over Draw's locals and the
// panel's members, and the statements between them. Those locals and members are this class's references UNDER
// THEIR NAMES, so the lambdas are its methods and the statements four more, each moved verbatim (as R25.b cut the
// Inspector's ocean). It lives for one draw of the table.
class SceneOutlinerPanel::OutlinerTable
{
public:
    OutlinerTable(SceneOutlinerPanel& panel, EditorSceneDocument& documentIn, EditorSelection& selectionIn,
        OutlinerAction& actionIn, const EditorObjectId primarySelectionIn, bool& scrollToPrimaryIn,
        bool& primaryRowOnScreenIn, const int totalRowsIn, const int visibleRowsIn, const bool bucketsDirtyIn,
        std::vector<OutlinerRowRef>& badAssetsIn, std::vector<OutlinerRowRef>& meshesIn,
        std::map<std::string, std::vector<OutlinerRowRef>>& namedGroupsIn, std::vector<OutlinerRowRef>& lightsIn,
        std::vector<OutlinerRowRef>& camerasIn, std::vector<OutlinerRowRef>& environmentRowsIn,
        std::vector<OutlinerRowRef>& postProcessRowsIn, std::vector<OutlinerRowRef>& otherIn, std::vector<OutlinerRowRef>& jobsIn,
        std::map<std::string, std::map<int, std::vector<OutlinerRowRef>>>& raceIn)
        : document(documentIn), selection(selectionIn), action(actionIn), primarySelection(primarySelectionIn),
        scrollToPrimary(scrollToPrimaryIn), primaryRowOnScreen(primaryRowOnScreenIn), totalRows(totalRowsIn),
        visibleRows(visibleRowsIn), bucketsDirty(bucketsDirtyIn), badAssets(badAssetsIn), meshes(meshesIn),
        namedGroups(namedGroupsIn), lights(lightsIn), cameras(camerasIn), environmentRows(environmentRowsIn),
        postProcessRows(postProcessRowsIn), other(otherIn), jobs(jobsIn), race(raceIn), displayedOrder(panel.scratchDisplayedOrder_),
        badAssetsGroupOpen_(panel.badAssetsGroupOpen_), meshesGroupOpen_(panel.meshesGroupOpen_),
        lightsGroupOpen_(panel.lightsGroupOpen_), camerasGroupOpen_(panel.camerasGroupOpen_),
        environmentGroupOpen_(panel.environmentGroupOpen_), postProcessGroupOpen_(panel.postProcessGroupOpen_),
        otherGroupOpen_(panel.otherGroupOpen_), jobsGroupOpen_(panel.jobsGroupOpen_), rangeAnchor_(panel.rangeAnchor_),
        renamingObject_(panel.renamingObject_), renameBuffer_(panel.renameBuffer_),
        groupNameBuffer_(panel.groupNameBuffer_), renameFocusRequested_(panel.renameFocusRequested_),
        namedGroupOpen_(panel.namedGroupOpen_), raceGroupOpen_(panel.raceGroupOpen_), raceNodeOpen_(panel.raceNodeOpen_)
    {
    }
    OutlinerTable(const OutlinerTable&) = delete;
    OutlinerTable& operator=(const OutlinerTable&) = delete;

    // The table's body, in its order.
    void SetupAndSort();
    void BuildDisplayedOrder();
    void EmptyMessage();
    void Rows();

private:
    // Draw's lambdas, under their names.
    void appendDisplayedRows(const std::vector<OutlinerRowRef>& rows, bool groupOpen);
    void selectRow(EditorObjectId id);
    void drawRow(const OutlinerRowRef& row);
    void drawGroup(const char* id,
        const char* label,
        const std::vector<OutlinerRowRef>& rows,
        bool& groupOpen,
        const char* tooltip = nullptr);

    // Draw's locals.
    EditorSceneDocument& document;
    EditorSelection& selection;
    OutlinerAction& action;
    const EditorObjectId primarySelection;
    bool& scrollToPrimary;
    bool& primaryRowOnScreen;
    const int totalRows;
    const int visibleRows;
    const bool bucketsDirty;
    std::vector<OutlinerRowRef>& badAssets;
    std::vector<OutlinerRowRef>& meshes;
    std::map<std::string, std::vector<OutlinerRowRef>>& namedGroups;
    std::vector<OutlinerRowRef>& lights;
    std::vector<OutlinerRowRef>& cameras;
    std::vector<OutlinerRowRef>& environmentRows;
    std::vector<OutlinerRowRef>& postProcessRows;
    std::vector<OutlinerRowRef>& other;
    std::vector<OutlinerRowRef>& jobs;
    std::map<std::string, std::map<int, std::vector<OutlinerRowRef>>>& race;
    std::vector<EditorObjectId>& displayedOrder; // the panel's scratchDisplayedOrder_, as Draw bound it

    // The panel's members the table reads and writes.
    bool& badAssetsGroupOpen_;
    bool& meshesGroupOpen_;
    bool& lightsGroupOpen_;
    bool& camerasGroupOpen_;
    bool& environmentGroupOpen_;
    bool& postProcessGroupOpen_;
    bool& otherGroupOpen_;
    bool& jobsGroupOpen_;
    EditorObjectId& rangeAnchor_;
    EditorObjectId& renamingObject_;
    char (&renameBuffer_)[256];
    char (&groupNameBuffer_)[64];
    bool& renameFocusRequested_;
    std::map<std::string, bool>& namedGroupOpen_;
    bool& raceGroupOpen_;
    std::map<std::string, bool>& raceNodeOpen_;
};

OutlinerAction SceneOutlinerPanel::Draw(EditorSceneDocument& document, EditorSelection& selection,
    const std::unordered_map<std::uint64_t, std::vector<std::string>>& assetErrors, bool* open)
{
    CPU_SCOPE(ProfilerScopes::kSceneOutlinerDraw);
    OutlinerAction action;

    ImGui::SetNextWindowSize(ImVec2(360.0f, 420.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Scene Outliner", open))
    {
        ImGui::End();
        return action;
    }

    DrawFilters();

    const std::string lowerNeedle = LowerCopy(searchBuffer_);
    const OutlinerTypeFilter typeFilter = kTypeFilters[typeFilterIndex_].filter;
    const auto rowVisible = [&](const EditorObject& object, bool environment)
    {
        if ((!environment && !showObjects_) || (environment && !showEnvironment_))
        {
            return false;
        }
        return MatchesTypeFilter(object, typeFilter) && MatchesSearch(object, lowerNeedle);
    };

    const EditorObjectId primarySelection = selection.Primary();
    EditorObject* selectedObject = nullptr;
    bool selectedEnvironment = false;
    if (primarySelection.value != 0)
    {
        for (EditorObject& obj : document.Objects())
        {
            if (obj.id.value == primarySelection.value)
            {
                selectedObject = &obj;
                break;
            }
        }
        if (!selectedObject)
        {
            for (EditorObject& env : document.Environment())
            {
                if (env.id.value == primarySelection.value)
                {
                    selectedObject = &env;
                    selectedEnvironment = true;
                    break;
                }
            }
        }
    }

    const bool selectedExists = selectedObject != nullptr;
    const bool selectedVisible = selectedObject && rowVisible(*selectedObject, selectedEnvironment);
    const bool forcePrimaryVisible = trackSelection_ && selectedExists;
    bool scrollToPrimary = forcePrimaryVisible &&
        lastTrackedPrimary_.value != primarySelection.value;
    // Set while drawing the primary row if it turned out to already be on screen. Selecting a row
    // by clicking it in this very list would otherwise recentre the list under the cursor, which
    // moves the next row the user was about to click. Tracking should only pull the view when the
    // selection came from somewhere else -- the viewport -- and landed off screen.
    bool primaryRowOnScreen = false;
    if (trackSelection_)
    {
        lastTrackedPrimary_ = primarySelection;
    }
    else
    {
        lastTrackedPrimary_ = {};
    }

    if (forcePrimaryVisible)
    {
        const OutlinerGroup selGroup = (assetErrors.count(selectedObject->id.value) != 0)
            ? OutlinerGroup::BadAssets : GroupForObject(*selectedObject);
        switch (selGroup)
        {
        case OutlinerGroup::BadAssets:   badAssetsGroupOpen_ = true; break;
        case OutlinerGroup::Meshes:      meshesGroupOpen_ = true; break;
        case OutlinerGroup::Lights:      lightsGroupOpen_ = true; break;
        case OutlinerGroup::Cameras:     camerasGroupOpen_ = true; break;
        case OutlinerGroup::Environment: environmentGroupOpen_ = true; break;
        case OutlinerGroup::PostProcess: postProcessGroupOpen_ = true; break;
        case OutlinerGroup::Jobs:        jobsGroupOpen_ = true; break;
        case OutlinerGroup::Other:       otherGroupOpen_ = true; break;
        }
        // A race mark is listed under its course and gate: open the way to it.
        if (const int gate = SetRaceKeyCommand::DocumentGate(*selectedObject); gate > 0)
        {
            const std::string course = SetRaceKeyCommand::DocumentTrack(*selectedObject);
            raceGroupOpen_ = true;
            raceNodeOpen_[course] = true;
            raceNodeOpen_[course + "#" + std::to_string(gate)] = true;
        }
    }

    const int totalRows = static_cast<int>(document.Objects().size() + document.Environment().size());
    std::vector<OutlinerRowRef>& badAssets = scratchBadAssets_;
    std::vector<OutlinerRowRef>& meshes = scratchMeshes_;
    // Keyed by name and therefore drawn in alphabetical order, which is the order somebody
    // scanning for a group expects. std::map also guarantees the references handed to
    // drawGroup stay valid while it iterates.
    std::map<std::string, std::vector<OutlinerRowRef>>& namedGroups = scratchNamedGroups_;
    std::vector<OutlinerRowRef>& lights = scratchLights_;
    std::vector<OutlinerRowRef>& cameras = scratchCameras_;
    std::vector<OutlinerRowRef>& environmentRows = scratchEnvironment_;
    std::vector<OutlinerRowRef>& postProcessRows = scratchPostProcess_;
    std::vector<OutlinerRowRef>& other = scratchOther_;
    std::vector<OutlinerRowRef>& jobs = scratchJobs_;
    std::map<std::string, std::map<int, std::vector<OutlinerRowRef>>>& race = scratchRace_;

    // Rebuild the filtered row buckets only when something they depend on changed.
    // Snapshotting the vectors' storage (data + size) makes stale EditorObject*
    // impossible across add/remove/realloc; the content version catches in-place
    // rename/enable edits; the rest are the filter inputs. Steady-state frames skip
    // the whole O(N) filter scan and the sort below.
    const void* objectsData = static_cast<const void*>(document.Objects().data());
    const void* environmentData = static_cast<const void*>(document.Environment().data());
    const std::uint64_t contentVersion = document.ContentVersion();
    const bool bucketsDirty = !bucketCacheValid_ ||
        cacheContentVersion_ != contentVersion ||
        cacheObjectsData_ != objectsData ||
        cacheObjectsSize_ != document.Objects().size() ||
        cacheEnvironmentData_ != environmentData ||
        cacheEnvironmentSize_ != document.Environment().size() ||
        cacheTypeFilterIndex_ != typeFilterIndex_ ||
        cacheShowObjects_ != showObjects_ ||
        cacheShowEnvironment_ != showEnvironment_ ||
        cacheTrackSelection_ != trackSelection_ ||
        cacheTrackedPrimary_.value != (forcePrimaryVisible ? primarySelection.value : 0) ||
        cacheSearch_ != searchBuffer_;

    if (bucketsDirty)
    {
        badAssets.clear();
        meshes.clear();
        namedGroups.clear();
        lights.clear();
        cameras.clear();
        environmentRows.clear();
        postProcessRows.clear();
        other.clear();
        jobs.clear();
        race.clear();
        const auto addVisibleRow = [&](EditorObject& object, bool environment)
        {
            std::vector<OutlinerRowRef>* group = nullptr;
            // J: an object with a missing asset goes to Bad Assets regardless of its normal group.
            const OutlinerGroup dest = (!environment && assetErrors.count(object.id.value) != 0)
                ? OutlinerGroup::BadAssets : GroupForObject(object);
            // A race mark: under its course and gate, whatever group it is in.
            if (!environment && dest != OutlinerGroup::BadAssets)
            {
                if (const int gate = SetRaceKeyCommand::DocumentGate(object); gate > 0)
                {
                    race[SetRaceKeyCommand::DocumentTrack(object)][gate].push_back(OutlinerRowRef{ &object, false });
                    return;
                }
            }
            switch (dest)
            {
            case OutlinerGroup::BadAssets:   group = &badAssets; break;
            case OutlinerGroup::Meshes:      group = &meshes; break;
            case OutlinerGroup::Lights:      group = &lights; break;
            case OutlinerGroup::Cameras:     group = &cameras; break;
            case OutlinerGroup::Environment: group = &environmentRows; break;
            case OutlinerGroup::PostProcess: group = &postProcessRows; break;
            case OutlinerGroup::Jobs:        group = &jobs; break;
            case OutlinerGroup::Other:       group = &other; break;
            }
            // A NAMED GROUP OVERRIDES THE MESHES AND THE LIGHTS BUCKETS, and only those. The
            // other buckets answer "what kind of thing is this", which a designer's grouping
            // does not change. Placed geometry was the first bucket big enough to need
            // dividing -- 600 rows of "Meshes" is the problem groups exist to solve -- and a
            // lamp is two of them: its bulb (a mesh) and its light. The owner (2026-10-21)
            // wants a level's lamps in their own category, bulb and light together, rather
            // than a hundred lights among the rest; a light without a group stays in Lights.
            const bool groupable = (group == &meshes && !environment) || group == &lights;
            if (groupable && object.properties.is_object())
            {
                const auto it = object.properties.find("group");
                if (it != object.properties.end() && it->is_string() &&
                    !it->get<std::string>().empty())
                {
                    namedGroups[it->get<std::string>()].push_back(
                        OutlinerRowRef{ &object, environment });
                    return;
                }
            }
            if (group)
            {
                group->push_back(OutlinerRowRef{ &object, environment });
            }
        };

        for (EditorObject& obj : document.Objects())
        {
            if (rowVisible(obj, false) ||
                (forcePrimaryVisible && obj.id.value == primarySelection.value))
            {
                addVisibleRow(obj, false);
            }
        }
        for (EditorObject& env : document.Environment())
        {
            if (rowVisible(env, true) ||
                (forcePrimaryVisible && env.id.value == primarySelection.value))
            {
                addVisibleRow(env, true);
            }
        }

        bucketCacheValid_ = true;
        cacheContentVersion_ = contentVersion;
        cacheObjectsData_ = objectsData;
        cacheObjectsSize_ = document.Objects().size();
        cacheEnvironmentData_ = environmentData;
        cacheEnvironmentSize_ = document.Environment().size();
        cacheTypeFilterIndex_ = typeFilterIndex_;
        cacheShowObjects_ = showObjects_;
        cacheShowEnvironment_ = showEnvironment_;
        cacheTrackSelection_ = trackSelection_;
        cacheTrackedPrimary_ = forcePrimaryVisible ? primarySelection : EditorObjectId{};
        cacheSearch_ = searchBuffer_;
    }

    const std::string selectedName = selectedObject ? selectedObject->name : std::string{};

    std::size_t groupedRows = 0;
    for (const auto& entry : namedGroups)
    {
        groupedRows += entry.second.size();
    }
    for (const auto& course : race)
    {
        for (const auto& gate : course.second) { groupedRows += gate.second.size(); }
    }
    const int visibleRows = static_cast<int>(
        groupedRows +
        meshes.size() +
        lights.size() +
        cameras.size() +
        environmentRows.size() +
        postProcessRows.size() +
        jobs.size() +
        other.size());
    ImGui::Text("Showing %d of %d rows", visibleRows, totalRows);
    if (selectedExists)
    {
        if (selection.Size() > 1)
        {
            ImGui::TextDisabled("Selected: %zu objects | Primary: %s",
                selection.Size(), selectedName.c_str());
        }
        else
        {
            ImGui::TextDisabled("Selected: %s", selectedName.c_str());
        }
    }

    const float footerHeight = ImGui::GetTextLineHeightWithSpacing() * 2.0f;
    const ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
        ImGuiTableFlags_Sortable;
    if (ImGui::BeginTable("##outliner", 4, flags, ImVec2(0.0f, -footerHeight)))
    {
        // R25: the table's body is OutlinerTable's (Draw's locals and the panel's members by reference).
        OutlinerTable table(*this, document, selection, action, primarySelection, scrollToPrimary, primaryRowOnScreen,
            totalRows, visibleRows, bucketsDirty, badAssets, meshes, namedGroups, lights, cameras, environmentRows,
            postProcessRows, other, jobs, race);
        table.SetupAndSort();
        table.BuildDisplayedOrder();
        table.EmptyMessage();
        table.Rows();
        ImGui::EndTable();
    }

    if (primarySelection.value != 0 && selectedExists && !selectedVisible && !trackSelection_)
    {
        ImGui::TextDisabled("Selected ID %llu is hidden by the current filters.",
            static_cast<unsigned long long>(primarySelection.value));
    }
    else if (primarySelection.value != 0 && !selectedExists)
    {
        ImGui::TextDisabled("Selected ID %llu is not in the document.",
            static_cast<unsigned long long>(primarySelection.value));
    }

    ImGui::End();
    return action;
}

// R25: Draw's search box and filters (the panel's members), as they were there.
void SceneOutlinerPanel::DrawFilters()
{
    if (typeFilterIndex_ < 0 || typeFilterIndex_ >= IM_ARRAYSIZE(kTypeFilters))
    {
        typeFilterIndex_ = 0;
    }

    DrawSearchInputWithClear("##outlinerSearch", "Search name, type, id, or asset...", searchBuffer_,
        sizeof(searchBuffer_));

    ImGui::Checkbox("Objects", &showObjects_);
    ImGui::SameLine();
    ImGui::Checkbox("Environment", &showEnvironment_);
    ImGui::Checkbox("Track in Outliner", &trackSelection_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Keep the primary selection visible and centered in the outliner.");
    }
    ImGui::TextUnformatted("Type");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##outlinerTypeFilter", kTypeFilters[typeFilterIndex_].label))
    {
        for (int i = 0; i < IM_ARRAYSIZE(kTypeFilters); ++i)
        {
            const bool selected = (typeFilterIndex_ == i);
            if (ImGui::Selectable(kTypeFilters[i].label, selected))
            {
                typeFilterIndex_ = i;
            }
            if (selected)
            {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
}

// R25: the table's part: the columns, and the sort when the buckets or the sort spec changed, as it was there.
void SceneOutlinerPanel::OutlinerTable::SetupAndSort()
{
    ImGui::TableSetupColumn("Name",
        ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort,
        0.0f,
        OutlinerColumn_Name);
    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 110.0f, OutlinerColumn_Type);
    ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 48.0f, OutlinerColumn_Id);
    ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 28.0f, OutlinerColumn_Enabled);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();

    // Re-sort only when the buckets were rebuilt this frame or the user changed
    // the sort column/direction (ImGui flags that via SpecsDirty). Otherwise the
    // member buckets keep their prior sorted order.
    ImGuiTableSortSpecs* sortSpecs = ImGui::TableGetSortSpecs();
    if (bucketsDirty || (sortSpecs && sortSpecs->SpecsDirty))
    {
        SortRows(badAssets, sortSpecs);
        SortRows(meshes, sortSpecs);
        for (auto& entry : namedGroups)
        {
            SortRows(entry.second, sortSpecs);
        }
        SortRows(lights, sortSpecs);
        SortRows(cameras, sortSpecs);
        SortRows(environmentRows, sortSpecs);
        SortRows(postProcessRows, sortSpecs);
        SortRows(jobs, sortSpecs);
        SortRows(other, sortSpecs);
        if (sortSpecs)
        {
            sortSpecs->SpecsDirty = false;
        }
    }
}

// R25: the table's part: the rows in the order they are drawn: what the up/down keys walk, as it was there.
void SceneOutlinerPanel::OutlinerTable::BuildDisplayedOrder()
{
    displayedOrder.clear();
    displayedOrder.reserve(static_cast<std::size_t>(visibleRows));
    appendDisplayedRows(badAssets, badAssetsGroupOpen_);
    // In the SAME order they are drawn below, because this list is what the up/down
    // keys walk: a keyboard order that disagrees with the screen order is a cursor that
    // jumps.
    if (raceGroupOpen_)
    {
        for (const auto& course : race)
        {
            if (!raceNodeOpen_[course.first]) { continue; }
            for (const auto& gate : course.second)
            {
                appendDisplayedRows(gate.second, raceNodeOpen_[course.first + "#" + std::to_string(gate.first)]);
            }
        }
    }
    for (const auto& entry : namedGroups)
    {
        appendDisplayedRows(entry.second, namedGroupOpen_[entry.first]);
    }
    appendDisplayedRows(meshes, meshesGroupOpen_);
    appendDisplayedRows(lights, lightsGroupOpen_);
    appendDisplayedRows(cameras, camerasGroupOpen_);
    appendDisplayedRows(environmentRows, environmentGroupOpen_);
    appendDisplayedRows(postProcessRows, postProcessGroupOpen_);
    appendDisplayedRows(jobs, jobsGroupOpen_);
    appendDisplayedRows(other, otherGroupOpen_);
}

// R25: the table's part: the line shown when no row matches, as it was there.
void SceneOutlinerPanel::OutlinerTable::EmptyMessage()
{
    if (visibleRows == 0)
    {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled(totalRows == 0 ? "No rows in document." : "No rows match current filters.");
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
    }
}

// R25: the table's part: the groups and their rows, the race tracks among them, as it was there.
void SceneOutlinerPanel::OutlinerTable::Rows()
{
    drawGroup("##badAssetsGroup", "Bad Assets", badAssets, badAssetsGroupOpen_);

    // RACE TRACKS (owner, 2026-11-13: "make the tracks entities in the editor"): every course, its gates in the order
    // they are run, each gate's two marks. Clicking a course selects all its marks, a gate its two -- the Inspector then
    // shows the course's or the gate's own section and the viewport gizmo moves the gate as one (EditorRaceTracks.h).
    if (!race.empty())
    {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemOpen(raceGroupOpen_, ImGuiCond_Always);
        const ImGuiTreeNodeFlags headerFlags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_LabelSpanAllColumns |
            ImGuiTreeNodeFlags_FramePadding | ImGuiTreeNodeFlags_NoTreePushOnOpen;
        const bool raceOpen = ImGui::TreeNodeEx("##raceTracksGroup", headerFlags, "Race Tracks (%zu)", race.size());
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("The level's race courses: their marks are the meshes with a race gate number.\n"
                              "Click a course to select every mark of it, a gate to select its two marks: the Inspector\n"
                              "shows the course or the gate, and the gizmo moves, turns (Rotate) and widens (Scale) a gate.");
        }
        if (ImGui::IsItemToggledOpen()) { raceGroupOpen_ = raceOpen; }
        if (raceOpen)
        {
            const ImGuiTreeNodeFlags nodeFlags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_OpenOnArrow |
                ImGuiTreeNodeFlags_OpenOnDoubleClick;
            const std::vector<editorrace::Track> courses = editorrace::Collect(document);
            const auto selectionIs = [&](const std::vector<EditorObjectId>& ids)
            {
                if (ids.empty() || ids.size() != selection.Size()) { return false; }
                for (const EditorObjectId id : ids)
                {
                    if (!selection.Contains(id)) { return false; }
                }
                return true;
            };
            const auto selectIds = [&](const std::vector<EditorObjectId>& ids)
            {
                if (ids.empty()) { return; }
                if (ImGui::GetIO().KeyCtrl)
                {
                    for (const EditorObjectId id : ids) { selection.Add(id); }
                }
                else
                {
                    selection.SetOrdered(ids, ids.front());
                }
                rangeAnchor_ = ids.front();
            };
            for (const auto& course : race)
            {
                const std::string& courseName = course.first;
                std::vector<EditorObjectId> courseMarks;
                float courseLength = 0.0f;
                std::size_t courseGates = 0;
                for (const editorrace::Track& track : courses)
                {
                    if (track.name != courseName) { continue; }
                    courseMarks = editorrace::TrackMarks(track);
                    courseLength = editorrace::TrackLength(document, track);
                    courseGates = track.gates.size();
                }
                bool& courseOpen = raceNodeOpen_[courseName];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(("race:" + courseName).c_str());
                ImGui::SetNextItemOpen(courseOpen, ImGuiCond_Always);
                const std::string display = game::TrackDisplayName(courseName);
                const bool courseNodeOpen = ImGui::TreeNodeEx("##course",
                    nodeFlags | (selectionIs(courseMarks) ? ImGuiTreeNodeFlags_Selected : 0), "%s", display.c_str());
                if (ImGui::IsItemToggledOpen()) { courseOpen = courseNodeOpen; }
                else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) { selectIds(courseMarks); }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Course '%s': %zu gates, %.0f m through their middles.\nClick: select all its marks.",
                        display.c_str(), courseGates, courseLength);
                }
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%zu gates", courseGates);
                if (courseNodeOpen)
                {
                    for (const auto& gate : course.second)
                    {
                        std::vector<EditorObjectId> gateMarks;
                        for (const editorrace::Track& track : courses)
                        {
                            if (track.name != courseName) { continue; }
                            for (const editorrace::Gate& g : track.gates)
                            {
                                if (g.number == gate.first) { gateMarks = g.marks; }
                            }
                        }
                        bool& gateOpen = raceNodeOpen_[courseName + "#" + std::to_string(gate.first)];
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::PushID(gate.first);
                        ImGui::SetNextItemOpen(gateOpen, ImGuiCond_Always);
                        const bool odd = gateMarks.size() != 2;
                        if (odd) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.3f, 1.0f)); }
                        const bool gateNodeOpen = ImGui::TreeNodeEx("##gate",
                            nodeFlags | (selectionIs(gateMarks) ? ImGuiTreeNodeFlags_Selected : 0),
                            gate.first == 1 ? "Gate %d (start)" : "Gate %d", gate.first);
                        if (odd) { ImGui::PopStyleColor(); }
                        if (ImGui::IsItemToggledOpen()) { gateOpen = gateNodeOpen; }
                        else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) { selectIds(gateMarks); }
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetTooltip(odd ? "Gate %d has %zu marks: a gate is two, so the race leaves it out."
                                                  : "Gate %d. Click: select its two marks -- the gizmo then moves, turns (Rotate) and widens (Scale) it.",
                                gate.first, gateMarks.size());
                        }
                        ImGui::TableNextColumn();
                        const EditorObject* markA = gateMarks.size() == 2 ? document.Find(gateMarks[0]) : nullptr;
                        const EditorObject* markB = gateMarks.size() == 2 ? document.Find(gateMarks[1]) : nullptr;
                        if (markA && markB)
                        {
                            ImGui::TextDisabled("%.1f m wide", editorrace::FrameOf(markA->transform, markB->transform).width);
                        }
                        else
                        {
                            ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.3f, 1.0f), "%zu marks", gateMarks.size());
                        }
                        if (gateNodeOpen)
                        {
                            for (const OutlinerRowRef& row : gate.second) { drawRow(row); }
                            ImGui::TreePop();
                        }
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }
        }
    }

    // The designer's own groups first: they are the folders somebody made on purpose,
    // and "Meshes" below them is what is left over.
    for (auto& entry : namedGroups)
    {
        const auto openIt = namedGroupOpen_.find(entry.first);
        if (openIt == namedGroupOpen_.end())
        {
            namedGroupOpen_[entry.first] = true;
        }
        drawGroup(entry.first.c_str(), entry.first.c_str(), entry.second,
            namedGroupOpen_[entry.first],
            "A group somebody put these in. Its name works as a filter everywhere -- in "
            "the search box above and in a typed phrase.");
    }
    drawGroup("##meshesGroup", "Meshes",
        meshes, meshesGroupOpen_,
        namedGroups.empty() ? "Placed geometry."
                            : "Placed geometry that is not in any group.");
    drawGroup("##lightsGroup", "Lights", lights, lightsGroupOpen_,
        "The directional light plus every placed point and spot light.");
    drawGroup("##camerasGroup", "Cameras", cameras, camerasGroupOpen_);
    drawGroup("##environmentGroup", "Environment", environmentRows, environmentGroupOpen_,
        "Things that exist in the world and have a place in it: the sky, the ocean, the wind.");
    drawGroup("##postProcessGroup", "Post Process", postProcessRows, postProcessGroupOpen_,
        "Level-wide look settings, applied to the whole frame rather than placed anywhere: "
        "camera exposure, the display transform, ambient occlusion. One of each per level, "
        "always in effect. Saved with the level like any other object."); // P6B+
    drawGroup("##jobsGroup", "Jobs", jobs, jobsGroupOpen_,
        "What the player is paid for: a race, a time trial. Taken at a job board in Play; Create > Job adds one.");
    drawGroup("##otherGroup", "Other", other, otherGroupOpen_);
}

// R25: Draw's lambda `appendDisplayedRows`, as it was there.
void SceneOutlinerPanel::OutlinerTable::appendDisplayedRows(const std::vector<OutlinerRowRef>& rows, bool groupOpen)
{
    if (!groupOpen)
    {
        return;
    }
    for (const OutlinerRowRef& row : rows)
    {
        if (row.object)
        {
            displayedOrder.push_back(row.object->id);
        }
    }
}

// R25: Draw's lambda `selectRow`, as it was there.
void SceneOutlinerPanel::OutlinerTable::selectRow(EditorObjectId id)
{
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyShift)
    {
        EditorObjectId anchor = rangeAnchor_.value != 0 ? rangeAnchor_ : selection.Primary();
        const auto anchorIt = std::find_if(displayedOrder.begin(), displayedOrder.end(),
            [anchor](EditorObjectId item) { return item.value == anchor.value; });
        const auto clickedIt = std::find_if(displayedOrder.begin(), displayedOrder.end(),
            [id](EditorObjectId item) { return item.value == id.value; });
        if (anchorIt != displayedOrder.end() && clickedIt != displayedOrder.end())
        {
            auto first = anchorIt < clickedIt ? anchorIt : clickedIt;
            auto last = anchorIt < clickedIt ? clickedIt : anchorIt;
            std::vector<EditorObjectId> range(first, last + 1);
            selection.SetOrdered(std::move(range), id);
            return;
        }
    }

    rangeAnchor_ = id;
    if (io.KeyCtrl)
    {
        selection.Toggle(id);
    }
    else
    {
        selection.Replace(id);
    }
}

// R25: Draw's lambda `drawRow`, as it was there.
void SceneOutlinerPanel::OutlinerTable::drawRow(const OutlinerRowRef& row)
{
    EditorObject* obj = row.object;
    if (!obj)
    {
        return;
    }

    // Lock data rows to one exact height. Table cell padding otherwise gets added on top
    // of framed controls (the checkbox), while text-only rows only honor the minimum.
    // That made Ocean taller than Skybox/Wind and invalidated the clipper's uniform-height
    // assumption. Capture zero Y padding for this row and position each item explicitly.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float rowHeight = ImGui::GetFrameHeight() + style.CellPadding.y * 2.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(style.CellPadding.x, 0.0f));
    ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
    ImGui::PopStyleVar();
    PushEditorObjectId(obj->id);

    ImGui::TableNextColumn();
    const bool isSelected = selection.Contains(obj->id);
    const bool renaming =
        !row.environment && renamingObject_.value == obj->id.value;
    if (renaming)
    {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + style.CellPadding.y);
        if (renameFocusRequested_)
        {
            ImGui::SetKeyboardFocusHere();
            renameFocusRequested_ = false;
        }

        ImGui::SetNextItemWidth(-1.0f);
        const bool submitted = ImGui::InputText(
            "##rename",
            renameBuffer_,
            sizeof(renameBuffer_),
            ImGuiInputTextFlags_EnterReturnsTrue |
                ImGuiInputTextFlags_AutoSelectAll);
        const bool cancelRename = ImGui::IsKeyPressed(ImGuiKey_Escape);
        const bool finishRename = submitted || ImGui::IsItemDeactivated();
        if (cancelRename)
        {
            renamingObject_ = EditorObjectId{};
        }
        else if (finishRename)
        {
            if (std::string(renameBuffer_) != obj->name)
            {
                action.type = OutlinerAction::Type::RenameObject;
                action.target = obj->id;
                action.nameValue = renameBuffer_;
            }
            renamingObject_ = EditorObjectId{};
        }
    }
    else
    {
        // AllowOverlap so the "On" checkbox in a later column stays
        // clickable instead of being covered by this row-spanning item.
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
        if (ImGui::Selectable(obj->name.c_str(), isSelected,
                ImGuiSelectableFlags_SpanAllColumns |
                    ImGuiSelectableFlags_AllowOverlap |
                    ImGuiSelectableFlags_NoPadWithHalfSpacing,
                ImVec2(0.0f, rowHeight)))
        {
            selectRow(obj->id);
        }
        ImGui::PopStyleVar();
        if (obj->id.value == primarySelection.value)
        {
            // The clipper is told to draw this row even when it is far off screen (see
            // IncludeItemByIndex), so "drawn" does not mean "visible" -- ask ImGui whether
            // the item actually intersects the clip rect.
            primaryRowOnScreen = ImGui::IsItemVisible();
        }

        if (ImGui::BeginPopupContextItem())
        {
            if (!selection.Contains(obj->id))
            {
                selection.Replace(obj->id);
                rangeAnchor_ = obj->id;
            }

            bool hasAction = false;
            if (!row.environment)
            {
                if (ImGui::MenuItem("Rename"))
                {
                    std::snprintf(renameBuffer_, sizeof(renameBuffer_), "%s", obj->name.c_str());
                    renamingObject_ = obj->id;
                    renameFocusRequested_ = true;
                }
                hasAction = true;
            }
            if (SupportsDuplicate(*obj, row.environment))
            {
                if (ImGui::MenuItem("Duplicate"))
                {
                    action.type = OutlinerAction::Type::DuplicateObject;
                    action.target = obj->id;
                }
                hasAction = true;
            }
            if (SupportsFrameSelection(*obj, row.environment))
            {
                if (ImGui::MenuItem("Frame Selected"))
                {
                    action.type = OutlinerAction::Type::FrameSelection;
                    action.target = obj->id;
                }
                hasAction = true;
            }
            // Grouping acts on the SELECTION, not on the row that was right-clicked,
            // because "put these in a folder" is a thing said about several objects.
            // The row still matters: right-clicking outside the selection selects it
            // first, the way every other entry here behaves.
            if (!row.environment && IsMeshType(obj->type))
            {
                if (ImGui::BeginMenu("Group"))
                {
                    // Existing groups first: joining one is commoner than inventing
                    // one, and typing a name that differs by a character makes a
                    // second folder that looks like a typo because it is.
                    for (const auto& entry : namedGroups)
                    {
                        if (ImGui::MenuItem(entry.first.c_str()))
                        {
                            action.type = OutlinerAction::Type::GroupSelection;
                            action.target = obj->id;
                            action.nameValue = entry.first;
                        }
                    }
                    if (!namedGroups.empty())
                    {
                        ImGui::Separator();
                    }
                    ImGui::SetNextItemWidth(160.0f);
                    const bool entered = ImGui::InputTextWithHint("##newGroup",
                        "new group name", groupNameBuffer_, sizeof(groupNameBuffer_),
                        ImGuiInputTextFlags_EnterReturnsTrue);
                    if (entered && groupNameBuffer_[0] != '\0')
                    {
                        action.type = OutlinerAction::Type::GroupSelection;
                        action.target = obj->id;
                        action.nameValue = groupNameBuffer_;
                        groupNameBuffer_[0] = '\0';
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::Separator();
                    // An EMPTY name is how you leave a group, said in one place
                    // rather than as a second verb somewhere else.
                    if (ImGui::MenuItem("Remove from group"))
                    {
                        action.type = OutlinerAction::Type::GroupSelection;
                        action.target = obj->id;
                        action.nameValue.clear();
                    }
                    ImGui::EndMenu();
                }
                hasAction = true;
            }

            const bool supportsEnable =
                row.environment ? SupportsEnvironmentEnable(*obj) : true;
            if (supportsEnable || !row.environment)
            {
                if (hasAction)
                {
                    ImGui::Separator();
                }
                const bool enabled = RowEnabledValue(*obj, row.environment);
                if (ImGui::MenuItem(enabled ? "Disable" : "Enable"))
                {
                    action.type = row.environment ?
                        OutlinerAction::Type::SetEnvEnabled :
                        OutlinerAction::Type::SetEnabled;
                    action.target = obj->id;
                    action.enabledValue = !enabled;
                }
                hasAction = true;
            }

            if (!row.environment || SupportsDuplicate(*obj, true))
            {
                if (ImGui::MenuItem("Delete"))
                {
                    action.type = OutlinerAction::Type::DeleteObject;
                    action.target = obj->id;
                }
                hasAction = true;
            }

            if (!hasAction)
            {
                ImGui::TextDisabled("No available actions.");
            }
            ImGui::EndPopup();
        }
    }

    ImGui::TableNextColumn();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
        (rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::TextUnformatted(obj->type.c_str());

    ImGui::TableNextColumn();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
        (rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::Text("%llu", static_cast<unsigned long long>(obj->id.value));

    ImGui::TableNextColumn();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + style.CellPadding.y);
    if (row.environment)
    {
        if (SupportsEnvironmentEnable(*obj))
        {
            bool enabled = jsonfield::Value(obj->properties, "enabled", true);
            if (ImGui::Checkbox("##enabled", &enabled))
            {
                if (action.type == OutlinerAction::Type::None)
                {
                    action.type = OutlinerAction::Type::SetEnvEnabled;
                    action.target = obj->id;
                    action.enabledValue = enabled;
                }
            }
        }
    }
    else
    {
        bool enabled = obj->enabled;
        if (ImGui::Checkbox("##enabled", &enabled))
        {
            if (action.type == OutlinerAction::Type::None)
            {
                action.type = OutlinerAction::Type::SetEnabled;
                action.target = obj->id;
                action.enabledValue = enabled;
            }
        }
    }

    if (scrollToPrimary && obj->id.value == primarySelection.value)
    {
        if (!primaryRowOnScreen)
        {
            ImGui::SetScrollHereY(0.5f);
        }
        scrollToPrimary = false;
    }

    ImGui::PopID();
}

// R25: Draw's lambda `drawGroup`, as it was there.
void SceneOutlinerPanel::OutlinerTable::drawGroup(const char* id,
    const char* label,
    const std::vector<OutlinerRowRef>& rows,
    bool& groupOpen,
    const char* tooltip)
{
    if (rows.empty())
    {
        return;
    }

    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::SetNextItemOpen(groupOpen, ImGuiCond_Always);
    // AllowOverlap so the category's "On" box below stays clickable over this row-spanning node.
    const ImGuiTreeNodeFlags groupFlags =
        ImGuiTreeNodeFlags_SpanAllColumns |
        ImGuiTreeNodeFlags_LabelSpanAllColumns |
        ImGuiTreeNodeFlags_FramePadding |
        ImGuiTreeNodeFlags_NoTreePushOnOpen |
        ImGuiTreeNodeFlags_AllowOverlap;

    // TRUNCATED TO THE NAME COLUMN, with the full text on hover. The label is
    // allowed to span the row, which is right for a heading, but a name long
    // enough to reach the ID column stops reading as one -- it reads as text that
    // escaped its cell. Measured rather than cut at a fixed character count,
    // because the column is resizable and the font is not monospaced.
    char shown[128];
    std::snprintf(shown, sizeof(shown), "%s (%zu)", label, rows.size());
    const float room = ImGui::GetContentRegionAvail().x -
        ImGui::GetTreeNodeToLabelSpacing();
    if (ImGui::CalcTextSize(shown).x > room && room > 0.0f)
    {
        std::string fitted(shown);
        while (!fitted.empty() &&
            ImGui::CalcTextSize((fitted + "...").c_str()).x > room)
        {
            fitted.pop_back();
        }
        std::snprintf(shown, sizeof(shown), "%s...", fitted.c_str());
    }
    const bool openNow = ImGui::TreeNodeEx(id, groupFlags, "%s", shown);
    if (ImGui::IsItemHovered())
    {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        // THE FULL NAME FIRST, ALWAYS -- which is what the label above promises by
        // cutting itself to the column, and what this code stopped doing the moment
        // a group was given an explanation: the name was dropped for it. Three
        // folders whose names were all elided to "Rock..." then showed one identical
        // sentence, so the hover said nothing about which one was under the pointer.
        ImGui::Text("%s -- %zu rows", label, rows.size());
        if (tooltip != nullptr)
        {
            ImGui::Separator();
            ImGui::TextUnformatted(tooltip);
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (ImGui::IsItemToggledOpen())
    {
        groupOpen = openNow;
    }

    // THE CATEGORY'S OWN "On" (owner, 2026-10-22: "над категорией можно было делать enable/disable"):
    // checked when every row is on, empty when every row is off, the mixed mark otherwise, and one click
    // sets them all -- a mix turns everything on -- through the rows' own setEnabled, as one undo entry.
    // It acts on the rows the category shows, so a search narrows it with the list. Only where EVERY row
    // can be switched: a box over Environment that moved only the ocean would say the sky was off.
    bool anyOn = false;
    bool anyOff = false;
    bool allSwitchable = true;
    for (const OutlinerRowRef& row : rows)
    {
        if (!row.object) { continue; }
        if (row.environment && !SupportsEnvironmentEnable(*row.object))
        {
            allSwitchable = false;
            break;
        }
        if (RowEnabledValue(*row.object, row.environment)) { anyOn = true; } else { anyOff = true; }
    }
    if (allSwitchable && (anyOn || anyOff))
    {
        ImGui::TableSetColumnIndex(OutlinerColumn_Enabled - 1); // the ids count from Name = 1
        ImGui::PushID(id);
        bool allOn = anyOn && !anyOff;
        ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, anyOn && anyOff);
        const bool clicked = ImGui::Checkbox("##groupEnabled", &allOn);
        ImGui::PopItemFlag();
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s all %zu rows of %s (one undo step)", allOn ? "Disable" : "Enable",
                rows.size(), label);
        }
        if (clicked && action.type == OutlinerAction::Type::None)
        {
            action.type = OutlinerAction::Type::SetGroupEnabled;
            action.enabledValue = allOn;
            action.targets.clear();
            action.targets.reserve(rows.size());
            for (const OutlinerRowRef& row : rows)
            {
                if (row.object) { action.targets.push_back(row.object->id); }
            }
        }
        ImGui::PopID();
    }
    if (!openNow)
    {
        return;
    }

    // Only emit the rows actually scrolled into view. Group headers stay
    // unclipped (there are at most five), and each open group clips its
    // own uniform-height data rows independently.
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    // An in-progress rename must keep being submitted even if it scrolls
    // out of view, or its text field loses focus and the edit is dropped.
    if (renamingObject_.value != 0)
    {
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            const OutlinerRowRef& row = rows[i];
            if (row.object && !row.environment &&
                row.object->id.value == renamingObject_.value)
            {
                clipper.IncludeItemByIndex(static_cast<int>(i));
                break;
            }
        }
    }
    if (scrollToPrimary)
    {
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            const OutlinerRowRef& row = rows[i];
            if (row.object && row.object->id.value == primarySelection.value)
            {
                clipper.IncludeItemByIndex(static_cast<int>(i));
                break;
            }
        }
    }
    while (clipper.Step())
    {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            drawRow(rows[static_cast<std::size_t>(i)]);
        }
    }
}

#endif // WITH_EDITOR
