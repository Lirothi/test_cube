#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/game/RaceBot.h"
#include "app/game/RaceTrack.h"
#include "physics/PhysicsWorld.h"

class DebugDrawSystem;
class Camera;
class RenderableObjectBase;

// The level's race in a play session (owner, 2026-11-11: "the start zone is lit somehow -- a translucent plane; drive into
// it and you and three bots are put on the grid, a start timer runs and off we go; three laps; after the finish a window
// with the statistics"). The Scene owns it (Scene::RaceRef).
//
//   Free       the boats lie where they are; the start zone before gate 1 is lit. A boat with somebody at its helm that
//              drives into it starts a race: it and up to three boats that carry "raceBot" are put on the grid.
//   Countdown  nobody's helm answers; 3, 2, 1.
//   Racing     the bots run the course, the player theirs. A racer has finished when it has crossed gate 1 once to start
//              its first lap and `laps` times more. The race is the player's: it ends when they finish.
//   Finished   the results are on screen; the bots still out run on to their own finish (90 s at the most). Closing the
//              window frees everybody; the zone waits again once the player's boat has left it.
class VesselSystem; // app/scene/VesselSystem.h (R14.3b: the boats)

namespace game
{
    // --set / MCP race.<key>, Developer Controls > Physics. One table (RaceKeys).
    struct RaceSettings
    {
        float laps = 3.0f;        // of a race
        float countdown = 3.0f;   // s on the grid before the start
        float missPenalty = 3.0f; // s added to a racer's time for a gate it went round just outside a mark; times how far from the
                                  // gate's middle it went by, in half widths of the gate (kMissWidthsMost at the most)
        float difficulty = 0.0f;  // the bots' level in the next race: 1 easy, 2 medium, 3 hard, 0 = one of each (turned by one every race)
        float finishWindow = 60.0f; // s the race still runs after the first boat's finish: who is out then did not finish
        float resetOff = 60.0f;     // m off its line ...
        float resetSeconds = 8.0f;  // ... or held (aground, against something, astern) for this long: a boat a bot steers is put back on
                                    // its line, 40 m before its next gate. 0 = never
        float resetPenalty = 10.0f; // s that costs it
        float track = 0.0f;         // the course race.start runs, by its place among the level's (the unnamed first, then by name);
                                    // a boat driven into a course's start zone picks that one itself
        float watch = 0.0f;         // the camera chases this racer (its place on the grid, 1..4; outside a race the N-th boat with a
                                    // bot); 0 = off. To watch a bots' race (owner, 2026-11-11: "hang the camera on one of the bots")
        float drill = 0.0f;         // a gate's number: a corner drill (owner, 2026-11-13): in a race every bot is put drillRun m before that
                                    // gate, at rest, runs through drillGates gates and is put back, again and again -- a corner measured
                                    // a hundred times in minutes where a lap shows it once. 0 = off
        float drillRun = 220.0f;    // m along its line before the drill's first gate it starts at (from rest: room to reach its speed)
        float drillGates = 3.0f;    // gates a passage runs through
        float drillTimeout = 60.0f; // s a passage may take before it counts as lost and starts again
        float drillTurn = 0.0f;     // degrees off its line's way a passage starts at (+ to starboard): a knock that left the bow round
                                    // (2026-12-10: a bot coming round off a buoy circled 30-80 m off for 20 s, 1 race in 5)
        float solo = 0.0f;          // 1-4: the next race puts only that boat with a bot on the grid (fastest first, as the grid would): a time
                                    // trial, no rivals; the others go back where the level has them. 0 = everyone (owner, 2026-11-12: "build the time trial")
    };
    RaceSettings& RaceSettingsRef();

    // The editor's bot race (Inspector > a selected course, "Bot race"; owner, 2026-11-13: "set how many bots and of which
    // level race, and hang the camera on any of them"): which of the level's bot boats go on the grid, each one's level,
    // whose chase camera. Taken by the first Tick of a session that has the course and its boats, then cleared. Game-side and
    // transient, as race.* are.
    struct RaceGridBoat
    {
        std::string asset;   // the boat's kind: its mesh.json (a copy of it is spawned on the grid)
        int difficulty = 2;  // BotDifficulty: 0 easy, 1 medium, 2 hard
        float pace = 1.0f;   // its own share of that level's speed (RaceBot::SetPace): a chase's runaway
    };
    struct RaceGrid
    {
        bool pending = false;
        std::string track;              // the course's name ("" = the level's first)
        int laps = 3;
        std::vector<RaceGridBoat> boats; // at most 4 race
        int watch = -1;                 // index into boats: whose chase camera; -1 = none
        std::uint32_t job = 0;          // a job's grid (Race::SetNextGrid): its ticket, what the result names; 0 = the editor's
        bool chase = false;             // J9: not a race -- boats[0] runs away along the course, the player catches it (ChaseRule)
    };

    // J9, a chase (RaceGrid::chase): the runaway, a bot in its own boat, starts on the grid's front row and leaves as the
    // countdown begins; the player, right astern of it, is held until the countdown ends. Caught: the player's boat within `range`
    // of it and keeping up with it (`keepUp`), for `seconds` on end, before it has run the laps. The player counts no gate, lap or
    // penalty there. --set / MCP job.catchRange, job.catchKeepUp, job.catchSeconds, job.chaseLead.
    struct ChaseRule
    {
        float range = 20.0f;  // m between the two hulls' middles, over the water: a boat's length of water astern of it
        float keepUp = 0.5f;  // the least share of the runaway's speed the chaser goes at. 0: a player lying still on the course caught
                              // one that went by (40 m of reach at 13 m/s are 3 s, 2026-12-22). A share of the speeds, not a limit
                              // on the velocities' difference: 20 m apart on a bend they differ by 6-9 m/s at one speed
        float seconds = 3.0f; // the world's
        float lead = 3.0f;    // the countdown of a chase, s: what the runaway has before the player's helm answers. 30-50 m between
                              // them then; at 6 s (60-85 m) the hard autopilot caught no pace of 0.85 within a lap
    };
    ChaseRule& ChaseRuleRef();

    // What a race decided for the player (Race::PlayerResult, docs/gameplay_activities_plan.md J2): filled where the race is
    // decided -- the player finished, or the finish window closed on them. A job reads it (game::JobSystem). A chase's (J9):
    // finished = caught, time = the clock then (< 0: it got away), place 1 or 2 of 2, no gates.
    struct RaceResult
    {
        std::uint32_t serial = 0;   // races decided this session, this one's number (0 = none yet)
        bool player = false;        // the player raced in it (else the bots alone: nothing below)
        std::uint32_t job = 0;      // the ticket of the job whose grid it ran on (RaceGrid::job); 0 = none
        bool finished = false;
        int place = 0;              // 1 = first, among `of`
        int of = 0;
        float time = -1.0f;         // the finish with the penalties, s; < 0 = did not finish
        int missed = 0;             // gates gone by outside their marks
        float penalty = 0.0f;       // s in `time` for them and for being put back
        std::string boat;           // the player's boat: its mesh's stem ("fast_boat_13")
        std::string track;          // "" = the level's first
        int laps = 0;
        std::vector<float> splits;  // the race's clock at each gate the player crossed (gate 1 at the start first), s
    };

    // A race's bot boat to be made (Race asks, Scene::Sync makes it and answers Race::OnSpawned): a copy of `asset` where the
    // grid has it. The race's boats are its own (owner, 2026-11-13: "the race's boats just spawn; they are not the ones standing
    // at the shore"): made for a race, gone when it is over.
    struct RaceSpawn
    {
        std::uint64_t ticket = 0;
        std::string asset;
        Math::float3 position;
        float headingRad = 0.0f; // the bow's way, as atan2(x, z)
    };
    RaceGrid& RaceGridRef();

    struct RaceKey
    {
        const char* key;
        const char* label;
        const char* hint;
        float RaceSettings::* member;
        float speed;
        float lo;
        float hi;
        const char* format;
    };
    const std::vector<RaceKey>& RaceKeys();
    const RaceKey* FindRaceKey(std::string_view key);

    class Race
    {
    public:
        // Starting: the race's bot boats are being made (Scene::Sync), the grid laid once their hulls are in the world.
        enum class Phase : unsigned char { Free, Starting, Countdown, Racing, Finished };

        // Play starts (or the session goes on in a new level): the course as the level has it now.
        void Begin(const RaceCourse& course);
        // Stop: every pilot off its boat, the race's own boats to go.
        void End(VesselSystem& world);
        // The level is going (Scene::Clear): nothing of it is held any more.
        void Forget();
        // Scene::Sync, every frame: the boats to make, each answered by OnSpawned (null = it could not be made), and the race's
        // boats to take out of the world. DropSpawned: the level went with them (Scene::Clear).
        std::vector<RaceSpawn> TakeSpawns() { return std::exchange(spawns_, {}); }
        void OnSpawned(std::uint64_t ticket, RenderableObject* vessel);
        std::vector<const RenderableObjectBase*> TakeDespawns() { return std::exchange(despawns_, {}); }
        void DropSpawned()
        {
            spawns_.clear();
            despawns_.clear();
        }
        // Every frame of a session, before the helm reads its keys.
        void Tick(VesselSystem& world, float deltaTime);
        bool HasTrack() const { return !courses_.empty(); }
        // The course being raced (or the last one picked): its gates.
        const RaceTrack& Track() const { return track_; }
        const std::string& TrackName() const { return trackName_; }
        Phase GetPhase() const { return phase_; }

        // The player's own boat: B hands its helm to the bot and takes it back.
        bool ToggleAutopilot();
        bool Autopilot() const { return autopilot_ && helmDriven_; }
        const physics::VesselInput& HelmOrder() const { return helmOrder_; }
        // J9: a chase is on (RaceGrid::chase), from its start to its result's close.
        bool Chasing() const { return chase_; }
        // On the grid, the countdown running: the player's helm answers nothing.
        bool HoldsHelm() const { return phase_ == Phase::Countdown && playerRaces_; }
        // Once after the boats were put on the grid: the camera cuts with its boat.
        bool TakeCameraCut() { return std::exchange(cameraCut_, false); }

        // A script's (race.start, race.close): a race now -- with the player if they hold a helm, the bots alone if not;
        // the results away.
        void RequestStart() { startAsked_ = true; }
        void CloseResults();

        // A job's race (docs/gameplay_activities_plan.md J2): the grid the player's next start takes -- driving into the zone of
        // ITS course (the others wait unlit meanwhile), or race.start at a helm -- in place of the fleet's rule; a time trial's
        // has no boats. It stays armed (a race called off is started again the same way) until ClearNextGrid.
        void SetNextGrid(const RaceGrid& grid);
        void ClearNextGrid();
        bool NextGridArmed() const { return nextArmed_; }
        // The job whose grid the race in progress runs on (RaceGrid::job); 0 = none, or no race.
        std::uint32_t RaceJob() const { return phase_ == Phase::Free ? 0u : raceJob_; }
        // The last race decided for the player (serial 0 = none this session), and the gates they crossed in the race in
        // progress (the race's clock at each).
        const RaceResult& PlayerResult() const { return result_; }
        const std::vector<float>& PlayerSplits() const { return playerSplits_; }
        // Whether the level has a course of that name ("" = its first), and the kinds of boat the bots race in.
        bool HasCourse(const std::string& name) const { return CourseIndex(name) < courses_.size(); }
        const std::vector<std::string>& Fleet() const { return fleet_; }
        // The kind of the boat whose helm the player holds ("small_yacht"); "" = none.
        std::string HelmBoat() const;

        // The HUD: the race's line, and the countdown's number or "GO!" in the middle of the screen.
        std::wstring HudLine() const;
        std::wstring BigText() const;
        // The results (ImGui, the frame's): true while they are on screen. The mouse is theirs meanwhile.
        bool ResultsOpen() const { return resultsOpen_; }
        void DrawResults();
        // On the grid and in the race's first seconds: over every boat who it is -- "YOU", or a bot's level (ImGui).
        void DrawLabels(const Camera& camera) const;
        // A chase: a mark over the runaway, or an arrow at the screen's edge toward it, and how far it is (ImGui).
        void DrawChaseMark(const Camera& camera) const;
        // bot.debug: over every bot what it decides and why -- speed and the speed it wants (and who set that), the throttle's
        // and the rudder's rule, its grip, its plan's time and penalty (ImGui).
        void DrawBotCards(const Camera& camera) const;
        std::string ReadoutJson() const;
        // The start zone while it waits (always), the gates and a bot's line (bot.debug).
        void DebugDraw(DebugDrawSystem& draw) const;
        // The boat race.watch names (null = none, or the player holds a helm: their own camera rules), and the last Tick's
        // dt: the spectator's chase camera follows it (Scene::Sync).
        RenderableObject* WatchedVessel() const;
        float LastDeltaTime() const { return lastDelta_; }
        // Tab on foot in Play: the camera on the next racer (the next boat with a bot outside a race), past the last one free
        // again. What it is on now, for the status line ("" = free).
        std::string WatchNext();
        // Who the camera can be hung on, in race.watch's order (the racers by their place on the grid, else the bot boats),
        // each "name" or "name -- P2"; the one it is on (1-based, 0 = none); hang it on the N-th (0 = give it back).
        std::vector<std::string> WatchNames() const;
        int WatchIndex() const;
        void SetWatch(int index);

    private:
        // A bot of the race being run: its own boat, spawned for it (RaceSpawn).
        struct Entry
        {
            std::string asset;               // the boat's kind
            std::uint64_t ticket = 0;        // its spawn's
            int level = -1;                  // BotDifficulty, or -1 = race.difficulty's rule
            float pace = 1.0f;               // RaceGridBoat::pace
            bool watched = false;            // the editor's grid hangs the camera on it
            RenderableObject* vessel = nullptr;
            RaceBot bot;
            bool yielded = false;            // the player holds its helm
            bool live = false;               // its boat was in the world this frame
            float waterHeight = 0.0f;
            Math::float3 position;
            std::string name;
        };

        struct Racer
        {
            RenderableObject* vessel = nullptr;
            const RaceBot* bot = nullptr;    // an entry's, or the helm's
            std::string name;
            bool player = false;
            std::vector<float> laps;         // each lap's seconds, the first from the start
            float lapStart = 0.0f;
            float finish = -1.0f;            // the race's clock at its finish; < 0 = still out
            int missed = 0;
            float missedWidths = 0.0f;       // RaceBot::Status::missedWidths at its finish (or now): x missPenalty = its penalty
            float lostSeconds = 0.0f;        // it has been off the course or held for this long
            int difficulty = -1;             // a bot's level (BotDifficulty); -1 = the player
            int resets = 0;                  // times it was put back on its line: x resetPenalty
            float progress = 0.0f;           // m along the course since the start line
            // race.drill: this passage's
            float drillStart = -1.0f;        // the race's clock when it was put at the drill's start; < 0 = not yet
            int drillPrevGate = 0;           // its gate ahead last frame, its misses then
            int drillPrevMissed = 0;
            int drillMisses = 0;
            int drillContacts = 0;
            int drillResetsAt = 0;
            float drillWidthsAt = 0.0f;      // its bot's missed widths when the passage started: what the passage cost in penalties
            float drillEntry = 0.0f;         // m/s across the drill's first gate
            float drillSpeedAvg = 0.0f;      // over the last half second: a contact is the speed falling far under it next to a mark
            float drillContactAt = -10.0f;
        };
        // race.drill: what each boat did in it since the race started.
        struct DrillStats
        {
            std::string vessel;
            int passages = 0;
            int finished = 0;  // not timed out
            int clean = 0;     // no miss, no contact, not put back
            int contacts = 0;
            int timeouts = 0;
            int resets = 0;
            double seconds = 0.0;  // the finished passages'
            double seconds2 = 0.0;
            double entry = 0.0;
            int missed[8] = {};    // at each drill gate
            // The last passage: a script reads each one as `passages` moves (its tail -- a knock's circle -- is what a mean hides).
            float lastSeconds = 0.0f;
            bool lastDone = false;
            int lastResets = 0;
            int lastMisses = 0;
            float lastPenalty = 0.0f; // s: its misses (any gate) and its being put back, as the race counts them
        };
        std::vector<DrillStats> drillStats_;
        DrillStats& DrillOf(const std::string& vessel);
        void Drill(VesselSystem& world, float deltaTime);

        // One of the level's courses: its gates and its start zone.
        struct Course
        {
            std::string name; // "" = the level's first
            RaceTrack track;
            RaceStart start;
        };
        // The course the race runs: its gates and zone become track_ / start_, and every bot looks for its line afresh.
        void SelectCourse(std::size_t index);
        // The course whose start zone holds the point; courses_.size() = none.
        std::size_t ZoneAt(const Math::float2& point) const;
        bool RunsIn(const Math::float2& point, const Math::float2& velocity) const; // near a course's zone, closing on it
        // The course of that name; courses_.size() = none.
        std::size_t CourseIndex(const std::string& name) const;

        void Sound(VesselSystem& world, RaceBot& bot, const physics::VesselHull& hull) const;
        // Its boat's memory on this level (game::BotMemoryFor), what every bot at the helm of such a boat learns into.
        BotMemory* MemoryOf(const RenderableObject* vessel) const;
        const physics::VesselHull* HullOf(const RenderableObject* vessel) const;
        // A race asked for: its bot boats asked of the scene (Phase::Starting) -- the grid's, or the fleet's kinds in turn, three
        // beside the player, four alone (race.solo: one). FinishStart lays the grid once their hulls are in the world.
        void BeginStart(const RaceGrid* grid);
        void FinishStart(VesselSystem& world);
        // The race's boats out of the world (TakeDespawns), their entries gone.
        void DespawnBots(VesselSystem& world);
        void StopRace(VesselSystem& world, const char* why);
        void UpdateRacers();
        // A chase's frame: how far the runaway is, for how long it has been held; true = decided, caught or away.
        bool UpdateChase(float deltaTime);
        const Racer* Runaway() const;
        // The thresholds: a boat a bot steers that is lost (far off its line, or held) is put back on the course.
        void WatchRacers(VesselSystem& world, float deltaTime);
        RaceBot* BotOf(const Racer& racer);
        // The race still runs: nobody has finished, or the first did less than finishWindow ago.
        bool WindowOpen() const;
        const Racer* PlayerRacer() const;
        int PlaceOf(const Racer& racer) const; // 1 = leading
        float TimeOf(const Racer& racer) const; // its finish with the penalties; < 0 = still out
        std::vector<const Racer*> Standing() const;

        std::vector<Course> courses_;
        std::vector<std::string> fleet_; // RaceCourse::fleet: the kinds of boat the bots race in
        std::vector<RaceSpawn> spawns_;  // asked of the scene this frame
        std::vector<const RenderableObjectBase*> despawns_; // to go: survives Forget (Stop), the scene takes them at its next Sync
        std::uint64_t nextTicket_ = 1;
        float startWait_ = 0.0f;         // s Phase::Starting has waited for the boats
        bool startByGrid_ = false;       // the editor's grid started it: its camera, its levels
        std::string level_;      // RaceCourse::level: whose bot memories
        std::size_t current_ = 0;
        RaceTrack track_;        // courses_[current_]'s
        RaceStart start_;
        std::string trackName_;
        std::string report_;
        float soundSeconds_ = 0.0f; // since the rays were last cast: four times a second (each waits for a step in flight)
        std::vector<physics::VesselHull> hulls_; // a frame's, kept for its capacity
        std::vector<Entry> bots_;
        RaceBot helmBot_;
        RenderableObject* helmVessel_ = nullptr;
        physics::VesselInput helmOrder_;
        bool autopilot_ = false;
        bool helmDriven_ = false; // somebody is at a helm this frame
        float seaLevel_ = 0.0f;   // the water under the boats, smoothed: where the zone and the lines are drawn
        bool seaLevelValid_ = false;
        bool active_ = false;

        Phase phase_ = Phase::Free;
        std::vector<Racer> racers_;
        bool playerRaces_ = false;
        bool armed_ = false;      // the player's boat has been outside the zone since the last race, and not on its way in (RunsIn)
        bool startAsked_ = false;
        bool cameraCut_ = false;
        bool resultsOpen_ = false;
        bool resultsFresh_ = false; // the window's first frame: it takes the focus
        float countdown_ = 0.0f;
        float clock_ = 0.0f;        // the race's, from the start
        float sinceFinish_ = 0.0f;  // since the player (or the last bot of a race without one) finished
        float firstFinish_ = -1.0f; // the clock at the first boat's finish; < 0 = nobody yet
        float pulse_ = 0.0f;        // the zone's glow
        float missShown_ = 0.0f;    // s the player's last missed gate still says so on screen
        float missShownWidths_ = 1.0f; // and how far from its middle that one was
        int laps_ = 3;              // of the race being run
        int raceCount_ = 0;         // races started this session: the mixed levels turn by one each
        float lastDelta_ = 0.0f;
        // A job's (SetNextGrid): the grid its start takes, the job the race in progress runs for, what was decided.
        RaceGrid nextGrid_;
        bool nextArmed_ = false;
        std::uint32_t raceJob_ = 0;
        std::vector<float> playerSplits_;
        // J9: a chase -- how far the runaway is, for how long on end it has been in reach, whether it was caught.
        bool chase_ = false;
        bool chaseCaught_ = false;
        float chaseDistance_ = 0.0f;
        float chaseHeld_ = 0.0f;
        RaceResult result_;
        std::uint32_t resultSerial_ = 0;
    };
}
