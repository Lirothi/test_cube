// docs/gameplay_activities_plan.md §3.5, J6, J7: the cargo (Cargo.h) -- the rule, the slots, where a shed box goes, where a
// salvage's lie, the hull's trace, a cargo job's frame. The system's hooks that reach the scene are in PlayWorld.cpp (Scene.h is at its reach
// limit, tools/arch_reach_limits.txt).
#include "app/game/Cargo.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "app/game/Job.h" // BoatKindOf
#include "app/game/VesselStats.h"
#include "core/logging/Log.h"
#include "physics/PhysicsWorld.h"
#include "rendering/renderables/RenderableObject.h"

namespace game
{
namespace
{
constexpr float kRadToDeg = 57.2957795f;
constexpr float kGravity = 9.81f;

Math::float3 Unit(const Math::float3& v, const Math::float3& fallback)
{
    const float length = v.Length();
    return length > 1.0e-6f ? v / length : fallback;
}

// The mesh's own frame (as VesselCamera's LocalToWorld has it): its bow's way, its starboard ((0, 1, 0) x forward), its up.
void MeshFrame(const physics::VesselSettings& settings, Math::float3& forward, Math::float3& starboard, Math::float3& up)
{
    forward = Unit(settings.forward, Math::float3(1.0f, 0.0f, 0.0f));
    starboard = Unit(Math::float3(0.0f, 1.0f, 0.0f).Cross(forward), Math::float3(0.0f, 0.0f, -1.0f));
    up = forward.Cross(starboard);
}

float TiltOf(const physics::VesselHull& hull) { return std::acos(std::clamp(hull.up.y, -1.0f, 1.0f)) * kRadToDeg; }
} // namespace

CargoRule& CargoRuleRef()
{
    static CargoRule rule;
    return rule;
}

const char* CargoLossName(CargoLoss loss)
{
    switch (loss)
    {
    case CargoLoss::Slam: return "slam";
    case CargoLoss::Tilt: return "tilt";
    default: return "none";
    }
}

const char* CargoPhaseName(CargoStatus::Phase phase)
{
    switch (phase)
    {
    case CargoStatus::Phase::Waiting: return "waiting";
    case CargoStatus::Phase::Loaded: return "loaded";
    case CargoStatus::Phase::Delivered: return "delivered";
    default: return "idle";
    }
}

CargoLoss CargoHolds(CargoWatch& watch, float slamUncapped, float planing, float tiltDeg, float deltaTime, const CargoRule& rule)
{
    CargoLoss loss = CargoLoss::None;
    // A fresh slam: the reading fades between slams and only a new one lifts it, so a rise is a slam (the measurement's
    // fresh_peaks, tools/cargo_measure.py); its peak is where it stops rising. The rise is the raw reading's: a boat coming
    // onto the plane while an old slam fades is no new slam.
    if (watch.primed)
    {
        if (slamUncapped > watch.lastSlam + kCargoFreshRise) { watch.peak = std::max(watch.peak, slamUncapped * planing); }
        else if (watch.peak > 0.0f && slamUncapped <= watch.lastSlam)
        {
            if (watch.peak >= rule.slam) { loss = CargoLoss::Slam; }
            watch.peak = 0.0f;
        }
    }
    watch.primed = true;
    watch.lastSlam = slamUncapped;
    if (tiltDeg > rule.tiltDeg)
    {
        watch.tilted += deltaTime;
        // A slam took this frame's box: the tilt's waits a frame, kept.
        if (rule.tiltSeconds > 0.0f && watch.tilted >= rule.tiltSeconds && loss == CargoLoss::None)
        {
            watch.tilted -= rule.tiltSeconds;
            loss = CargoLoss::Tilt;
        }
    }
    else { watch.tilted = 0.0f; }
    return loss;
}

int CargoSlotCount(const physics::VesselSettings& settings)
{
    return std::clamp(static_cast<int>(std::lround(settings.cargoCount)), 0, kMaxCargoSlots);
}

std::vector<Math::float3> CargoSlots(const physics::VesselSettings& settings)
{
    Math::float3 forward, starboard, up;
    MeshFrame(settings, forward, starboard, up);
    const Math::float3 first(settings.cargoX, settings.cargoY, settings.cargoZ);
    const float across = first.Dot(starboard);
    const bool oneRow = std::fabs(across) < 0.5f * kCargoBox; // the two rows would stand in each other
    const float spacing = std::max(settings.cargoSpacing, 0.0f);
    std::vector<Math::float3> slots;
    const int count = CargoSlotCount(settings);
    for (int i = 0; i < count; ++i)
    {
        const int along = oneRow ? i : i / 2;
        Math::float3 slot = first - forward * (static_cast<float>(along) * spacing);
        if (!oneRow && (i % 2) == 1) { slot = slot - starboard * (2.0f * across); }
        slots.push_back(slot);
    }
    return slots;
}

float CargoSlotSide(const physics::VesselSettings& settings, const Math::float3& slot)
{
    Math::float3 forward, starboard, up;
    MeshFrame(settings, forward, starboard, up);
    const float across = slot.Dot(starboard);
    if (std::fabs(across) < 0.25f * kCargoBox) { return 0.0f; }
    return across > 0.0f ? 1.0f : -1.0f;
}

int CargoShedSlot(const physics::VesselSettings& settings, const std::vector<bool>& held, float lowSide)
{
    Math::float3 forward, starboard, up;
    MeshFrame(settings, forward, starboard, up);
    const std::vector<Math::float3> slots = CargoSlots(settings);
    // The aftmost held slot among those `accept` takes.
    const auto aftmost = [&](auto accept) {
        int best = -1;
        for (std::size_t i = 0; i < slots.size() && i < held.size(); ++i)
        {
            if (!held[i] || !accept(slots[i])) { continue; }
            if (best < 0 || slots[i].Dot(forward) < slots[static_cast<std::size_t>(best)].Dot(forward)) { best = static_cast<int>(i); }
        }
        return best;
    };
    const float low = lowSide < 0.0f ? -1.0f : 1.0f;
    int slot = aftmost([&](const Math::float3& s) { return CargoSlotSide(settings, s) == low; });
    if (slot < 0) { slot = aftmost([&](const Math::float3& s) { return CargoSlotSide(settings, s) == 0.0f; }); }
    if (slot < 0) { slot = aftmost([](const Math::float3&) { return true; }); }
    return slot;
}

HullFrame FrameOf(const physics::VesselHull& hull)
{
    HullFrame frame;
    frame.forward = Unit(hull.forward, Math::float3(0.0f, 0.0f, 1.0f));
    frame.starboard = Unit(hull.up.Cross(frame.forward), Math::float3(1.0f, 0.0f, 0.0f));
    frame.up = frame.forward.Cross(frame.starboard);
    return frame;
}

Math::float3 HullPoint(const physics::VesselHull& hull, const Math::float3& local)
{
    if (!hull.settings) { return hull.position; }
    Math::float3 forward, starboard, up;
    MeshFrame(*hull.settings, forward, starboard, up);
    const Math::float3 scaled(local.x * hull.scale.x, local.y * hull.scale.y, local.z * hull.scale.z);
    const HullFrame frame = FrameOf(hull);
    return hull.position + frame.starboard * scaled.Dot(starboard) + frame.up * scaled.Dot(up) + frame.forward * scaled.Dot(forward);
}

namespace
{
// The box's axes on the hull: x along its way, y the deck's up (a proper rotation: rows forward, up, forward x up).
Math::mat4 DeckRotation(const HullFrame& frame)
{
    const Math::float3 z = frame.forward.Cross(frame.up);
    Math::mat4 rotation;
    rotation.m._11 = frame.forward.x; rotation.m._12 = frame.forward.y; rotation.m._13 = frame.forward.z;
    rotation.m._21 = frame.up.x;      rotation.m._22 = frame.up.y;      rotation.m._23 = frame.up.z;
    rotation.m._31 = z.x;             rotation.m._32 = z.y;             rotation.m._33 = z.z;
    return rotation;
}
} // namespace

Math::mat4 SlotMatrix(const physics::VesselHull& hull, const Math::float3& slot)
{
    const HullFrame frame = FrameOf(hull);
    const Math::float3 centre = HullPoint(hull, slot) + frame.up * (0.5f * kCargoBox);
    return Math::mat4::Scaling(kCargoBox, kCargoBox, kCargoBox) * DeckRotation(frame) * Math::mat4::Translation(centre);
}

CargoDrop DropPlace(const physics::VesselHull& hull, const Math::float3& slot, float side)
{
    const HullFrame frame = FrameOf(hull);
    const Math::float3 centre = HullPoint(hull, slot) + frame.up * (0.5f * kCargoBox);
    const float across = (centre - hull.position).Dot(frame.starboard);
    const float out = (hull.halfBeam + 0.5f * kCargoBox + kCargoOverSide) * (side < 0.0f ? -1.0f : 1.0f);
    CargoDrop drop;
    drop.position = centre + frame.starboard * (out - across);
    drop.velocity = hull.velocity + hull.angularVelocity.Cross(drop.position - hull.position);
    const Math::float3 euler = Math::mat4::EulerXYZRadFromRotation(DeckRotation(frame));
    drop.yawRad = euler.y;
    drop.euler = euler;
    return drop;
}

bool NearHull(const physics::VesselHull& hull, const Math::float3& point)
{
    const HullFrame frame = FrameOf(hull);
    const Math::float3 d = point - hull.position;
    return std::fabs(d.Dot(frame.forward)) <= hull.halfLength + kCargoReach && std::fabs(d.Dot(frame.starboard)) <= hull.halfBeam + kCargoReach;
}

std::vector<Math::float3> SalvagePlaces(const levelzone::Footprint& zone, int count, std::uint64_t seed, const std::function<bool(const Math::float3&)>& clear)
{
    std::vector<Math::float3> places;
    if (zone.shape == levelzone::Shape::Spline) { return places; } // its inside is the editor's
    std::uint64_t state = seed;
    const auto unit = [&state]() { // splitmix64, its top 24 bits: [0, 1)
        state += 0x9E3779B97F4A7C15ull;
        std::uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        return static_cast<float>(z >> 40) / 16777216.0f;
    };
    constexpr int kTries = 64;     // points looked at for a box ...
    constexpr int kCandidates = 8; // ... until this many are clear: the farthest of them from the boxes laid takes it
    for (int box = 0; box < count; ++box)
    {
        Math::float3 best;
        float farthest = -1.0f;
        for (int i = 0, found = 0; i < kTries && found < kCandidates; ++i)
        {
            float x = 2.0f * unit() - 1.0f;
            float z = 2.0f * unit() - 1.0f;
            if (zone.shape == levelzone::Shape::Circle)
            {
                // Even over the disc: the square root of an even number is the radius.
                const float radius = std::sqrt(0.5f * (x + 1.0f));
                const float turn = 3.14159265f * z;
                x = radius * std::cos(turn);
                z = radius * std::sin(turn);
            }
            const Math::float3 at = levelzone::PointOf(zone, x * zone.halfX, z * zone.halfZ);
            if (clear && !clear(at)) { continue; }
            ++found;
            float nearest = std::numeric_limits<float>::max();
            for (const Math::float3& other : places) { nearest = std::min(nearest, std::hypot(at.x - other.x, at.z - other.z)); }
            if (nearest > farthest)
            {
                farthest = nearest;
                best = at;
            }
        }
        if (farthest >= kSalvageApart) { places.push_back(best); }
    }
    return places;
}

HullSample SampleHull(const physics::VesselHull& hull, std::uint32_t n, float seconds)
{
    HullSample s;
    s.n = n;
    s.seconds = seconds;
    s.speed = hull.speed;
    s.throttle = hull.throttle;
    s.rudder = hull.rudder;
    s.impact = hull.impact;
    s.slamUncapped = hull.slamUncapped;
    s.planing = hull.settings ? PlaningShare(*hull.settings, hull.speed) : 0.0f;
    s.heave = hull.velocity.y;
    s.immersion = hull.immersion;
    const Math::float3 up = hull.up;
    const Math::float3 forward = hull.forward;
    s.tiltDeg = TiltOf(hull);
    const Math::float3 starboard = Math::Cross(up, forward); // App.cpp's vessels block: (up x forward), its y the roll
    s.rollDeg = std::atan2(starboard.y, up.y) * kRadToDeg;
    s.pitchDeg = std::asin(std::clamp(forward.y, -1.0f, 1.0f)) * kRadToDeg;
    // A turn's pull: the acceleration of a body that turns at w while it goes at v is w x v (the sway's own change is left
    // out: a step's velocity differenced over frames is a staircase).
    const float side = starboard.Length();
    s.lateralG = side > 1.0e-4f ? Math::Dot(Math::Cross(hull.angularVelocity, hull.velocity), starboard) / side / kGravity : 0.0f;
    return s;
}

void HullTrace::Push(const HullSample& sample)
{
    rows_[next_] = sample;
    next_ = (next_ + 1) % kRows;
    count_ = std::min(count_ + 1, kRows);
    ++total_;
}

std::size_t HullTrace::Newest(HullSample* out, std::size_t max) const
{
    const std::size_t n = std::min(max, count_);
    for (std::size_t i = 0; i < n; ++i) { out[i] = rows_[(next_ + kRows - n + i) % kRows]; }
    return n;
}

// ---- a cargo job: a delivery, a salvage --------------------------------------------------------------------------------

void CargoSystem::Arm(const levelzone::Footprint& from, const levelzone::Footprint& to, int count)
{
    Disarm(); // a job's boxes are its own
    from_ = from;
    to_ = to;
    status_ = CargoStatus{};
    status_.phase = CargoStatus::Phase::Waiting;
    status_.wanted = std::clamp(count, 1, kMaxCargoSlots);
    still_ = 0.0f;
    LOG_INFO(logging::LogCategory::App, "cargo: {} box(es) wait in the zone at ({:.0f}, {:.0f}) for a boat's helm, to go to ({:.0f}, {:.0f})", status_.wanted,
             from.centre.x, from.centre.z, to.centre.x, to.centre.z);
}

void CargoSystem::ArmSalvage(const levelzone::Footprint& at, const levelzone::Footprint& to, int count, std::uint64_t seed)
{
    Disarm();
    from_ = at;
    to_ = to;
    seed_ = seed;
    findPlaces_ = true;
    status_ = CargoStatus{};
    status_.phase = CargoStatus::Phase::Waiting;
    status_.salvage = true;
    status_.wanted = std::clamp(count, 1, kMaxCargoSlots);
    LOG_INFO(logging::LogCategory::App, "cargo: {} box(es) to salvage in the zone at ({:.0f}, {:.0f}), to go to ({:.0f}, {:.0f})", status_.wanted, at.centre.x,
             at.centre.z, to.centre.x, to.centre.z);
}

void CargoSystem::Lay(const std::vector<Math::float3>& places)
{
    findPlaces_ = false;
    if (!status_.salvage || status_.phase != CargoStatus::Phase::Waiting || !boxes_.empty()) { return; }
    for (const Math::float3& place : places)
    {
        if (static_cast<int>(boxes_.size()) >= status_.wanted) { break; }
        Box box;
        box.afloat = true;
        box.home = place;
        boxes_.push_back(box);
    }
    status_.loaded = static_cast<int>(boxes_.size());
    makeBoxes_ = !boxes_.empty();
    if (status_.loaded < status_.wanted)
    {
        LOG_WARNING(logging::LogCategory::App, "cargo: the zone at ({:.0f}, {:.0f}) has open water ({:.0f} m deep) for {} of {} box(es): the rest are not there to salvage",
                    from_.centre.x, from_.centre.z, kSalvageDepth, status_.loaded, status_.wanted);
    }
    else { LOG_INFO(logging::LogCategory::App, "cargo: {} box(es) laid on the water", status_.loaded); }
    Refresh();
}

void CargoSystem::TakeBoat(const physics::VesselHull& hull)
{
    boat_ = hull.object;
    slots_ = hull.settings ? CargoSlots(*hull.settings) : std::vector<Math::float3>();
    status_.slots = static_cast<int>(slots_.size());
    status_.boat = hull.object ? BoatKindOf(hull.object->GetGeometryPath()) : std::string();
    watch_ = CargoWatch{};
    still_ = 0.0f;
}

std::vector<bool> CargoSystem::FilledSlots() const
{
    std::vector<bool> filled(slots_.size(), false);
    for (const Box& box : boxes_)
    {
        if (box.slot >= 0 && static_cast<std::size_t>(box.slot) < filled.size()) { filled[static_cast<std::size_t>(box.slot)] = true; }
    }
    return filled;
}

void CargoSystem::Disarm()
{
    std::size_t gone = 0;
    for (const Box& box : boxes_)
    {
        if (box.object)
        {
            remove_.push_back(box.object); // the next hand-over takes them out together (one GPU wait)
            ++gone;
        }
    }
    const bool was = status_.phase != CargoStatus::Phase::Idle;
    Reset();
    if (was || gone > 0) { LOG_INFO(logging::LogCategory::App, "cargo: the job is over -- {} box(es) leave the world at the next hand-over", gone); }
}

void CargoSystem::Reset()
{
    status_ = CargoStatus{};
    boat_ = nullptr;
    slots_.clear();
    boxes_.clear();
    watch_ = CargoWatch{};
    still_ = 0.0f;
    makeBoxes_ = false;
    findPlaces_ = false;
    Refresh();
}

void CargoSystem::Refresh()
{
    status_.held = 0;
    status_.afloat = 0;
    status_.objects = static_cast<int>(remove_.size());
    for (const Box& box : boxes_)
    {
        status_.held += box.slot >= 0 ? 1 : 0;
        status_.afloat += box.afloat ? 1 : 0;
        status_.objects += box.object ? 1 : 0;
    }
}

void CargoSystem::Step(const std::vector<physics::VesselHull>& hulls, const std::vector<Math::float3>& afloatAt, float deltaTime)
{
    seconds_ += deltaTime;
    const physics::VesselHull* helm = nullptr;
    const physics::VesselHull* carrier = nullptr;
    for (const physics::VesselHull& hull : hulls)
    {
        if (hull.atHelm)
        {
            trace_.Push(SampleHull(hull, n_++, seconds_));
            helm = &hull;
        }
        if (boat_ && hull.object == boat_) { carrier = &hull; }
    }
    helmKnown_ = helm != nullptr;
    if (helm) { helmAt_ = helm->position; }
    status_.inZone = false;
    status_.note.clear();
    const auto stillIn = [&](const levelzone::Footprint& zone) {
        if (!helm || !levelzone::Contains(zone, helm->position)) { still_ = 0.0f; return false; }
        status_.inZone = true;
        still_ = std::fabs(helm->speed) < kCargoStill ? still_ + deltaTime : 0.0f;
        return true;
    };

    // The limit of a box in the water (§0.6): carried too far, or under the world, it comes back to where it went in -- once
    // each time it gets there (the pose a return gives is a frame or two later's).
    const float killY = physics::GameSettings().killY;
    for (std::size_t i = 0; i < boxes_.size() && i < afloatAt.size(); ++i)
    {
        Box& box = boxes_[i];
        const Math::float3& at = afloatAt[i];
        const bool away = box.afloat && !box.shedNow && (at.y < killY || std::hypot(at.x - box.home.x, at.z - box.home.z) > CargoRuleRef().stray);
        if (away && !box.away)
        {
            box.returnNow = true;
            ++status_.returned;
            LOG_INFO(logging::LogCategory::App, "cargo: a box at ({:.0f}, {:.0f}, {:.0f}) comes back to where it went into the water ({:.0f}, {:.0f})", at.x, at.y, at.z,
                     box.home.x, box.home.z);
        }
        box.away = away;
    }

    if (status_.phase == CargoStatus::Phase::Waiting && status_.salvage)
    {
        // A boat's helm comes for them: into their zone, or beside one that drifted out of it. From then the clock runs.
        bool beside = false;
        for (std::size_t i = 0; helm && i < boxes_.size() && i < afloatAt.size(); ++i) { beside = beside || (boxes_[i].afloat && NearHull(*helm, afloatAt[i])); }
        status_.inZone = helm && levelzone::Contains(from_, helm->position);
        if (!findPlaces_ && boxes_.empty()) { status_.note = "NO OPEN WATER FOR ITS BOXES"; }
        else if (!boxes_.empty() && (status_.inZone || beside))
        {
            if (!helm->settings || CargoSlotCount(*helm->settings) == 0) { status_.note = "THIS BOAT TAKES NO CARGO"; }
            else
            {
                TakeBoat(*helm);
                carrier = helm;
                status_.phase = CargoStatus::Phase::Loaded;
                LOG_INFO(logging::LogCategory::App, "cargo: {} ({} slot(s)) comes for the {} box(es) afloat", status_.boat, status_.slots, status_.afloat);
            }
        }
    }
    else if (status_.phase == CargoStatus::Phase::Waiting)
    {
        if (stillIn(from_))
        {
            const int slots = helm->settings ? CargoSlotCount(*helm->settings) : 0;
            if (slots == 0)
            {
                status_.note = "THIS BOAT TAKES NO CARGO";
                still_ = 0.0f;
            }
            else if (still_ >= kCargoStillSeconds)
            {
                TakeBoat(*helm);
                status_.loaded = std::min(status_.wanted, slots);
                boxes_.assign(static_cast<std::size_t>(status_.loaded), Box{});
                for (int i = 0; i < status_.loaded; ++i) { boxes_[static_cast<std::size_t>(i)].slot = i; }
                makeBoxes_ = true;
                status_.phase = CargoStatus::Phase::Loaded;
                LOG_INFO(logging::LogCategory::App, "cargo: {} of {} box(es) loaded on {} ({} slot(s))", status_.loaded, status_.wanted, status_.boat, slots);
            }
        }
    }
    else if (status_.phase == CargoStatus::Phase::Loaded)
    {
        Refresh();
        if (status_.salvage && helm && helm != carrier && status_.held == 0)
        {
            // Nothing aboard: the salvage is whichever boat's is at the helm (a box shed this frame still leaves the old one's slot).
            const bool leaving = std::any_of(boxes_.begin(), boxes_.end(), [](const Box& box) { return box.shedNow; });
            if (!helm->settings || CargoSlotCount(*helm->settings) == 0) { status_.note = "THIS BOAT TAKES NO CARGO"; }
            else if (!leaving)
            {
                TakeBoat(*helm);
                carrier = helm;
                LOG_INFO(logging::LogCategory::App, "cargo: {} ({} slot(s)) goes on with the {} box(es) afloat", status_.boat, status_.slots, status_.afloat);
            }
        }
        bool taking = false; // a box is being taken up this second: the hand-over waits for it
        if (carrier && carrier->settings)
        {
            // The rule, on the carrying boat whoever is at its helm.
            const HullFrame frame = FrameOf(*carrier);
            const float peak = watch_.peak; // the slam rising until this frame: what a Slam judged
            const CargoLoss loss = CargoHolds(watch_, carrier->slamUncapped, PlaningShare(*carrier->settings, carrier->speed), TiltOf(*carrier), deltaTime, CargoRuleRef());
            if (loss != CargoLoss::None)
            {
                const float lowSide = frame.starboard.y < 0.0f ? 1.0f : -1.0f;
                const int slot = CargoShedSlot(*carrier->settings, FilledSlots(), lowSide);
                for (Box& box : boxes_)
                {
                    if (slot < 0 || box.slot != slot) { continue; }
                    const float side = CargoSlotSide(*carrier->settings, slots_[static_cast<std::size_t>(slot)]);
                    box.side = side != 0.0f ? side : lowSide;
                    box.shedFrom = slot;
                    box.slot = -1;
                    box.afloat = true;
                    box.shedNow = true;
                    box.pickNow = false;
                    box.nearSeconds = 0.0f;
                    box.home = DropPlace(*carrier, slots_[static_cast<std::size_t>(slot)], box.side).position;
                    box.away = box.returnNow = false;
                    ++status_.shed;
                    Refresh();
                    LOG_INFO(logging::LogCategory::App, "cargo: a box over the {} side ({}: slam peak on the plane {:.2f} of the weight, tilt {:.0f} deg, {:.1f} m/s) -- {} of {} aboard",
                             box.side > 0.0f ? "starboard" : "port", CargoLossName(loss), peak, TiltOf(*carrier), carrier->speed, status_.held, status_.loaded);
                    break;
                }
            }
            // A box afloat within reach of the boat while it lies still goes back into a free slot (no key: E at the helm
            // is "leave the helm").
            const bool still = std::fabs(carrier->speed) < kCargoStill;
            for (std::size_t i = 0; i < boxes_.size(); ++i)
            {
                Box& box = boxes_[i];
                if (!box.afloat || i >= afloatAt.size()) { box.nearSeconds = 0.0f; continue; }
                box.nearSeconds = still && NearHull(*carrier, afloatAt[i]) ? box.nearSeconds + deltaTime : 0.0f;
                if (box.nearSeconds <= 0.0f) { continue; }
                const std::vector<bool> filled = FilledSlots();
                const auto freeSlot = std::find(filled.begin(), filled.end(), false);
                if (freeSlot == filled.end())
                {
                    status_.note = "NO ROOM ABOARD FOR IT";
                    continue;
                }
                taking = true;
                if (box.nearSeconds < kCargoStillSeconds) { continue; }
                box.slot = static_cast<int>(freeSlot - filled.begin());
                box.afloat = false;
                box.pickNow = !box.shedNow; // shed and taken back before a hand-over (a check's frames): it never left
                box.shedNow = false;
                box.launch = false;
                box.nearSeconds = 0.0f;
                box.away = box.returnNow = false;
                Refresh();
                LOG_INFO(logging::LogCategory::App, "cargo: a box picked up off the water into slot {} -- {} of {} aboard", box.slot, status_.held, status_.loaded);
            }
        }
        // Handed over: the carrying boat at the helm, still in `to`, with a box aboard -- an empty boat there hands over
        // nothing: the job goes on, its boxes afloat to be taken up (or J J).
        Refresh();
        const bool inTo = helm && helm == carrier && stillIn(to_);
        if (inTo && taking) { still_ = 0.0f; }
        if (inTo && status_.held == 0)
        {
            status_.note = "NOTHING ABOARD TO HAND OVER";
            still_ = 0.0f;
        }
        else if (inTo && still_ >= kCargoStillSeconds)
        {
            Refresh();
            status_.delivered = status_.held;
            status_.phase = CargoStatus::Phase::Delivered;
            LOG_INFO(logging::LogCategory::App, "cargo: {} of {} box(es) handed over ({} shed on the way, {} still afloat)", status_.delivered, status_.wanted,
                     status_.shed, status_.afloat);
        }
        else if (helm != carrier) { still_ = 0.0f; }
    }
    status_.stillSeconds = still_;
    Refresh();
    status_.afloatAt.clear();
    for (std::size_t i = 0; i < boxes_.size() && i < afloatAt.size(); ++i)
    {
        if (boxes_[i].afloat) { status_.afloatAt.push_back(afloatAt[i]); }
    }
}

std::string CargoSystem::StatusJson() const
{
    const CargoStatus& s = status_;
    char text[640];
    std::snprintf(text, sizeof(text),
                  ",\"cargo\":{\"phase\":\"%s\",\"salvage\":%s,\"wanted\":%d,\"slots\":%d,\"loaded\":%d,\"held\":%d,\"afloat\":%d,\"shed\":%d,\"returned\":%d,"
                  "\"delivered\":%d,\"boat\":\"%s\","
                  "\"inZone\":%s,\"still\":%.2f,\"note\":\"%s\",\"objects\":%d,\"rule\":{\"slam\":%.3f,\"tiltDeg\":%.1f,\"tiltSeconds\":%.2f,\"stray\":%.1f}}",
                  CargoPhaseName(s.phase), s.salvage ? "true" : "false", s.wanted, s.slots, s.loaded, s.held, s.afloat, s.shed, s.returned, s.delivered, s.boat.c_str(),
                  s.inZone ? "true" : "false", s.stillSeconds, s.note.c_str(), s.objects, CargoRuleRef().slam, CargoRuleRef().tiltDeg, CargoRuleRef().tiltSeconds, CargoRuleRef().stray);
    std::string out(text);
    out.pop_back(); // the block's closing brace: the boxes afloat go in before it
    out += ",\"afloatAt\":[";
    for (std::size_t i = 0; i < s.afloatAt.size(); ++i)
    {
        char at[64];
        std::snprintf(at, sizeof(at), "%s[%.2f,%.2f,%.2f]", i ? "," : "", s.afloatAt[i].x, s.afloatAt[i].y, s.afloatAt[i].z);
        out += at;
    }
    out += "]}";
    return out;
}

std::string CargoSystem::HistoryJson(int rows) const
{
    if (!inSession_ || rows <= 0) { return {}; }
    std::vector<HullSample> newest(std::min<std::size_t>(static_cast<std::size_t>(rows), HullTrace::kRows));
    const std::size_t n = trace_.Newest(newest.data(), newest.size());
    std::string out = ",\"hullHistory\":{\"columns\":[\"n\",\"seconds\",\"speed\",\"throttle\",\"rudder\",\"impact\",\"tiltDeg\",\"rollDeg\","
                      "\"pitchDeg\",\"lateralG\",\"immersion\",\"slamUncapped\",\"heave\",\"planing\"],\"rows\":[";
    char row[256];
    for (std::size_t i = 0; i < n; ++i)
    {
        const HullSample& s = newest[i];
        std::snprintf(row, sizeof(row), "%s[%u,%.4f,%.3f,%.3f,%.3f,%.4f,%.3f,%.3f,%.3f,%.4f,%.3f,%.4f,%.3f,%.4f]", i ? "," : "", s.n, s.seconds,
                      s.speed, s.throttle, s.rudder, s.impact, s.tiltDeg, s.rollDeg, s.pitchDeg, s.lateralG, s.immersion, s.slamUncapped,
                      s.heave, s.planing);
        out += row;
    }
    out += "]}";
    return out;
}
} // namespace game
