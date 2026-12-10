#pragma once
#if WITH_EDITOR

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "editor/EditorSelection.h"
#include "editor/scene/EditorSceneDocument.h"

struct ImGuiTableSortSpecs;

// A delete request raised by the outliner; the editor turns it into a command.
struct OutlinerAction
{
    enum class Type
    {
        None,
        DeleteObject,
        DuplicateObject,
        FrameSelection,
        RenameObject,
        SetEnabled,
        SetEnvEnabled,
        // Put the selection into a named group, or take it out of one with an empty name.
        // The outliner DISPLAYS groups as folders and the command bar can assign them by
        // phrase; without this the only way to make one by hand was to type a sentence,
        // which is a strange thing to require of somebody already looking at the list.
        GroupSelection,
        // A category's own "On" box: every row of it shown or hidden at once (`targets`, the rows the
        // category holds under the current filters), one undo entry. The selection is not touched.
        SetGroupEnabled
    };
    Type type = Type::None;
    EditorObjectId target;
    bool enabledValue = false; // for SetEnabled / SetEnvEnabled / SetGroupEnabled
    std::string nameValue; // for RenameObject and GroupSelection
    std::vector<EditorObjectId> targets; // for SetGroupEnabled
};

// Lists document and environment entities in a searchable/filterable table.
// Selecting a row writes the editor's selected object; row controls raise
// actions that the editor turns into commands or live environment updates.
class SceneOutlinerPanel
{
public:
    struct PersistentState
    {
        bool meshesGroupOpen = true;
        bool lightsGroupOpen = true;
        bool camerasGroupOpen = true;
        bool environmentGroupOpen = true;
        bool postProcessGroupOpen = true;
        bool otherGroupOpen = true;
        bool trackSelection = true;
    };

    // Draws the panel as its own ImGui window. `open` backs the window's close
    // button (the editor owns it).
    // `assetErrors` (objectId.value -> messages) routes objects with missing assets into a
    // dedicated "Bad Assets" group instead of their normal group (J).
    OutlinerAction Draw(EditorSceneDocument& document, EditorSelection& selection,
        const std::unordered_map<std::uint64_t, std::vector<std::string>>& assetErrors, bool* open);

    PersistentState GetPersistentState() const;
    void SetPersistentState(const PersistentState& state);

private:
    // R25: Draw's parts.
    class OutlinerTable; // its table's body (SceneOutlinerPanel.cpp)
    void DrawFilters();  // its search box and filters
    // One filtered row (a document object or an environment entry). Bucketed into
    // the per-group scratch vectors below during Draw.
    struct OutlinerRowRef
    {
        EditorObject* object = nullptr;
        bool environment = false;
    };

    static void SortRows(std::vector<OutlinerRowRef>& rows,
        const ImGuiTableSortSpecs* sortSpecs);

    char searchBuffer_[256] = {};
    bool showObjects_ = true;
    bool showEnvironment_ = true;
    bool badAssetsGroupOpen_ = true;
    bool meshesGroupOpen_ = true;
    bool lightsGroupOpen_ = true;
    bool camerasGroupOpen_ = true;
    bool environmentGroupOpen_ = true;
    bool postProcessGroupOpen_ = true;
    bool otherGroupOpen_ = true;
    bool jobsGroupOpen_ = true; // J3: the level's jobs (game::kJobType), open by default as Race Tracks is
    bool trackSelection_ = true;
    int typeFilterIndex_ = 0;
    EditorObjectId lastTrackedPrimary_{};
    EditorObjectId rangeAnchor_{};
    EditorObjectId renamingObject_{};
    char renameBuffer_[256] = {};
    // Typed into the Group submenu. Fixed and small on purpose: a group name is a label
    // somebody will read at a glance in the list, not a sentence.
    char groupNameBuffer_[64] = {};
    bool renameFocusRequested_ = false;

    // Per-frame scratch, reused across Draw calls (cleared each frame, capacity
    // retained) so the row buckets and display order don't reallocate every frame.
    std::vector<OutlinerRowRef> scratchBadAssets_;
    std::vector<OutlinerRowRef> scratchMeshes_;
    // Placed geometry that carries a `group` property, bucketed by that name. Rebuilt with
    // the rest; the open/closed flags below outlive it, so collapsing a group and then
    // typing in the search box does not reopen it.
    std::map<std::string, std::vector<OutlinerRowRef>> scratchNamedGroups_;
    std::map<std::string, bool> namedGroupOpen_;
    std::vector<OutlinerRowRef> scratchLights_;
    std::vector<OutlinerRowRef> scratchCameras_;
    std::vector<OutlinerRowRef> scratchEnvironment_;
    std::vector<OutlinerRowRef> scratchPostProcess_;
    std::vector<OutlinerRowRef> scratchOther_;
    std::vector<OutlinerRowRef> scratchJobs_;
    std::vector<EditorObjectId> scratchDisplayedOrder_;
    // Race marks ("raceGate" > 0) are listed under "Race Tracks", by course and gate (EditorRaceTracks.h), not in their
    // named group: a course is a thing of its own, and a gate a pair of its marks. Course name -> gate -> its marks' rows.
    std::map<std::string, std::map<int, std::vector<OutlinerRowRef>>> scratchRace_;
    bool raceGroupOpen_ = true;
    std::map<std::string, bool> raceNodeOpen_; // a course's node by its name, a gate's by "<course>#<number>"

    // Filtered-bucket cache. The buckets hold EditorObject* into the document's
    // vectors, so the key snapshots those vectors' storage identity (data + size)
    // for pointer safety across add/remove/realloc, plus the document content
    // version for in-place field edits (rename/enable) and the filter inputs.
    // Sorting is re-applied only when the buckets change or the user re-sorts.
    bool bucketCacheValid_ = false;
    std::uint64_t cacheContentVersion_ = 0;
    const void* cacheObjectsData_ = nullptr;
    std::size_t cacheObjectsSize_ = 0;
    const void* cacheEnvironmentData_ = nullptr;
    std::size_t cacheEnvironmentSize_ = 0;
    int cacheTypeFilterIndex_ = -1;
    bool cacheShowObjects_ = false;
    bool cacheShowEnvironment_ = false;
    bool cacheTrackSelection_ = false;
    EditorObjectId cacheTrackedPrimary_{};
    std::string cacheSearch_;
};

#endif // WITH_EDITOR
