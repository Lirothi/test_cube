#include "vfx/VesselSpray.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>

#include "core/logging/Log.h"
#include "ocean/BuoyancyLayout.h"
#include "physics/PhysicsWorld.h"
#include "rendering/renderables/RuntimeObjects.h" // R13.1: the hand-over's road (Scene before)
#include "vfx/ParticleEmitterObject.h"
#include "vfx/ParticlePresets.h"

namespace vfx
{
namespace
{
    constexpr const char* kSheetPreset = "data/particles/boat_spray_sheet.json";
    constexpr const char* kMistPreset = "data/particles/boat_spray_mist.json";
    // Below the first the hull pushes the water aside without throwing it (the bow wave's curl); from the second on the
    // spray is whole -- a planing hull's.
    constexpr float kSpraySpeedOn = 3.0f;
    constexpr float kSpraySpeedFull = 12.0f;
    // The mist is the sheet torn to dust, a fast hull's: at 6 m/s a puff alone hung by the yacht as a grey smudge
    // (2026-12-23).
    constexpr float kMistSpeedOn = 8.0f;
    constexpr float kMistSpeedFull = 14.0f;
    // Where along the waterline the spray leaves: a share of its length aft of the stem (the forward part, where the
    // spray root of a planing hull meets the chine).
    constexpr float kRootFore = 0.05f;
    constexpr float kRootAft = 0.35f;
    // The spray by the hull's immersion: none under the first (in the air), whole from the second (smoothstep).
    constexpr float kSprayWetFrom = 0.02f;
    constexpr float kSprayWetFull = 0.25f;
    // A slam into a wave (VesselState::impact, a share of the weight) over this throws a burst; drops (clumps) a side and
    // mist puffs a side per unit of it, thrown wider and higher than the running spray.
    constexpr float kSlamOn = 0.15f;
    constexpr float kSlamSheet = 250.0f;
    constexpr float kSlamMist = 30.0f;
    constexpr float kSlamMistOn = 0.4f; // and none under this: a few puffs alone are smudges
    // The breaking bow wave's fronts (ocean/OceanWake: the wake's two foam arms) leave the waterline at the spray's
    // root, this far outside it (m).
    constexpr float kBowRootOut = 0.2f;

    Math::float3 Normalized(const Math::float3& v)
    {
        const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return len > 1.0e-6f ? v * (1.0f / len) : Math::float3(0.0f, 1.0f, 0.0f);
    }

    Math::float3 CrossOf(const Math::float3& a, const Math::float3& b)
    {
        return Math::float3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
    }
}

VesselSpray::Root VesselSpray::FindRoot(const buoyancy::HullFootprint& footprint, int side)
{
    Root root;
    const int along = footprint.along;
    const int across = footprint.across;
    if (!footprint.Valid() || along <= 1 || across <= 1) { return root; }
    auto wet = [&](int column, int row) { return footprint.depth[static_cast<size_t>(row) * along + column] > 0.0f; };
    int stem = -1;
    int stern = along;
    for (int column = 0; column < along; ++column)
    {
        for (int row = 0; row < across; ++row)
        {
            if (wet(column, row))
            {
                stem = std::max(stem, column);
                stern = std::min(stern, column);
                break;
            }
        }
    }
    if (stem < 0 || stem <= stern) { return root; }
    const int length = stem - stern + 1;
    // The outer edge of the wet cells at a column, on this side (port +v, starboard -v); false if the column is dry.
    auto edge = [&](int column, float& v) {
        if (side == 0)
        {
            for (int row = across - 1; row >= 0; --row)
            {
                if (wet(column, row)) { v = footprint.v0 + static_cast<float>(row + 1) * footprint.cellV; return true; }
            }
        }
        else
        {
            for (int row = 0; row < across; ++row)
            {
                if (wet(column, row)) { v = footprint.v0 + static_cast<float>(row) * footprint.cellV; return true; }
            }
        }
        return false;
    };
    const int fore = std::clamp(stem - static_cast<int>(std::lround(kRootFore * length)), stern, stem);
    const int aft = std::clamp(stem - static_cast<int>(std::lround(kRootAft * length)), stern, stem);
    if (!edge(fore, root.v0) || !edge(aft, root.v1)) { return root; }
    root.u0 = footprint.u0 + (static_cast<float>(fore) + 0.5f) * footprint.cellU;
    root.u1 = footprint.u0 + (static_cast<float>(aft) + 0.5f) * footprint.cellU;
    root.length = static_cast<float>(length) * footprint.cellU;
    root.valid = true;
    return root;
}

bool VesselSpray::Create(RuntimeObjects& objects, Set& set)
{
    // R13.1: into the world through the hand-over's road (its one upload batch, sent once the hand-over's objects are
    // made) -- the boat's own batch and GPU wait before.
    bool ok = true;
    auto make = [&](const char* preset, uint32_t seed) -> ParticleEmitterObject* {
        nlohmann::json j = nlohmann::json::object();
        j["preset"] = preset;
        EmitterDesc desc = ResolveEmitterDesc(j);
        desc.seed = seed;
        desc.spawnRate = 0.0f;
        auto emitter = std::make_unique<ParticleEmitterObject>(desc);
        ParticleEmitterObject* raw = emitter.get();
        // R13.3: an effect of the world -- kept for the next boat that comes, Play or not (its set is taken over).
        if (!objects.Spawn(std::move(emitter), RuntimeObjects::Lifetime::World)) { ok = false; return nullptr; }
        return raw;
    };
    const uint32_t base = static_cast<uint32_t>(sets_.size()) * 16u + 7u;
    for (int side = 0; side < 2; ++side)
    {
        set.sheet[side] = make(kSheetPreset, base + static_cast<uint32_t>(side));
        set.mist[side] = make(kMistPreset, base + 2u + static_cast<uint32_t>(side));
    }
    for (int k = 0; k < 4; ++k)
    {
        set.sheetAlpha[k] = set.sheet[0] ? set.sheet[0]->Desc().colorKeys[k].w : 0.0f;
        set.mistAlpha[k] = set.mist[0] ? set.mist[0]->Desc().colorKeys[k].w : 0.0f;
    }
    if (set.sheet[0]) { set.sheetSize[0] = set.sheet[0]->Desc().sizeStart; set.sheetSize[1] = set.sheet[0]->Desc().sizeEnd; }
    if (set.mist[0]) { set.mistSize[0] = set.mist[0]->Desc().sizeStart; set.mistSize[1] = set.mist[0]->Desc().sizeEnd; }
    if (ok) { LOG_INFO(logging::LogCategory::Vfx, "vessel spray: emitters for boat {} (made)", sets_.size()); }
    else
    {
        // Tried again every frame the boat is seen (Sync): one line in five seconds, not one a frame -- with the hand-over's
        // road refusing (R13.1's control) the spray wrote 47088 in a minute.
        LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Vfx,
                              "vessel spray: emitters for boat {} (FAILED; tried again while it is seen)", sets_.size());
    }
    return ok;
}

bool VesselSpray::BowWaveOf(const void* vessel, Math::float2 (&roots)[2], float& share, float& length) const
{
    for (const Set& set : sets_)
    {
        if (set.vessel != vessel) { continue; }
        roots[0] = set.bowRoot[0];
        roots[1] = set.bowRoot[1];
        share = set.bowShare;
        length = set.bowLength;
        return true;
    }
    share = 0.0f;
    length = 0.0f;
    return false;
}

void VesselSpray::Sync(RuntimeObjects& objects, const std::vector<physics::VesselHull>& hulls, const SprayParams& params)
{
    sheetAlive_ = sheetCapacity_ = mistAlive_ = mistCapacity_ = 0u;
    hullEntries_ = 0u;
    for (Set& set : sets_)
    {
        set.seen = false;
        for (int side = 0; side < 2; ++side)
        {
            if (set.sheet[side]) { sheetAlive_ += set.sheet[side]->AliveCount(); sheetCapacity_ += set.sheet[side]->Desc().maxParticles; }
            if (set.mist[side]) { mistAlive_ += set.mist[side]->AliveCount(); mistCapacity_ += set.mist[side]->Desc().maxParticles; }
            if (set.sheet[side]) { hullEntries_ += set.sheet[side]->HullEntries(); }
            if (set.mist[side]) { hullEntries_ += set.mist[side]->HullEntries(); }
        }
    }
    rate_ = 0.0f;
    sheetRate_ = 0.0f;
    for (const physics::VesselHull& hull : hulls)
    {
        if (!hull.object || !hull.settings) { continue; }
        auto it = std::find_if(sets_.begin(), sets_.end(), [&](const Set& s) { return s.vessel == hull.object; });
        if (it == sets_.end())
        {
            // A boat gone from the world (a race's own, taken out after it) leaves its emitters: a new boat takes them over,
            // or every race would add four.
            it = std::find_if(sets_.begin(), sets_.end(), [&](const Set& s)
            {
                return std::none_of(hulls.begin(), hulls.end(), [&s](const physics::VesselHull& h) { return h.object == s.vessel; });
            });
            if (it != sets_.end())
            {
                it->vessel = hull.object;
                it->footprint = nullptr; // its roots found afresh on this hull
            }
        }
        if (it == sets_.end())
        {
            Set set;
            set.vessel = hull.object;
            if (!Create(objects, set)) { continue; }
            sets_.push_back(set);
            it = sets_.end() - 1;
        }
        Set& set = *it;
        set.seen = true;
        const std::shared_ptr<const buoyancy::HullFootprint> footprint = buoyancy::ResolveFootprint(
            hull.object->GetGeometryPath(), Math::float2(hull.settings->forward.x, hull.settings->forward.z), hull.settings->draft);
        if (footprint.get() != set.footprint)
        {
            set.footprint = footprint.get();
            for (int side = 0; side < 2; ++side) { set.side[side] = footprint ? FindRoot(*footprint, side) : Root{}; }
        }

        // The model's (u along its forward, v across, the waterline's height) in the world, as the frame draws the hull.
        const Math::float3 forward = Normalized(hull.forward);
        const Math::float3 up = Normalized(hull.up);
        const Math::float3 across = Normalized(CrossOf(forward, up)); // +v: the model's v is -x for a forward of +z
        const float scale = (hull.scale.x + hull.scale.y + hull.scale.z) / 3.0f;
        auto world = [&](float u, float v) {
            return hull.position + (forward * u + across * v + up * hull.settings->draft) * scale;
        };
        const float speed = std::max(hull.speed, 0.0f);
        // A hull in the air throws nothing: the spray is water the hull meets (VesselState::immersion, 1 = as deep as at
        // rest; a planing hull sits at a fraction of it, a hull off a crest at 0). Its slam on landing is the burst below.
        const float wet = std::clamp((hull.immersion - kSprayWetFrom) / (kSprayWetFull - kSprayWetFrom), 0.0f, 1.0f);
        // The bow in the water (the wake's foam arms take it whatever spray.enabled says, and gate by the hull's speed
        // themselves: OceanRenderConfig::wakeBowSpeedFull).
        const float bowShare = wet * wet * (3.0f - 2.0f * wet);
        const float share = params.enabled
            ? std::clamp((speed - kSpraySpeedOn) / (kSpraySpeedFull - kSpraySpeedOn), 0.0f, 1.0f) * bowShare : 0.0f;
        const Math::float3 hullVelocity = forward * speed;
        // A slam: its rise past kSlamOn throws a burst this frame (the physics fades it, so a rise is a new one).
        const float impact = std::max(hull.impact, 0.0f);
        const float slam = (params.enabled && impact > kSlamOn && impact > set.lastImpact + 0.05f)
            ? std::min(impact, 2.0f) * std::max(params.slam, 0.0f) : 0.0f;
        set.lastImpact = impact;
        if (slam > 0.0f) { ++bursts_; }
        for (int side = 0; side < 2; ++side)
        {
            const Root& root = set.side[side];
            const Math::float3 outward = across * (side == 0 ? 1.0f : -1.0f);
            // On the hull's waterline across, at the water's surface under the hull up: the spray leaves the water there,
            // whatever the hull's heave and trim (the draft line rides 0.5 m over the sea when the hull leaves a crest).
            Math::float3 a = root.valid ? world(root.u0, root.v0) : hull.position;
            Math::float3 b = root.valid ? world(root.u1, root.v1) : hull.position;
            a.y = hull.waterHeight;
            b.y = hull.waterHeight;
            // The root's own motion: the hull's at its middle, v + w x r -- in a turn the bow swings in and the hull slips
            // sideways. The side moving INTO the water pushes it out at least that fast: without it the hull ran into the
            // drops it had just thrown on the turn's inside and they crossed it (owner, 2026-11-09: "particles fly through
            // the boat in turns"); the side moving away leaves them as they are.
            const Math::float3 r = (a + b) * 0.5f - hull.position;
            const Math::float3 w = hull.angularVelocity;
            const Math::float3 rootVelocity = hull.velocity + Math::float3(w.y * r.z - w.z * r.y, w.z * r.x - w.x * r.z, w.x * r.y - w.y * r.x);
            const float sideways = rootVelocity.x * outward.x + rootVelocity.z * outward.z;
            const Math::float3 pushed = Math::float3(outward.x, 0.0f, outward.z) * (vfx::g_spraySidePush_game ? std::max(sideways, 0.0f) : 0.0f);
            // A drop leaves the water the hull pushes aside: outward and up, with a little of the hull's way.
            const float out = std::max(params.out, 0.0f);
            const float rise = std::max(params.up, 0.0f);
            // A slam's frame throws higher and wider: the water a bow drives into is thrown up, not only aside (at least
            // 4 m/s up, the hull at rest in a sea included).
            // The boat's own spray size (VesselSettings::sprayScale): the sprites times it, the throw times its root.
            const float sprayScale = std::clamp(hull.settings->sprayScale, 0.1f, 4.0f);
            const float throwSpeed = (slam > 0.0f ? std::max(speed * std::sqrt(out * out + rise * rise), 4.0f) * 1.3f
                                                  : speed * std::sqrt(out * out + rise * rise)) * std::sqrt(sprayScale);
            const Math::float3 direction = slam > 0.0f ? Normalized(outward * out + up * std::max(rise, out))
                                                       : Normalized(outward * out + up * rise);
            auto drive = [&](ParticleEmitterObject* emitter, const float (&alpha)[4], const float (&size)[2], float rate,
                             float speedLo, float speedHi, const Math::float3& dir, float burst, float fadeScale) {
                if (!emitter) { return; }
                EmitterDesc& d = emitter->DescRef();
                d.sizeStart = size[0] * sprayScale;
                d.sizeEnd = size[1] * sprayScale;
                emitter->SetPosition(a);
                d.lineOffset = b - a;
                d.coneDir = dir;
                d.speedMin = throwSpeed * speedLo;
                d.speedMax = throwSpeed * speedHi;
                d.baseVelocity = hullVelocity * params.forward + pushed;
                d.emitterVelocity = rootVelocity; // a birth u into the frame starts where the root was then
                d.killBelowY = hull.waterHeight;
                d.collideHulls = true; // a drop that meets a hull (its own, another's) is spent on it (ocean/WaterMask's columns)
                d.spawnRate = root.valid ? rate * share : 0.0f;
                // The look: the albedo, the presets' alpha keys times the opacity, the sun's forward share.
                const float opacity = std::max(params.opacity, 0.0f);
                for (int k = 0; k < 4; ++k)
                {
                    d.colorKeys[k] = Math::float4(params.color.x, params.color.y, params.color.z, std::min(alpha[k] * opacity, 1.0f));
                }
                d.forwardScatter = std::clamp(params.forwardScatter, 0.0f, 1.0f);
                d.litFlat = std::clamp(params.foamLight, 0.0f, 1.0f);
                // The soft fade against the depth WITH the water (DirectPassInputs::particleDepthWater): no hard line where a sprite
                // crosses the sea. The mist's puffs are ~2.5x the drops.
                d.softFade = std::max(params.softFade, 0.0f) * fadeScale;
                if (root.valid && burst > 0.0f) { emitter->AddBurst(burst); }
                rate_ += d.spawnRate;
            };
            const float sheetRate = set.sheet[side] ? set.sheet[side]->Desc().maxParticles / std::max(set.sheet[side]->Desc().lifetimeMax, 0.1f) : 0.0f;
            const float mistRate = set.mist[side] ? set.mist[side]->Desc().maxParticles / std::max(set.mist[side]->Desc().lifetimeMax, 0.1f) : 0.0f;
            // The presets' capacity over their longest life is the most a side can keep alive: the knob scales under it.
            drive(set.sheet[side], set.sheetAlpha, set.sheetSize, sheetRate * std::clamp(params.rate, 0.0f, 1.0f), 0.6f, 1.15f,
                  direction, slam * kSlamSheet, 1.0f);
            const float mistShare = std::clamp((speed - kMistSpeedOn) / (kMistSpeedFull - kMistSpeedOn), 0.0f, 1.0f);
            drive(set.mist[side], set.mistAlpha, set.mistSize, mistRate * mistShare * std::clamp(params.rate * params.mist, 0.0f, 1.0f),
                  0.2f, 0.5f, Normalized(outward * 0.6f + up * 0.8f),
                  slam > kSlamMistOn ? slam * kSlamMist * std::max(params.mist, 0.0f) : 0.0f, 2.5f);
            sheetRate_ += set.sheet[side] ? set.sheet[side]->Desc().spawnRate : 0.0f;
            // Where this side's breaking bow wave leaves the waterline: the root's fore end, just outside it.
            const Math::float3 fore = (root.valid ? world(root.u0, root.v0) : hull.position) + outward * (kBowRootOut * scale);
            set.bowRoot[side] = Math::float2(fore.x, fore.z);
        }
        const bool sides = set.side[0].valid && set.side[1].valid;
        set.bowShare = sides ? bowShare : 0.0f;
        set.bowLength = sides ? set.side[0].length * scale : 0.0f;
    }
    for (Set& set : sets_)
    {
        if (set.seen) { continue; }
        set.bowShare = 0.0f;
        for (int side = 0; side < 2; ++side)
        {
            if (set.sheet[side]) { set.sheet[side]->DescRef().spawnRate = 0.0f; }
            if (set.mist[side]) { set.mist[side]->DescRef().spawnRate = 0.0f; }
        }
    }
}
} // namespace vfx
