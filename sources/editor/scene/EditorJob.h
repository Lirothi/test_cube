#pragma once
#if WITH_EDITOR

#include <string>
#include <string_view>
#include <vector>

#include "app/game/Job.h"
#include "editor/scene/EditorSceneDocument.h"

class DebugDrawSystem;
class Scene;

// A job in the editor (docs/gameplay_activities_plan.md J3): a document object with no renderable, as the Player Start.
// Its keys are game::JobKeys' table -- the Inspector's Job section, placeJob and setJob write through it, and Play reads
// the document with the same reader the level file goes through (game::ReadGameKeys).
namespace editorjob
{
    inline constexpr float kMastHeight = 6.0f; // the beacon's mast; the viewport's icon sits on its top

    inline bool IsJob(const EditorObject& object) { return object.type == game::kJobType; }
    // May it carry a key of game::GameObjectKeys (a job board)? A thing that stands in the world -- not one of the
    // document's own marks (a job, a Player Start, a camera start, a zone).
    inline bool TakesGameKeys(const EditorObject& object)
    {
        return !object.type.empty() && object.type != game::kJobType && object.type != "playerStart" && object.type != "freeCameraStart" &&
               object.type != "zone";
    }

    // A new job of `kind` at `at`: named "Race 3" and the like (the level's next number of its kind), paying 100.
    EditorObject BuildObject(const EditorSceneDocument& document, game::JobKind kind, const Math::float3& at);
    // The job as Play will read it, its problems included.
    game::Job Read(const EditorObject& object);

    // One key of the table set on a job's properties (`value` null = the key goes, its default back). "kind" too: the keys
    // the new kind does not take go with it. False with `why` when the key is none of the job's, not one of its kind, or
    // the value does not fit it; `note` says what was clamped or taken away.
    bool SetKey(nlohmann::json& properties, std::string_view key, const nlohmann::json& value, std::string& why, std::string& note);

    // The level's courses by name ("" = the first) and the kinds of its race bots' boats (the fleet), from the document.
    std::vector<std::string> TrackNames(const EditorSceneDocument& document);
    std::vector<std::string> FleetKinds(const EditorSceneDocument& document);
    // The job of that name, or null (what a "requires" names).
    const EditorObject* FindByName(const EditorSceneDocument& document, const std::string& name);
    // The names of the enabled circle and rectangle zones, each once, in the document's order: what a job's from, at and to
    // can name.
    std::vector<std::string> ZoneNames(const EditorSceneDocument& document);
    // J6, J7: what is wrong with a delivery's or a salvage's zone of that name, as Play's game::FindZone would say it
    // ("" = nothing): none, two called so, a spline.
    std::string ZoneProblem(const EditorSceneDocument& document, const std::string& name);
    // J9: what is wrong with a chase's boat of that kind ("" = the fleet's first), as the board would say it ("" = nothing).
    std::string BoatProblem(const EditorSceneDocument& document, const std::string& kind);

    // The beacon, always on screen as the Player Start is: a mast and a flag.
    void Draw(DebugDrawSystem& draw, const EditorObject& object, bool selected);
}

#endif // WITH_EDITOR
