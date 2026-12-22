#pragma once
// The level's jobs (docs/gameplay_activities_plan.md §3.3, step J2): an object of type "job" -- no runtime object, as the
// Player Start -- says what the player is paid for: a race against bots on a course, a time trial alone on it. The board
// (any object with "jobBoard": true) lists them; one is taken at a time (game::JobSystem). What the level gives the game
// to play -- the race course, the jobs, the boards -- is one LevelGameData, read by one function from the level's file
// (PlayWorld::LevelObject) and from the editor's document (EditorController::FindGameData): app/game/JobJson.h.
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "app/game/RaceCourse.h"
#include "app/levels/LevelZone.h"
#include "core/math/Math.h"

namespace game
{
inline constexpr const char* kJobType = "job";          // the level format's object type of a job
inline constexpr const char* kJobBoardKey = "jobBoard"; // on any object: E within kJobBoardReach of it opens the board
inline constexpr float kJobBoardReach = 3.0f;           // m from the board's position to the player's feet
inline constexpr const char* kSleepKey = "sleep";       // J5, on any object (a tent): E within kSleepReach of it -- "Sleep until"
inline constexpr float kSleepReach = 3.0f;
inline constexpr const char* kUnlockKey = "unlock";     // J5, on a light or a glowing mesh: the label the board sells it by
inline constexpr const char* kCollectKey = "collect";   // J8, on any object that lies still: a find of this set, E within kFindReach
inline constexpr float kFindReach = 1.5f;

enum class JobKind : std::uint8_t
{
    Unknown, // a kind this build does not know (a later step's): on the board, never taken
    Race,
    TimeTrial,
    Purchase, // J5: lights bought on the board -- every lamp with its `unlock` label; taken once, nothing to run
    Delivery, // J6: boxes from one zone to another at a boat's helm (game::CargoSystem)
    Salvage,  // J7: boxes afloat in a zone, taken up off the water at a boat's helm and handed over in another (the same system)
    Chase,    // J9: one of the fleet's boats runs away along a course, the player catches it (RaceGrid::chase, game::ChaseRule)
};
const char* JobKindName(JobKind kind);       // the file's: "race", "timeTrial", "purchase", "delivery", "salvage", "chase"; "unknown"
const char* JobKindTitle(JobKind kind);      // the board's: "race", "time trial", "lights", "delivery", "salvage", "chase"
JobKind JobKindFromName(std::string_view name);
// Boxes and two zones at a helm, no course: what the cargo system runs.
constexpr bool IsCargoJob(JobKind kind) { return kind == JobKind::Delivery || kind == JobKind::Salvage; }

// A boat beside the player in a race job: a kind of boat of the level's fleet (the boats with "raceBot"), at a bot level.
struct JobRival
{
    std::string kind; // its mesh's stem ("police_boat"); "" = the fleet's next kind
    int level = 1;    // BotDifficulty: 0 easy, 1 medium, 2 hard
};

struct Job
{
    std::uint64_t id = 0;              // the object's id (the profile's key, §3.2); 0 = none in the file
    std::string name;                  // the object's: what another job's `requires` names
    std::string key;                   // the profile's: JobKeyOf -- made when a session begins (the level's file is known then)
    JobKind kind = JobKind::Unknown;
    std::string kindName;              // as the file says it
    Math::float3 position;             // where it is seen in the world (its beacon)
    std::string title;                 // the board's; "" = the name
    int reward = 0;                    // coins (§3.4)
    std::vector<std::string> required; // "requires": the names of jobs done first
    float hoursFrom = -1.0f;           // "hours": [from, to] -- the clock it can be taken in (to < from: over midnight); < 0 = any
    float hoursTo = -1.0f;
    float timeLimit = 0.0f;            // world s (a later step's jobs); 0 = none
    // race, timeTrial, chase
    std::string track;                 // the course: its marks' raceTrack ("" = the unnamed one, "classic")
    int laps = 1;
    std::vector<JobRival> rivals;      // race: at most kMaxJobRivals
    std::map<std::string, float> par;  // timeTrial: a boat's kind -> its par, s
    float medals[3] = { 1.0f, 1.06f, 1.15f }; // timeTrial: gold, silver, bronze -- the time they ask, as times par
    // chase (J9)
    std::string boat;                  // the runaway's kind, of the level's fleet ("police_boat"); "" = the fleet's first
    float pace = 0.85f;                // its share of the speed a hard bot of that boat holds
    // purchase (J5)
    std::string unlock;                // the label it lights: every light and glowing mesh of the level with "unlock" so
    int price = 0;                     // coins
    // delivery (J6), salvage (J7)
    std::string from;                  // a delivery's: the zone the boxes are taken on in (a zone object's name: a circle or a rectangle)
    std::string at;                    // a salvage's: the zone they float in
    std::string to;                    // the zone they are handed over in
    int cargo = 4;                     // boxes: as many of them as the boat's slots hold go aboard
    std::vector<std::string> problems; // what the reader found wrong; each a Warning naming the job when a session begins

    const std::string& Title() const { return title.empty() ? name : title; }
};
inline constexpr std::size_t kMaxJobRivals = 3; // the grid has four places, the player's one of them

// The job's keys, one table (as game::PlayerKeys): the reader, the board, the Inspector and MCP (J3) go by it.
enum class JobKeyType : std::uint8_t
{
    Int,    // a whole number
    Number,
    Text,
    Names,  // a list of names
    Hours,  // [from, to]
    Rivals, // [{ "kind": "<boat>", "level": "easy|medium|hard" }]
    Par,    // { "<boat>": seconds }
    Medals, // [gold, silver, bronze] as times par
};
struct JobKey
{
    const char* key;
    JobKeyType type;
    unsigned kinds; // a bit per JobKind it is a key of (JobKindBit); kJobEveryKind: every one
    const char* hint;
    // Int, Number, Hours, Par, Medals: the range a number of it is clamped to -- the reader's, the Inspector's, setJob's.
    float lo = 0.0f;
    float hi = 0.0f;
};
constexpr unsigned JobKindBit(JobKind kind) { return 1u << static_cast<unsigned>(kind); }
inline constexpr unsigned kJobEveryKind = ~0u;
const std::vector<JobKey>& JobKeys();
const JobKey* FindJobKey(std::string_view key);
// The kinds this build plays: what the editor offers (Create > Job, the Inspector's Kind, placeJob).
inline constexpr JobKind kJobKindsPlayed[] = { JobKind::Race, JobKind::TimeTrial, JobKind::Purchase, JobKind::Delivery, JobKind::Salvage, JobKind::Chase };
std::string JobKindsPlayedText(); // "race, timeTrial, purchase, delivery, salvage, chase": what a refusal names

// A key the game reads off ANY level object, not a job's (J3: setGameKey, the Inspector's Game section). A later step
// adds its row with its reader, so that no row here marks an object with a key nothing reads.
enum class GameObjectKeyType : std::uint8_t
{
    Flag,  // true, or the key is not there: a mesh (jobBoard, sleep)
    Label, // a name, or the key is not there: a light or a glowing mesh (unlock) -- the scene reads it, its runtime with it
    Name,  // a name, or the key is not there: a mesh (collect) -- the game reads it when Play starts
};
struct GameObjectKey
{
    const char* key;
    const char* label; // the Inspector's
    const char* hint;
    GameObjectKeyType type = GameObjectKeyType::Flag;
};
const std::vector<GameObjectKey>& GameObjectKeys();
const GameObjectKey* FindGameObjectKey(std::string_view key);

// A zone of the level (an object of type "zone", app/levels/LevelZone.h) as a job names it (J6: a delivery's from and to; J7:
// a salvage's at and to).
struct GameZone
{
    std::uint64_t id = 0;
    std::string name;
    levelzone::Footprint footprint;
};

// A find of the level (J8, game::FindsSystem): an object with "collect", where the level puts it.
struct LevelFind
{
    std::uint64_t id = 0; // the file's "id": the object in the world, and in the profile
    std::string name;
    std::string set;      // "shells"
    Math::float3 position{ 0.0f, 0.0f, 0.0f };
};

// What the level gives the game to play.
struct LevelGameData
{
    RaceCourse course;                // its gates, the bots' fleet, the level's file
    std::vector<Job> jobs;            // in the level's order: the board's
    std::vector<Math::float3> boards; // where an object with "jobBoard" stands
    std::vector<Math::float3> tents;  // J5: where an object with "sleep" stands
    std::vector<GameZone> zones;      // J6: every enabled zone, a spline's too (a job naming one is an Error)
    std::vector<LevelFind> finds;     // J8: every enabled object with "collect"
};

// The zone a job names, by its whole name (case aside). Null with `why` when there is none, when two are called so, or
// when it is a spline (its curve is the editor's: a job's zone is a circle or a rectangle).
const GameZone* FindZone(const LevelGameData& data, const std::string& name, std::string& why);

// "07:25": hours (0-24, wrapping) to the clock's text, rounded to the minute -- the board's, the tent's, the log's.
std::string ClockText(float hours);

// The profile's key of a bought label (§3.2, J5): the level file's stem and the label -- "wind_test:harbour" -- so one
// island's lights are not another's that happens to use the same word.
std::string UnlockKeyOf(const std::string& levelPath, const std::string& label);

// The profile's key of an object, a job or a find (§3.2): the level file's stem and the object's id -- "wind_test#4012" --
// its name when it has no id (a level written by hand: a Warning says so when the session begins). Not the name alone:
// names are edited.
std::string ObjectKeyOf(const std::string& levelPath, std::uint64_t id, const std::string& name);
std::string JobKeyOf(const std::string& levelPath, const Job& job);
// "models/police_boat/police_boat.mesh.json" -> "police_boat": a boat's kind, what par and rivals name.
std::string BoatKindOf(const std::string& asset);
} // namespace game
