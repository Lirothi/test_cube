#pragma once
// docs/gameplay_activities_plan.md §3.5, J6: cargo -- boxes a boat carries in slots on its deck, lost overboard by a rule
// read off the hull once a frame (a fresh slam, a capsize), picked up again off the water.
//
// A box is ONE object for the whole job: a box mesh made by the hand-over's road (RuntimeObjects) when the boat loads. In
// a slot it has no body and stands where its slot is on the hull this frame -- its render offset, set at the hand-over from
// the pose this frame draws the hull at, as the helm's camera is (it does not lag a frame). Shed, it becomes a Dynamic,
// buoyant body over the side, outside the hull's box (inside the hull's convex lump Jolt would throw it out with a jerk),
// at the speed the hull's point there moves. Picked up, it has no body again. The job's boxes go together when the job
// ends: one hand-over, one GPU wait (§7.6).
//
// A salvage (J7) is the same boxes the other way round: they lie in its `at` zone from the moment the job is taken, at places
// its own seed gives (SalvagePlaces), and a boat takes them up as it takes up what a delivery lost. A box that drifts
// CargoRule::stray from where it went into the water, or falls under physics.killY, comes back there: no box is lost for
// good (§0.6).
//
// J6 step 1 measured what the rule reads: every frame of a session at a helm the hull's numbers go into a trace
// (HullTrace) the readouts hand out (get_readouts {history}: block "hullHistory"). The thresholds come from that table
// (the plan's J6 results), chosen by the owner (§8, В6): careful is below the hump.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "app/game/GameSystem.h"
#include "app/levels/LevelZone.h"
#include "core/math/Math.h"

class Camera;
class RenderableObject;
class RenderableObjectBase;

namespace physics
{
struct VesselHull;
struct VesselSettings;
}

namespace game
{
inline constexpr float kCargoBox = 0.5f;           // m, a box's edge (models/box/box.mesh.json, a 1 m cube, scaled)
inline constexpr float kCargoBoxMass = 40.0f;      // kg: afloat a third of it is under (SetCargoAfloat)
inline constexpr int kMaxCargoSlots = 16;          // physics::VesselKeys' cargoCount range
inline constexpr float kCargoStill = 2.0f;         // m/s: a boat slower than this ...
inline constexpr float kCargoStillSeconds = 1.0f;  // ... this long loads, hands over, picks a box up
inline constexpr float kCargoReach = 2.0f;         // m from the hull's box a box afloat is picked up
inline constexpr float kCargoOverSide = 0.2f;      // m between the hull's box and a box shed over the side
inline constexpr float kCargoFreshRise = 0.05f;    // of the weight in a frame: a fresh slam (as step 1's measurement counted)
inline constexpr float kSalvageApart = 1.5f;       // m between two boxes laid in a salvage's zone, at least
inline constexpr float kSalvageDepth = 2.0f;       // m of water under one: a boat comes for it
inline constexpr const char* kCargoBoxMesh = "models/box/box.mesh.json";

// The loss rule's thresholds (§3.5) and a lost box's limit: job.cargoSlam, job.cargoTilt, job.cargoTiltSeconds,
// job.cargoStray.
struct CargoRule
{
    float slam = 0.75f;        // the peak of a fresh uncapped slam times the boat's planing share, a share of its weight
    float tiltDeg = 30.0f;     // the deck past this ...
    float tiltSeconds = 0.75f; // ... this long: a capsize
    float stray = 150.0f;      // m from where a box went into the water: past it, it is put back there
};
CargoRule& CargoRuleRef();

// What the rule keeps from one frame to the next.
struct CargoWatch
{
    bool primed = false;   // a frame was read: the next one's rise is measured against it
    float lastSlam = 0.0f;
    float peak = 0.0f;     // the fresh slam rising now, times the planing share; 0 = none
    float tilted = 0.0f;   // s the deck has been past tiltDeg
};
enum class CargoLoss : std::uint8_t
{
    None,
    Slam, // a fresh slam's peak on the plane reached the rule's
    Tilt, // the deck held past the rule's tilt
};
const char* CargoLossName(CargoLoss loss);

// One frame of the rule: the hull's uncapped slam (VesselHull::slamUncapped), its planing share (PlaningShare: 0 up to the
// hump, 1 on the plane) and the deck's tilt off the vertical this frame, the frame's length. A fresh slam -- a rise of more
// than kCargoFreshRise in a frame of the fading reading -- counts times the planing share and is judged by its peak once it
// stops rising: from `rule.slam` it sheds a box. Below the hump none does, however steep the crest (the owner's "careful":
// by the slam alone a boat at 25 % throttle lost a box every 1-3 minutes off wind_test's crests). The deck past
// `rule.tiltDeg` for `rule.tiltSeconds` sheds one at any speed, and one more each `tiltSeconds` it stays there. Pure: a
// check feeds it measured rows.
CargoLoss CargoHolds(CargoWatch& watch, float slamUncapped, float planing, float tiltDeg, float deltaTime, const CargoRule& rule);

// A boat's slots (VesselSettings cargo*): the deck points the boxes stand on, the mesh's model space at scale 1. Two rows
// from the first toward the stern, the second the first's mirror across the centreline -- slot 2k the first row's k-th,
// 2k + 1 its mirror; one row (slot k) when the first slot stands on the centreline.
int CargoSlotCount(const physics::VesselSettings& settings);
std::vector<Math::float3> CargoSlots(const physics::VesselSettings& settings);
// The side a slot is on: +1 starboard, -1 port, 0 the centreline.
float CargoSlotSide(const physics::VesselSettings& settings, const Math::float3& slot);
// The slot a box is shed from (`held` says which are filled): the aftmost on the low side, by the hull's roll (+ starboard
// down); the aftmost of the others when that side is empty. -1: none held.
int CargoShedSlot(const physics::VesselSettings& settings, const std::vector<bool>& held, float rollDeg);

// A point of the mesh's model space (at scale 1) where the hull this frame puts it, and the hull's own axes.
struct HullFrame
{
    Math::float3 forward;   // world, unit
    Math::float3 up;        // world, unit, square to forward
    Math::float3 starboard; // world, unit
};
HullFrame FrameOf(const physics::VesselHull& hull);
Math::float3 HullPoint(const physics::VesselHull& hull, const Math::float3& local);

// A box in a slot this frame: its world matrix (a kCargoBox cube standing on the slot, square to the deck).
Math::mat4 SlotMatrix(const physics::VesselHull& hull, const Math::float3& slot);

// Where a box shed off `slot` goes: over the side `side` (+1 starboard, -1 port; 0 counts as starboard) -- out of the
// hull's box by half a box and kCargoOverSide, its centre at the slot's along and height -- at the speed the hull's point
// there moves (velocity + angularVelocity x r). `yawRad` turns it as the hull is turned (its bow along +x).
struct CargoDrop
{
    Math::float3 position;
    Math::float3 velocity;
    Math::float3 euler; // the deck's rotation as an object's rotationDeg takes it (radians, Math::mat4::RotationFromEulerXYZRad)
    float yawRad = 0.0f;
};
CargoDrop DropPlace(const physics::VesselHull& hull, const Math::float3& slot, float side);

// A box onto the water: a Dynamic, buoyant body that floats by its kilograms. Jolt's buoyancy factor counts no mass (1 =
// neutral whatever the body weighs), and the assets' default 1.1 left the box nine tenths under at 40 kg: hidden in the
// waves, and a boat rode over it. (PlayWorld.cpp)
void SetCargoAfloat(RenderableObject& box);

// Is `point` within kCargoReach of the hull's box (halfLength x halfBeam about its origin, on the water)?
bool NearHull(const physics::VesselHull& hull, const Math::float3& point);

// Where a salvage's boxes lie: up to `count` points of the zone, at its height, spread over it (each the farthest of a few
// from those before it, kSalvageApart at least) -- the same for the same seed. `clear` refuses a point (land, a rock, a
// boat); fewer than `count` come back when the zone has no more room. Pure.
std::vector<Math::float3> SalvagePlaces(const levelzone::Footprint& zone, int count, std::uint64_t seed, const std::function<bool(const Math::float3&)>& clear);

// One frame of the hull at the helm, as step 1's measurement read it.
struct HullSample
{
    std::uint32_t n = 0;       // the trace's own count: a script stitches its reads by it
    float seconds = 0.0f;      // the world's clock since the session began
    float speed = 0.0f;        // m/s along the hull
    float throttle = 0.0f;     // where the engine has got to
    float rudder = 0.0f;
    float impact = 0.0f;       // the last slam into a wave, a share of the boat's weight, fading (VesselState::impact)
    float slamUncapped = 0.0f; // the same before slamMax's cap (VesselState::slamUncapped)
    float planing = 0.0f;      // the share of the plane it is on (PlaningShare): what the rule counts the slam times
    float heave = 0.0f;        // m/s up of the hull's origin
    float tiltDeg = 0.0f;      // the deck's up off the vertical, whatever way
    float rollDeg = 0.0f;      // + starboard down
    float pitchDeg = 0.0f;     // + bow up
    float lateralG = 0.0f;     // the turn's sideways pull, in g: (angular velocity x velocity) on the starboard axis, + to starboard
    float immersion = 0.0f;    // 1 = as deep as at rest, 0 = in the air
};

// The sample of a hull this frame.
HullSample SampleHull(const physics::VesselHull& hull, std::uint32_t n, float seconds);

// The last kRows samples, oldest first on the way out.
class HullTrace
{
public:
    static constexpr std::size_t kRows = 4096; // ~16 s at 250 frames a second: a script reads it every second
    void Clear() { count_ = 0; next_ = 0; }
    void Push(const HullSample& sample);
    // Up to `max` of the newest rows, oldest first, into `out`; how many.
    std::size_t Newest(HullSample* out, std::size_t max) const;
    std::uint32_t Count() const { return total_; }

private:
    std::array<HullSample, kRows> rows_{};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
    std::uint32_t total_ = 0;
};

// A cargo job's boxes as the job and the readouts see them.
struct CargoStatus
{
    enum class Phase : std::uint8_t
    {
        Idle,      // no cargo job
        Waiting,   // its boxes wait for a boat: in the `from` zone, a salvage's afloat in `at`
        Loaded,    // the boat has them, or is at them (a salvage): the job's clock runs
        Delivered, // handed over in `to` (the job reads it, then disarms)
    };
    Phase phase = Phase::Idle;
    bool salvage = false;     // J7: a salvage's, not a delivery's
    int wanted = 0;           // the job's boxes
    int slots = 0;            // the carrying boat's (0 before it has one)
    int loaded = 0;           // a delivery: what went aboard, the smaller of the two; a salvage: what was laid on the water
    int held = 0;             // in slots now
    int afloat = 0;           // in the water
    int shed = 0;             // shed so far (some may be back aboard)
    int returned = 0;         // put back where they went into the water (CargoRule::stray, physics.killY)
    int delivered = 0;        // handed over
    std::string boat;         // the carrying boat's kind ("" before it has one)
    bool inZone = false;      // the boat at the helm is in the zone of this phase (`from` or `at` waiting, `to` loaded)
    float stillSeconds = 0.0f; // ... slower than kCargoStill this long
    std::string note;         // what the HUD says about it: "THIS BOAT TAKES NO CARGO"
    int objects = 0;          // boxes in the world (made, not yet taken out): 0 after Stop
    std::vector<Math::float3> afloatAt; // where the boxes afloat are, this frame (get_readouts: a script steers to one)
};
const char* CargoPhaseName(CargoStatus::Phase phase);

// The cargo as a system of the play session (PlayWorld::Systems): the trace of the hull at the helm (step 1), and a cargo
// job's boxes -- a delivery's (Arm) loaded in its `from` zone, a salvage's (ArmSalvage) lying in its `at` -- shed by the rule,
// picked up, handed over in `to`.
class CargoSystem final : public GameSystem
{
public:
    const char* Name() const override { return "cargo"; }
    // PlayWorld.cpp (Scene.h's reach): the hulls and the boxes' bodies from the scene, the boxes in and out at the hand-over.
    void OnSessionBegin(Scene& scene, const LevelGameData& data) override;
    void OnSessionEnd(Scene& scene) override;
    void OnFrame(Scene& scene, float deltaTime) override;
    void OnHandOver(Scene& scene, Renderer* renderer, RuntimeObjects& objects) override;
    void OnLevelGone() override;
    void OnDrawUi(const SessionFrame& frame) override; // PlayWorld.cpp: the scene's camera to DrawArrow
    // app/ui/JobUi.cpp: the phase's zone and the nearest box afloat -- a mark over each on screen, else an arrow at the
    // screen's edge toward it.
    void DrawArrow(const Camera& camera) const;

    // The job's: a delivery's boxes wait in `from` for a boat at its helm, go to `to`. Disarm: the job is over (handed
    // over, abandoned, out of time, the session's end) -- the boxes go at the next hand-over.
    void Arm(const levelzone::Footprint& from, const levelzone::Footprint& to, int count);
    // J7: a salvage's boxes lie afloat in `at` from the next frame (Lay, at SalvagePlaces by `seed`) until a boat's helm comes
    // for them; what it has aboard goes to `to`. The boat that takes the first one up is the carrying one; with nothing
    // aboard another may go on.
    void ArmSalvage(const levelzone::Footprint& at, const levelzone::Footprint& to, int count, std::uint64_t seed);
    // A salvage's boxes put on the water at `places` (OnFrame finds them where the water is; a check gives its own): their
    // objects are the next hand-over's.
    void Lay(const std::vector<Math::float3>& places);
    void Disarm();
    const CargoStatus& Status() const { return status_; }

    // The frame's part that needs no scene (a check calls it): the boats as this frame shows them, where the boxes afloat
    // are (by `boxes_`' order; an empty list = none known yet). What reaches objects waits for the hand-over.
    void Step(const std::vector<physics::VesselHull>& hulls, const std::vector<Math::float3>& afloatAt, float deltaTime);

    const HullTrace& Trace() const { return trace_; }
    // The readouts' block: ,"hullHistory":{"columns":[...],"rows":[...]} -- the newest `rows` samples; empty out of a session.
    std::string HistoryJson(int rows) const;
    // The job block's "cargo":{...} (JobSystem::ReadoutJson).
    std::string StatusJson() const;

private:
    struct Box
    {
        RenderableObject* object = nullptr; // null until the hand-over made it
        int slot = -1;                      // in a slot; -1 = afloat or handed over
        bool afloat = false;                // shed: a body in the water
        bool shedNow = false;               // shed this frame: the hand-over makes it a body
        bool pickNow = false;               // picked up this frame: the hand-over takes its body away
        bool launch = false;                // its body, once made, is given `velocity`
        int shedFrom = -1;                  // the slot it left (the hand-over's DropPlace)
        float side = 1.0f;
        Math::float3 velocity;
        float nearSeconds = 0.0f;           // s it has lain within reach of a still boat
        Math::float3 home;                  // where it went into the water: what CargoRule::stray is measured from, what it comes back to
        bool away = false;                  // past it (or under physics.killY): one return each time it goes there
        bool returnNow = false;             // put back this frame: OnFrame places its body
    };
    void Reset();
    void Refresh(); // status_'s counts from boxes_
    void TakeBoat(const physics::VesselHull& hull); // the carrying boat: its slots, its kind
    std::vector<bool> FilledSlots() const;          // by slots_
    void FindPlaces(Scene& scene); // PlayWorld.cpp: a salvage's places by rays down onto what stands in its zone, then Lay

    HullTrace trace_;
    bool inSession_ = false;
    float seconds_ = 0.0f;
    std::uint32_t n_ = 0;

    // A cargo job.
    CargoStatus status_;
    levelzone::Footprint from_;              // a salvage's: its `at`
    levelzone::Footprint to_;
    std::uint64_t seed_ = 0;                 // a salvage's places
    bool findPlaces_ = false;                // OnFrame looks for them
    const RenderableObject* boat_ = nullptr; // the carrying boat (its hull's object)
    std::vector<Math::float3> slots_;        // its slots
    std::vector<Box> boxes_;
    CargoWatch watch_;
    float still_ = 0.0f;                     // s the helm's boat has been slow in the phase's zone
    Math::float3 helmAt_{ 0.0f, 0.0f, 0.0f }; // the boat at the helm this frame (the arrow's distance)
    bool helmKnown_ = false;
    bool makeBoxes_ = false;                 // the hand-over makes boxes_' objects
    std::vector<const RenderableObjectBase*> remove_; // a delivery's boxes the next hand-over takes out (Disarm)
};
} // namespace game
