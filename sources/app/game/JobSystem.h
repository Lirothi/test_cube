#pragma once
// The level's jobs in a play session (docs/gameplay_activities_plan.md §3.3-3.4, step J2): the board (any object with
// "jobBoard": E within 3 m opens it, or job.board), one job taken at a time, a race or a time trial run on the grid the job
// arms (Race::SetNextGrid), what the race decided for the player (Race::PlayerResult) paid by the table of §3.4 and
// written into the profile at once. In a time trial each gate says how the run stands against the best one ("GATE 7
// +0.8 s"). J abandons (twice, within 3 s: one press is not a slip of the finger). The windows are app/ui/JobUi.cpp.
//
// A race without a job pays nothing; a job's race the player abandoned pays nothing either (its result names a ticket the
// system no longer holds).
//
// J5: a purchase on the board -- its price out of the coins, its `unlock` label into the profile, and every lamp of the
// level with that label comes on (warming up as at dusk). While a session runs the scene's lamp labels are held: a lamp
// with a label burns only when bought (World::HoldLampUnlocks); Stop releases them, every lamp as the level says.
//
// J6, J7: a delivery and a salvage are boxes between two zones (game::CargoSystem) -- no race, no grid; both are paid by the
// share of their boxes handed over, inside their time. What a delivery's names say below is a salvage's too.
//
// J9: a chase is the race's too: its grid (RaceGrid::chase) holds one boat, the runaway; caught before it has run its laps
// (game::ChaseRule) it pays its reward whole, every time; away, nothing.
#include <cstdint>
#include <string>
#include <vector>

#include "app/game/Control.h"
#include "app/game/GameSystem.h"
#include "app/game/Job.h"
#include "app/game/Profile.h"
#include "app/levels/LevelZone.h" // J6: a delivery's zones

namespace game
{
class CargoSystem;
class Race;
struct RaceGridBoat;
struct RaceResult;
class JobSystem;

// The board as the interact key sees it (Control.h): a place, not a thing to control -- its key opens the window.
class JobBoard final : public Interactable
{
public:
    explicit JobBoard(JobSystem& jobs) : jobs_(jobs) {}
    const char* Name() const override { return "job board"; }
    bool InReach(Scene& scene, const Math::float3& feet, RenderableObject*& target) const override;
    const wchar_t* Prompt() const override { return L"E JOB BOARD"; }
    Controllable* Controls() override { return nullptr; }
    bool Use(Scene& scene, RenderableObject* target) override;

private:
    JobSystem& jobs_;
};

// What a job pays for what a race decided (§3.4).
struct JobPay
{
    bool success = false;      // it counts as done: a race finished, a time trial with a medal
    Medal medal = Medal::None; // a time trial's, by this run
    std::int64_t coins = 0;
    std::string why;           // how it was counted, for the window and the log
};
// A race: reward x the place's share (1.0 / 0.6 / 0.35 / 0.15) x the rivals' level (easy 0.6, medium 1.0, hard 1.5; the
// mean of them), 0 when not finished -- every time. A time trial: the medal the time earns on that boat's par (none
// without a par for it), paid as the difference between its worth and the medal held before (reward x 1.0 / 0.6 / 0.35).
JobPay PayFor(const Job& job, const RaceResult& result, const JobRecord& before);
// J6, J7: a delivery, a salvage -- reward x the share of the job's boxes handed over (`delivered` of `job.cargo`); nothing
// when its time ran out. Done when a box arrived.
JobPay PayForDelivery(const Job& job, int delivered, bool inTime);
Medal MedalFor(const Job& job, const std::string& boat, float time);
float MedalWorth(Medal medal);
float RivalsFactor(const Job& job);

class JobSystem final : public GameSystem
{
public:
    enum class State : std::uint8_t
    {
        None,    // no job taken
        Taken,   // taken: its race waits for the player's start (a delivery's, a salvage's boxes: for a boat)
        Running, // its race is on (a delivery: its boxes aboard; a salvage: a boat is at them; its clock running)
        Result,  // its result is on screen
    };
    static const char* StateName(State state);

    JobSystem(Profile& profile, Race& race, CargoSystem& cargo) : profile_(profile), race_(race), cargo_(cargo), board_(*this) {}
    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;

    const char* Name() const override { return "jobs"; }
    // PlayWorld.cpp (Scene.h's reach): Begin, then the scene's lamp labels held and the profile's bought ones lit at once,
    // each purchase's lamps counted; End, then every lamp as the level says.
    void OnSessionBegin(Scene& scene, const LevelGameData& data) override;
    void OnSessionEnd(Scene& scene) override;
    void OnFrame(Scene& scene, float deltaTime) override; // PlayWorld.cpp: the scene's clock, the lamps bought since
    void OnKeys(InputManager& input) override;
    void OnLevelGone() override;
    void OnDrawUi(const SessionFrame& frame) override; // app/ui/JobUi.cpp
    void OnDebugDraw(DebugDrawSystem& draw) const override;
    std::wstring HudLine() const override;
    std::wstring BigText() const override;
    bool WantsCursor() const override { return boardOpen_ || resultOpen_; }

    // The hooks' bodies, for a check that has no scene: the level's data as a session begins with it, its end, a frame
    // at the clock `hours` (< 0: the level has no time of day).
    void Begin(const LevelGameData& data);
    void End();
    void Tick(float hours, float deltaTime);
    // What the race decided, if it is new: a job's race is paid, written into the profile, its window opened.
    void Settle(const RaceResult& result);
    // J6, J7: a cargo job's end -- handed over (`delivered` boxes) or out of time -- paid, written, its window opened; its boxes go.
    void SettleDelivery(int delivered, bool inTime);
    // A cargo job's world seconds since its boxes went aboard, a salvage's since a boat came for them (0 before).
    float DeliveryClock() const { return deliveryClock_; }
    // The zones a cargo job names, found when the session began: `why` says what is wrong when they are not.
    struct Route
    {
        bool ok = false;
        std::string why;
        levelzone::Footprint from; // a salvage's `at`
        levelzone::Footprint to;
    };
    const Route* RouteOf(std::size_t index) const { return index < routes_.size() ? &routes_[index] : nullptr; }

    Interactable& Board() { return board_; }
    // job.board, job.accept:<n> (the board's n-th, 1-based; a purchase is bought at once), job.abandon, job.close (§3.7).
    // False: refused, and why.
    bool OpenBoard();
    bool Accept(int n, std::string* why = nullptr);
    bool Abandon(const char* how);
    void CloseWindows();

    bool InSession() const { return inSession_; }
    State GetState() const;
    const std::vector<Job>& Jobs() const { return jobs_; }
    const std::vector<Math::float3>& Boards() const { return boards_; }
    // The job taken (null: none), the ticket its grid carries (0: none).
    const Job* Active() const { return active_ >= 0 ? &jobs_[static_cast<std::size_t>(active_)] : nullptr; }
    std::uint32_t Ticket() const { return ticket_; }
    // Whether the board's job `index` (0-based) can be taken now; if not, why.
    bool Available(std::size_t index, std::string* why) const;
    // The profile's record of a job (an empty one when it has none).
    JobRecord RecordOf(const Job& job) const;
    // J5: whether the profile holds a purchase's label (for this level); the labels it holds for this level.
    bool Bought(const Job& job) const;
    std::vector<std::string> BoughtLabels() const;
    // How many of the level's lamps carry the board's job `index`'s label: -1 = not counted (no scene: a check's Begin).
    int LampsOf(std::size_t index) const { return index < lampsOf_.size() ? lampsOf_[index] : -1; }
    // What the frame hands the scene's lamp labels (a purchase made from the board or a row has no scene at hand), taken.
    struct LampOrder
    {
        std::string label;
        bool on = true;
        bool instant = false;
    };
    std::vector<LampOrder> TakeLampOrders();
    // get_readouts' "job" block.
    std::string ReadoutJson() const;

private:
    // A purchase: the price out of the coins, the label into the profile (written at once), its lamps ordered on.
    bool Buy(std::size_t index, std::string* why);
    void DrawLightsForSale(); // app/ui/JobUi.cpp: the board's Lights tab
    // The race's fleet's boat of a kind ("police_boat"; "" = its `next`-th, round and round): its asset; "" and why when there is none.
    std::string FleetBoat(const std::string& kind, std::size_t next, std::string* why) const;
    // The boats against the player in a race job: a kind of the race's fleet each (§3.3).
    bool RivalsOf(const Job& job, std::vector<RaceGridBoat>& out, std::string* why) const;
    const Job* FindByName(const std::string& name) const;
    bool Done(const Job& job) const;

    // What the last job's race came to: the result window's, the readout's.
    struct Outcome
    {
        bool valid = false;
        std::string name;
        std::string title;
        JobKind kind = JobKind::Unknown;
        bool finished = false;
        int place = 0;
        int of = 0;
        float time = -1.0f;
        float penalty = 0.0f;
        int missed = 0;
        int delivered = -1; // a cargo job's boxes handed over, of `cargo`
        int cargo = 0;
        int shed = 0;
        bool inTime = true;
        std::string boat;
        JobPay pay;
        Medal medalBefore = Medal::None;
        float bestBefore = 0.0f;
        std::int64_t coins = 0; // the profile's after it
    };

    Profile& profile_;
    Race& race_;
    CargoSystem& cargo_;
    JobBoard board_;
    std::vector<Job> jobs_;
    std::vector<Route> routes_;      // by jobs_: a cargo job's zones (ok false for any other kind)
    float deliveryClock_ = 0.0f;     // world s since the taken cargo job's boxes went aboard (a boat came for them)
    std::vector<Math::float3> boards_;
    std::string level_;
    bool inSession_ = false;
    int active_ = -1;                // jobs_'s index of the job taken
    std::uint32_t ticket_ = 0;       // its grid's
    std::uint32_t nextTicket_ = 0;
    std::uint32_t lastSerial_ = 0;   // the race result last read
    float hours_ = -1.0f;            // the world's clock this frame
    bool boardOpen_ = false;
    bool boardFresh_ = false;        // its first frame: it takes the focus
    bool resultOpen_ = false;
    bool resultFresh_ = false;
    Outcome outcome_;
    std::size_t splitsSeen_ = 0;     // the race's splits already compared
    double splitUntil_ = 0.0;        // the steady clock's s the last gate's split stays on screen until: the wall's, as the
                                     // session's statuses (frame.timeScale x4 showed it 0.5 s)
    std::wstring splitText_;
    double abandonAskedAt_ = -1.0e9; // the steady clock's s at the first J
    std::vector<int> lampsOf_;       // by jobs_: the lamps its label lights (-1 = not counted)
    std::vector<LampOrder> lampOrders_;
    bool lampsHeld_ = false;         // this session holds the scene's lamp labels
    std::string bought_;             // the last purchase's title, for the board's line ("" = none this session)
};
} // namespace game
