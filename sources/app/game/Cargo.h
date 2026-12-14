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
// J6 step 1 measured what the rule reads: every frame of a session at a helm the hull's numbers go into a trace
// (HullTrace) the readouts hand out (get_readouts {history}: block "hullHistory"). The thresholds come from that table
// (the plan's J6 results), chosen by the owner (§8, В6): careful is below the hump.
#include <array>
#include <cstddef>
#include <cstdint>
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
inline constexpr float kCargoBoxMass = 40.0f;      // kg: it floats, a third of it under
inline constexpr int kMaxCargoSlots = 16;          // physics::VesselKeys' cargoCount range
inline constexpr float kCargoStill = 2.0f;         // m/s: a boat slower than this ...
inline constexpr float kCargoStillSeconds = 1.0f;  // ... this long loads, hands over, picks a box up
inline constexpr float kCargoReach = 2.0f;         // m from the hull's box a box afloat is picked up
inline constexpr float kCargoOverSide = 0.2f;      // m between the hull's box and a box shed over the side
inline constexpr float kCargoFreshRise = 0.05f;    // of the weight in a frame: a fresh slam (as step 1's measurement counted)
inline constexpr const char* kCargoBoxMesh = "models/box/box.mesh.json";

// The loss rule's thresholds (§3.5): job.cargoSlam, job.cargoTilt, job.cargoTiltSeconds.
struct CargoRule
{
    float slam = 0.75f;        // the peak of a fresh uncapped slam, a share of the boat's weight
    float tiltDeg = 30.0f;     // the deck past this ...
    float tiltSeconds = 0.75f; // ... this long: a capsize
};
CargoRule& CargoRuleRef();

// What the rule keeps from one frame to the next.
struct CargoWatch
{
    bool primed = false;   // a frame was read: the next one's rise is measured against it
    float lastSlam = 0.0f;
    float peak = 0.0f;     // the fresh slam rising now; 0 = none
    float tilted = 0.0f;   // s the deck has been past tiltDeg
};
enum class CargoLoss : std::uint8_t
{
    None,
    Slam, // a fresh slam's peak reached the rule's
    Tilt, // the deck held past the rule's tilt
};
const char* CargoLossName(CargoLoss loss);

// One frame of the rule: the hull's uncapped slam (VesselHull::slamUncapped) and the deck's tilt off the vertical this
// frame, the frame's length. A fresh slam -- a rise of more than kCargoFreshRise in a frame of the fading reading -- is
// judged by its peak once it stops rising: from `rule.slam` it sheds a box. The deck past `rule.tiltDeg` for
// `rule.tiltSeconds` sheds one, and one more each `tiltSeconds` it stays there. Pure: a check feeds it measured rows.
CargoLoss CargoHolds(CargoWatch& watch, float slamUncapped, float tiltDeg, float deltaTime, const CargoRule& rule);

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

// Is `point` within kCargoReach of the hull's box (halfLength x halfBeam about its origin, on the water)?
bool NearHull(const physics::VesselHull& hull, const Math::float3& point);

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

// A delivery's cargo as the job and the readouts see it.
struct CargoStatus
{
    enum class Phase : std::uint8_t
    {
        Idle,      // no delivery
        Waiting,   // its boxes wait in the `from` zone for a boat
        Loaded,    // aboard: the job's clock runs
        Delivered, // handed over in `to` (the job reads it, then disarms)
    };
    Phase phase = Phase::Idle;
    int wanted = 0;           // the job's boxes
    int slots = 0;            // the carrying boat's (0 before it loads)
    int loaded = 0;           // what went aboard: the smaller of the two
    int held = 0;             // in slots now
    int afloat = 0;           // shed, in the water
    int shed = 0;             // shed so far (some may be back aboard)
    int delivered = 0;        // handed over
    std::string boat;         // the carrying boat's kind ("" before it loads)
    bool inZone = false;      // the boat at the helm is in the zone of this phase (`from` waiting, `to` loaded)
    float stillSeconds = 0.0f; // ... slower than kCargoStill this long
    std::string note;         // what the HUD says about it: "THIS BOAT TAKES NO CARGO"
    int objects = 0;          // boxes in the world (made, not yet taken out): 0 after Stop
    std::vector<Math::float3> afloatAt; // where the boxes afloat are, this frame (get_readouts: a script steers to one)
};
const char* CargoPhaseName(CargoStatus::Phase phase);

// The cargo as a system of the play session (PlayWorld::Systems): the trace of the hull at the helm (step 1), and a
// delivery's boxes -- armed by the job (Arm), loaded in its `from` zone, shed by the rule, picked up, handed over in `to`.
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
    // app/ui/JobUi.cpp: the phase's zone -- a mark over it on screen, else an arrow at the screen's edge toward it.
    void DrawArrow(const Camera& camera) const;

    // The job's: a delivery's boxes wait in `from` for a boat at its helm, go to `to`. Disarm: the job is over (handed
    // over, abandoned, out of time, the session's end) -- the boxes go at the next hand-over.
    void Arm(const levelzone::Footprint& from, const levelzone::Footprint& to, int count);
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
        float nearSeconds = 0.0f;                // s it has lain within reach of a still boat
    };
    void Reset();
    void Refresh(); // status_'s counts from boxes_

    HullTrace trace_;
    bool inSession_ = false;
    float seconds_ = 0.0f;
    std::uint32_t n_ = 0;

    // A delivery.
    CargoStatus status_;
    levelzone::Footprint from_;
    levelzone::Footprint to_;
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
