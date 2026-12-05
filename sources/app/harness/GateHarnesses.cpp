#include "app/harness/GateHarnesses.h"

#include "app/BootOptions.h"
#include "app/diagnostics/RtAudit.h"
#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "app/settings/Scalability.h"
#include "core/Helpers.h" // GetTimeSeconds
#include "core/logging/Log.h"
#include "rhi/MemGates.h"
#include "rendering/core/Renderer.h"
#include "core/threading/ThreadRole.h"
#include "rendering/lighting/LightGrid.h"
#include "rendering/lighting/LightGridSettings.h"
#include "rendering/lighting/LightManager.h"
#include "rendering/lighting/WorldLightGrid.h"
#include "rendering/view/Camera.h"
#include "shaders/shared/shader_types.h"
#include "shaders/shared/light_grid.h" // LIGHT_GRID_WALK_ALL, the counters' slots, the arms

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

namespace harness
{
void MemGateHarness::OnFrame(FrameContext& ctx)
{
    // Riding a --scene-stress, the readout's end does not end the churn (the stress's own loop never read it).
    if (memgate::OnFrameEnd(ctx.renderer.GetDevice(), GetTimeSeconds()) && !Boot().harness.sceneStress)
    {
        ctx.running = false; // the readout's verdict is in; main returns its exit code
    }
}

int MemGateHarness::Verdict() const { return memgate::ExitCode(); }

void RtAuditHarness::OnFrame(FrameContext& ctx)
{
    // Riding a --scene-stress, the audit ends with the churn (the stress's Final_ calls Finished(now)), not on its clock.
    if (Boot().harness.sceneStress) { return; }
    if (rtaudit::Finished(GetTimeSeconds()))
    {
        ctx.running = false; // the audit's verdict is in; main returns its exit code
    }
}

int RtAuditHarness::Verdict() const { return rtaudit::ExitCode(); }

namespace
{
    // The knob reader the check was given (ScalabilityCheckHarness): the moved code below calls it by its old name.
    ScalabilityCheckHarness::ReadSetting g_readSetting;
    bool ReadSweepValue(Scene& scene, const SceneRenderSettings& rs, const std::string& name, float& out)
    {
        return g_readSetting && g_readSetting(scene, rs, name, out);
    }
}

// "--scalability-check" (docs/scalability_plan.md §8.1, §8.2): in the running game, from an unmanaged start with the
// level's own values, every level (Low .. Ultra, the render resolution with it) is applied and every knob of every
// group read back against what the table asks -- a ceiling against the level's own value; then the level is loaded
// again at Low and the ceilings must hold over the reloaded values; then the start is restored. One line per
// mismatch and the verdict `scalability check: PASS|FAIL` in the session log. Returns true when it is done.
struct ScalabilityCheck
{
    int frame = 0;
    int phase = 0;
    int waitUntil = 0;
    int loadsAtReload = 0;
    int waitedForLoad = 0;
    int failed = 0;
    int checked = 0;
    std::vector<int> savedGroups;
    int savedResolution = -1;
    std::map<std::string, float> own; // the level's own value of every content knob, and every knob's start value
};

void ScalabilityCheckCell(ScalabilityCheck& c, Scene& scene, const SceneRenderSettings& rs, const settings::ScalabilityCell& cell,
                          const std::string& where)
{
    const settings::Scalability& s = settings::TheScalability();
    for (const auto& [name, op] : cell)
    {
        if (s.Pins().count(name)) { continue; }
        float expected = op.value;
        const auto own = c.own.find(name);
        const float base = own != c.own.end() ? own->second : 0.0f;
        switch (op.kind)
        {
        case settings::ScalabilityOp::Kind::Level: expected = base; break;
        case settings::ScalabilityOp::Kind::Max: expected = std::min(base, op.value); break;
        case settings::ScalabilityOp::Kind::Min: expected = std::max(base, op.value); break;
        default: break;
        }
        float actual = 0.0f;
        ++c.checked;
        if (!ReadSweepValue(scene, rs, name, actual))
        {
            ++c.failed;
            LOG_ERROR(logging::LogCategory::App, "scalability check: {} {}: cannot be read", where, name);
        }
        else if (std::abs(actual - expected) > 1e-3f * std::max(1.0f, std::abs(expected)))
        {
            ++c.failed;
            LOG_ERROR(logging::LogCategory::App, "scalability check: {} {}: reads {} where the table asks {}{}", where, name,
                      actual, expected, op.kind == settings::ScalabilityOp::Kind::Set ? "" : " (over the level's own value)");
        }
    }
}

bool StepScalabilityCheck(ScalabilityCheck& c, Scene& scene, SceneRenderSettings& rs, Renderer& renderer, LevelManager& levels)
{
    settings::Scalability& s = settings::TheScalability();
    ++c.frame;
    if (c.frame < c.waitUntil) { return false; }
    const auto verify = [&](int level, const std::string& where)
    {
        for (const settings::ScalabilityGroup& g : s.Table().groups)
        {
            ScalabilityCheckCell(c, scene, rs, g.levels[static_cast<std::size_t>(level)], where + " sg." + g.key);
        }
        const auto& resolution = renderer.IsDlssAvailable() ? s.Table().resolutionDlss : s.Table().resolutionNative;
        ScalabilityCheckCell(c, scene, rs, resolution[static_cast<std::size_t>(level)], where + " sg.resolution");
    };
    const auto applyLevel = [&](int level, const std::string& reason)
    {
        s.SetPreset(level);
        s.SetResolutionLevel(level);
        s.Apply(reason);
        c.waitUntil = c.frame + 8; // dlss.mode and aa.renderScale land at the next frame's safe point
    };
    if (c.phase == 0)
    {
        if (c.frame < 60) { return false; } // the level settles first
        if (!s.Loaded())
        {
            LOG_ERROR(logging::LogCategory::App, "scalability check: FAIL -- the table did not load");
            Boot().harness.scalabilityCheckExit = 1;
            return true;
        }
        for (std::size_t g = 0; g < s.Table().groups.size(); ++g) { c.savedGroups.push_back(s.GroupLevel(static_cast<int>(g))); }
        c.savedResolution = s.ResolutionLevel();
        // An unmanaged start: what the level asks for, before any ceiling. A boot that applied the player's saved
        // choice capped the level's values; loading the level again gives them back.
        s.SetPreset(-1);
        s.SetResolutionLevel(-1);
        c.loadsAtReload = g_levelLoadsCompleted;
        levels.RequestLevelPathChange(std::string(levels.GetActiveLevelSourcePath()));
        c.phase = 1;
        return false;
    }
    if (c.phase == 1)
    {
        if (g_levelLoadsCompleted == c.loadsAtReload)
        {
            if (++c.waitedForLoad < 3000) { return false; } // a failed or refused reload: a FAIL, not a run that never ends
            LOG_ERROR(logging::LogCategory::App, "scalability check: FAIL -- the level reload did not finish in 3000 frames");
            Boot().harness.scalabilityCheckExit = std::max(c.failed, 1);
            return true;
        }
        c.waitedForLoad = 0;
        if (c.waitUntil == 0) { c.waitUntil = c.frame + 30; return false; }
        int differ = 0;
        for (const settings::ScalabilityKnob& k : settings::ScalabilityKnobs())
        {
            float v = 0.0f;
            if (ReadSweepValue(scene, rs, k.name, v)) { c.own[k.name] = v; }
        }
        // Ultra = today (§1 item 2): the Ultra column against the values the build starts with.
        for (const settings::ScalabilityGroup& g : s.Table().groups)
        {
            for (const auto& [name, op] : g.levels[settings::kScalabilityLevels - 1])
            {
                if (op.kind != settings::ScalabilityOp::Kind::Set) { continue; }
                const float today = c.own[name];
                if (std::abs(today - op.value) > 1e-3f * std::max(1.0f, std::abs(op.value)))
                {
                    ++differ;
                    LOG_INFO(logging::LogCategory::App, "scalability check: Ultra differs from today: sg.{} {} today {} Ultra {}",
                             g.key, name, today, op.value);
                }
            }
        }
        LOG_INFO(logging::LogCategory::App, "scalability check: Ultra against today's values: {} knob(s) differ", differ);
        applyLevel(0, "check Low");
        c.phase = 2;
        return false;
    }
    if (c.phase >= 2 && c.phase <= 5)
    {
        const int level = c.phase - 2;
        verify(level, s.Table().levelNames[static_cast<std::size_t>(level)]);
        if (level < settings::kScalabilityLevels - 1)
        {
            applyLevel(level + 1, "check " + s.Table().levelNames[static_cast<std::size_t>(level + 1)]);
            ++c.phase;
            return false;
        }
        // The level loaded again at Low: the ceilings must hold over its reloaded values.
        applyLevel(0, "check Low before a reload");
        c.loadsAtReload = g_levelLoadsCompleted;
        c.phase = 6;
        return false;
    }
    if (c.phase == 6)
    {
        c.loadsAtReload = g_levelLoadsCompleted;
        levels.RequestLevelPathChange(std::string(levels.GetActiveLevelSourcePath()));
        c.phase = 7;
        return false;
    }
    if (c.phase == 7)
    {
        if (g_levelLoadsCompleted == c.loadsAtReload)
        {
            if (++c.waitedForLoad < 3000) { return false; } // a failed or refused reload: a FAIL, not a run that never ends
            LOG_ERROR(logging::LogCategory::App, "scalability check: FAIL -- the level reload did not finish in 3000 frames");
            Boot().harness.scalabilityCheckExit = std::max(c.failed, 1);
            return true;
        }
        c.waitedForLoad = 0;
        c.waitUntil = c.frame + 30;
        c.phase = 8;
        return false;
    }
    if (c.phase == 8)
    {
        verify(0, "Low after a level reload");
        // "Not managed" puts every knob back (the menu's Cancel, the tab's Not managed): to the start's values.
        s.SetPreset(-1);
        s.SetResolutionLevel(-1);
        s.Apply("check: not managed again");
        for (const auto& [name, start] : c.own)
        {
            float now = 0.0f;
            ++c.checked;
            if (!ReadSweepValue(scene, rs, name, now) || std::abs(now - start) > 1e-3f * std::max(1.0f, std::abs(start)))
            {
                ++c.failed;
                LOG_ERROR(logging::LogCategory::App, "scalability check: not managed again: {} reads {} where it started at {}",
                          name, now, start);
            }
        }
        for (std::size_t g = 0; g < c.savedGroups.size(); ++g) { s.SetGroupLevel(static_cast<int>(g), c.savedGroups[g]); }
        s.SetResolutionLevel(c.savedResolution);
        s.Apply("check done: the start restored");
        Boot().harness.scalabilityCheckExit = c.failed;
        LOG_INFO(logging::LogCategory::App, "scalability check: {} -- {} reads, {} failed", c.failed == 0 ? "PASS" : "FAIL",
                 c.checked, c.failed);
        return true;
    }
    return true;
}

ScalabilityCheckHarness::ScalabilityCheckHarness(ReadSetting read) : check_(std::make_unique<ScalabilityCheck>())
{
    g_readSetting = std::move(read);
}

ScalabilityCheckHarness::~ScalabilityCheckHarness() = default;

bool ScalabilityCheckHarness::Wanted() const { return Boot().harness.scalabilityCheck; }

void ScalabilityCheckHarness::OnFrame(FrameContext& ctx)
{
    if (StepScalabilityCheck(*check_, ctx.scene, ctx.settings, ctx.renderer, ctx.levelManager))
    {
        Boot().harness.scalabilityCheck = false;
        ctx.running = false;
    }
}

int ScalabilityCheckHarness::Verdict() const { return Boot().harness.scalabilityCheckExit; }
}

// ---- "--light-grid-selftest" (docs/light_grid_plan.md, L1): the class's note is in GateHarnesses.h ----
namespace harness
{
namespace
{
constexpr std::uint32_t kLamps = 256u;      // the placed set: every fifth a spot
constexpr std::uint32_t kBoundaryLamps = 32u; // of them moved onto the slices' boundaries
constexpr int kSettleFrames = 12;           // frames for a change to reach the GPU's grid (hand-over, frames in flight)
constexpr int kDumpTimeoutFrames = 240;

// A fixed sequence (splitmix64): the same lamps on every machine and build.
struct Sequence
{
    std::uint64_t s = 0x4C4947485447524Eull; // "LIGHTGRN"
    double Next() // [0, 1)
    {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
    }
    double Range(double lo, double hi) { return lo + (hi - lo) * Next(); }
};

// Row vectors: p' = p * M.
Math::float3 Transform(const Math::mat4& m, double x, double y, double z)
{
    return Math::float3(static_cast<float>(x * m.m._11 + y * m.m._21 + z * m.m._31 + m.m._41),
                        static_cast<float>(x * m.m._12 + y * m.m._22 + z * m.m._32 + m.m._42),
                        static_cast<float>(x * m.m._13 + y * m.m._23 + z * m.m._33 + m.m._43));
}

// The cells as the CPU sees them: light_grid.hlsli's box and test, in double, from one frame's record.
struct CpuGrid
{
    const LightGrid::FrameParams& p;
    double DepthFromSlice(double slice) const // froxel_common.hlsli FogDepthFromSlice
    {
        return (std::exp2(slice / p.zParams.z) - p.zParams.y) / p.zParams.x;
    }
    // LightGridCellBox with `widen` for lgMargin.z.
    void Box(std::uint32_t cx, std::uint32_t cy, std::uint32_t cz, double widen, double bmin[3], double bmax[3]) const
    {
        const LightGrid::Shape& s = p.shape;
        const double w = s.width, h = s.height;
        const double px0 = double(cx * s.pixels), py0 = double(cy * s.pixels);
        const double px1 = std::min(double((cx + 1u) * s.pixels), w), py1 = std::min(double((cy + 1u) * s.pixels), h);
        const double ndcLo[2] = { px0 / w * 2.0 - 1.0, 1.0 - py1 / h * 2.0 };
        const double ndcHi[2] = { px1 / w * 2.0 - 1.0, 1.0 - py0 / h * 2.0 };
        const double off[2] = { p.proj.z, p.proj.w };
        const double scale[2] = { p.proj.x, p.proj.y };
        const double nearD = cz == 0u ? 0.0 : DepthFromSlice(cz) * (1.0 - widen);
        const double farD = DepthFromSlice(cz + 1u) * (1.0 + widen);
        for (int a = 0; a < 2; ++a)
        {
            const double lo = (ndcLo[a] - off[a]) / scale[a];
            const double hi = (ndcHi[a] - off[a]) / scale[a];
            bmin[a] = std::min(lo * nearD, lo * farD);
            bmax[a] = std::max(hi * nearD, hi * farD);
        }
        bmin[2] = nearD;
        bmax[2] = farD;
    }
};

struct CpuLamp
{
    double c[3] = {}; // view space
    double reach = 0.0;
};

bool Touches(const double bmin[3], const double bmax[3], const CpuLamp& l, double scale, double metres)
{
    if (!(l.reach > 0.0)) { return false; }
    const double r = l.reach * scale + metres;
    double d2 = 0.0;
    for (int a = 0; a < 3; ++a)
    {
        const double d = std::max(std::max(bmin[a] - l.c[a], l.c[a] - bmax[a]), 0.0);
        d2 += d * d;
    }
    return d2 < r * r;
}

const char* ArmName(int arm) { return arm == LIGHT_GRID_ARM_DROP ? "=drop" : (arm == LIGHT_GRID_ARM_EXTRA ? "=extra" : ""); }
} // namespace

bool LightGridSelfTestHarness::Wanted() const
{
    // The world arms are WorldLightGridSelfTestHarness's.
    return Boot().harness.lightGridSelftest && Boot().harness.lightGridSelftestArm < kLightGridArmWorld && phase_ != Phase::Done;
}

int LightGridSelfTestHarness::Verdict() const { return Boot().harness.lightGridSelftestExit; }

void LightGridSelfTestHarness::Finish(FrameContext& ctx, int exit)
{
    Boot().harness.lightGridSelftestExit = exit;
    lightgrid::g_selfTestArm_game = 0u;
    phase_ = Phase::Done;
    ctx.running = false;
}

void LightGridSelfTestHarness::OnFrame(FrameContext& ctx)
{
    if (!started_)
    {
        started_ = true;
        start_ = GetTimeSeconds();
        Boot().harness.lightGridSelftestExit = 2; // until the verdict: a run that ends another way did not pass
    }
    ++frames_;
    switch (phase_)
    {
    case Phase::Warmup:
        if (GetTimeSeconds() - start_ < Boot().frame.shotDelaySec) { return; }
        PlaceLamps(ctx);
        phase_ = Phase::Settle;
        frames_ = 0;
        return;
    case Phase::Settle:
        if (frames_ < kSettleFrames) { return; }
        if (!PlaceBoundaryLamps(ctx))
        {
            if (frames_ < kDumpTimeoutFrames) { return; } // the grid not made yet
            LOG_ERROR(logging::LogCategory::App, "light grid self-test{}: not judged -- the grid was never built "
                      "(lights.grid on, {} frames)", ArmName(Boot().harness.lightGridSelftestArm), frames_);
            Finish(ctx, 2);
            return;
        }
        phase_ = Phase::Boundaries;
        frames_ = 0;
        return;
    case Phase::Boundaries:
        if (frames_ < kSettleFrames) { return; }
        dumpRequest_ = lightgrid::g_dumpRequest_game + 1u;
        lightgrid::g_dumpRequest_game = dumpRequest_;
        phase_ = Phase::Dump;
        frames_ = 0;
        return;
    case Phase::Dump:
    {
        threading::WaitRenderForGame("LightGridSelfTestHarness: the dump");
        const LightGrid* grid = ctx.scene.GetLightGrid();
        const LightGrid::Dump* dump = grid ? grid->GetDump() : nullptr;
        if (dump && dump->request == dumpRequest_)
        {
            Judge(ctx);
            return;
        }
        if (frames_ >= kDumpTimeoutFrames)
        {
            LOG_ERROR(logging::LogCategory::App, "light grid self-test{}: not judged -- the grid's dump {} never came back "
                      "({} frames)", ArmName(Boot().harness.lightGridSelftestArm), dumpRequest_, frames_);
            Finish(ctx, 2);
        }
        return;
    }
    case Phase::Done:
        return;
    }
}

// The set from the fixed sequence, in and around the camera's pyramid, written as the editor writes lamps
// (EnvironmentRuntime::RebuildLights): the render half parked, the lists, the buffers grown.
void LightGridSelfTestHarness::PlaceLamps(FrameContext& ctx)
{
    threading::ParkRenderForGame("LightGridSelfTestHarness: the lamps");
    LightManager& lm = ctx.scene.GetLightManager();
    const Camera& camera = ctx.scene.CameraRef();
    const Math::mat4& invView = camera.GetInvViewMatrix();
    const Math::mat4& proj = camera.GetProjMatrixNoJitter();
    const double tanX = 1.0 / std::max(static_cast<double>(proj.m._11), 1.0e-6);
    const double tanY = 1.0 / std::max(static_cast<double>(proj.m._22), 1.0e-6);
    const double nearZ = std::max(static_cast<double>(camera.GetZNear()), 0.01);

    firstPoint_ = static_cast<std::uint32_t>(lm.PointLights().size());
    firstSpot_ = static_cast<std::uint32_t>(lm.SpotLights().size());
    Sequence seq;
    for (std::uint32_t k = 0u; k < kLamps; ++k)
    {
        // The first: the arms' lamp, a point 6 m ahead, 4 m of reach -- it lights pixels at every depth the verify pass
        // samples there.
        const bool arms = k == 0u;
        const double z = arms ? 6.0 : nearZ + (60.0 - nearZ) * seq.Next() * seq.Next(); // denser near the camera
        const double sx = arms ? 0.0 : seq.Range(-1.2, 1.2) * tanX;
        const double sy = arms ? 0.0 : seq.Range(-1.2, 1.2) * tanY;
        const double reach = arms ? 4.0 : 0.05 * std::pow(600.0, seq.Next()); // 0.05 .. 30 m, log-uniform
        const Math::float3 position = Transform(invView, sx * z, sy * z, z);
        const Math::float3 colour(static_cast<float>(seq.Range(0.3, 1.0)), static_cast<float>(seq.Range(0.3, 1.0)),
                                  static_cast<float>(seq.Range(0.3, 1.0)));
        if (!arms && k % 5u == 0u)
        {
            SpotLightDesc d;
            d.position = position;
            d.range = static_cast<float>(reach);
            Math::float3 dir(static_cast<float>(seq.Range(-1.0, 1.0)), static_cast<float>(seq.Range(-1.0, -0.2)),
                             static_cast<float>(seq.Range(-1.0, 1.0)));
            const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
            d.direction = Math::float3(dir.x / len, dir.y / len, dir.z / len);
            d.color = colour;
            d.luminousFluxLm = 400.0f;
            lm.SpotLights().push_back({});
            lm.SpotLights().back().SetDesc(d);
            ++addedSpots_;
        }
        else
        {
            PointLightDesc d;
            d.position = position;
            d.radius = static_cast<float>(reach);
            d.color = colour;
            d.luminousFluxLm = 400.0f;
            lm.PointLights().push_back({});
            lm.PointLights().back().SetDesc(d);
            ++addedPoints_;
        }
    }
    lm.UpdateSpotLightCache();
    if (!lm.PointLights().empty()) { lm.EnsurePointLightBuffer(&ctx.renderer, lm.PointLights().size()); }
    if (lm.GetSpotLightCount() > 0) { lm.EnsureSpotLightBuffer(&ctx.renderer, lm.GetSpotLightCount()); }

    armLamp_ = firstPoint_; // points come first in the grid's numbering
    lightgrid::g_enabled_game = true;
    lightgrid::g_verify_game = true;
    lightgrid::g_selfTestArm_game = static_cast<unsigned>(Boot().harness.lightGridSelftestArm);
    lightgrid::g_selfTestLamp_game = armLamp_;
    LOG_INFO(logging::LogCategory::App, "light grid self-test{}: placed {} lamps ({} points from #{}, {} spots from #{}); "
             "the arms' lamp is point #{}", ArmName(Boot().harness.lightGridSelftestArm), kLamps, addedPoints_, firstPoint_,
             addedSpots_, firstSpot_, armLamp_);
}

// 32 points moved onto the grid's own slice boundaries (its record of a built frame): half through a boundary (centre on
// it), half touching one from the front (the sphere's far point on it); each on a column's left edge. None reaches past
// the furthest lamp, so the slices stay where they were.
bool LightGridSelfTestHarness::PlaceBoundaryLamps(FrameContext& ctx)
{
    threading::WaitRenderForGame("LightGridSelfTestHarness: the grid's frame");
    const LightGrid* grid = ctx.scene.GetLightGrid();
    if (!grid || !grid->Ready() || grid->Frame().frame == 0u || grid->Frame().points < firstPoint_ + addedPoints_) { return false; }
    const LightGrid::FrameParams p = grid->Frame();
    const CpuGrid cpu{ p };
    const LightGrid::Shape& s = p.shape;
    const double limit = static_cast<double>(p.farDepth) - static_cast<double>(LightGrid::kFarPad) - 1.0e-3;

    threading::ParkRenderForGame("LightGridSelfTestHarness: the boundary lamps");
    LightManager& lm = ctx.scene.GetLightManager();
    Sequence seq;
    seq.s ^= 0xB0B0B0B0ull;
    std::uint32_t moved = 0u;
    for (std::uint32_t k = 1u; k <= kBoundaryLamps && k < addedPoints_; ++k)
    {
        const std::uint32_t slices = std::max(s.slices, 3u);
        const std::uint32_t b = 1u + (k * 7u) % (slices - 2u); // 1 .. slices - 2
        const double db = cpu.DepthFromSlice(b);
        const bool through = (k & 1u) == 0u;
        double r = through ? seq.Range(0.05, 0.5) : seq.Range(0.05, 2.0);
        if (through && db + r > limit) { r = limit - db; }
        if (r < 0.01 || db > limit) { continue; }
        const double z = through ? db : db - r;
        const std::uint32_t col = 1u + k % std::max(s.CellsX() - 1u, 1u);
        const std::uint32_t row = k % std::max(s.CellsY(), 1u);
        const double ndcX = double(col * s.pixels) / double(s.width) * 2.0 - 1.0;
        const double py = std::min((double(row) + 0.5) * double(s.pixels), double(s.height) - 0.5);
        const double ndcY = 1.0 - py / double(s.height) * 2.0;
        const double sx = (ndcX - p.proj.z) / p.proj.x;
        const double sy = (ndcY - p.proj.w) / p.proj.y;
        PointLight& light = lm.PointLights()[firstPoint_ + k];
        PointLightDesc d = light.GetAuthoredDesc();
        d.position = Transform(p.invView, sx * z, sy * z, z);
        d.radius = static_cast<float>(r);
        light.SetDesc(d);
        ++moved;
    }
    LOG_INFO(logging::LogCategory::App, "light grid self-test: {} lamps moved onto slice boundaries (far {:.2f} m, {} slices)",
             moved, p.farDepth, s.slices);
    return true;
}

void LightGridSelfTestHarness::Judge(FrameContext& ctx)
{
    const int arm = Boot().harness.lightGridSelftestArm;
    const LightGrid::Dump& d = *ctx.scene.GetLightGrid()->GetDump();
    const LightGrid::FrameParams& p = d.params;
    const LightGrid::Shape& s = p.shape;
    const CpuGrid cpu{ p };

    // The lamps as the GPU read them, in view space: points then spots (the grid's numbering).
    std::vector<CpuLamp> lamps;
    lamps.reserve(d.points.size() + d.spots.size());
    const auto add = [&](const Math::float4& l) {
        CpuLamp c;
        const double x = l.x, y = l.y, z = l.z;
        const Math::mat4& v = p.view;
        c.c[0] = x * v.m._11 + y * v.m._21 + z * v.m._31 + v.m._41;
        c.c[1] = x * v.m._12 + y * v.m._22 + z * v.m._32 + v.m._42;
        c.c[2] = x * v.m._13 + y * v.m._23 + z * v.m._33 + v.m._43;
        c.reach = l.w;
        lamps.push_back(c);
    };
    for (const Math::float4& l : d.points) { add(l); }
    for (const Math::float4& l : d.spots) { add(l); }
    const std::uint32_t points = static_cast<std::uint32_t>(d.points.size());
    const std::uint32_t total = static_cast<std::uint32_t>(lamps.size());
    std::uint32_t lit = 0u;
    for (const CpuLamp& l : lamps) { lit += l.reach > 0.0 ? 1u : 0u; }

    const double strictScale = 1.0, strictMetres = 0.0, strictWiden = 0.0;
    const double wideScale = 1.0 + 2.0 * (static_cast<double>(LightGrid::kMarginScale) - 1.0);
    const double wideMetres = 2.0 * static_cast<double>(LightGrid::kMarginMetres);
    const double wideWiden = 2.0 * static_cast<double>(LightGrid::kSliceWiden);

    std::uint64_t pairs = 0u, entries = 0u;
    std::uint32_t cells = 0u, overflow = 0u, strictMissing = 0u, extra = 0u, order = 0u;
    std::string first; // the first failure, named
    const auto note = [&first](const std::string& what) { if (first.empty()) { first = what; } };
    std::vector<std::uint32_t> listPoints, listSpots;
    for (std::uint32_t cz = 0u; cz < s.slices; ++cz)
    {
        for (std::uint32_t cy = 0u; cy < s.CellsY(); ++cy)
        {
            for (std::uint32_t cx = 0u; cx < s.CellsX(); ++cx)
            {
                const std::uint32_t index = (cz * s.CellsY() + cy) * s.CellsX() + cx;
                if (2u * index + 1u >= d.headers.size()) { continue; }
                ++cells;
                const std::uint32_t start = d.headers[2u * index];
                const std::uint32_t packed = d.headers[2u * index + 1u];
                double smin[3], smax[3], wmin[3], wmax[3];
                cpu.Box(cx, cy, cz, strictWiden, smin, smax);
                cpu.Box(cx, cy, cz, wideWiden, wmin, wmax);
                const auto cellName = [&]() {
                    return "cell " + std::to_string(index) + " (" + std::to_string(cx) + ", " + std::to_string(cy) + ", slice " +
                           std::to_string(cz) + ")";
                };
                if (packed == LIGHT_GRID_WALK_ALL)
                {
                    ++overflow; // every lamp walked: right, but the lists were not judged
                    note(cellName() + " overflowed the budget");
                    continue;
                }
                const std::uint32_t np = packed & 0xFFFFu, ns = packed >> 16;
                if (np + ns > 0u && (std::uint64_t(start) + np + ns > d.list.size()))
                {
                    ++order;
                    note(cellName() + " points past the list");
                    continue;
                }
                listPoints.assign(d.list.begin() + start, d.list.begin() + start + np);
                listSpots.assign(d.list.begin() + start + np, d.list.begin() + start + np + ns);
                entries += np + ns;
                // Ascending without a repeat, each a lamp that exists.
                for (std::uint32_t k = 0u; k < np; ++k)
                {
                    if ((k > 0u && listPoints[k] <= listPoints[k - 1u]) || listPoints[k] >= points)
                    {
                        ++order;
                        note(cellName() + " point list out of order at entry " + std::to_string(k));
                        break;
                    }
                }
                for (std::uint32_t k = 0u; k < ns; ++k)
                {
                    if ((k > 0u && listSpots[k] <= listSpots[k - 1u]) || points + listSpots[k] >= total)
                    {
                        ++order;
                        note(cellName() + " spot list out of order at entry " + std::to_string(k));
                        break;
                    }
                }
                // Strict: every lamp the consumers' own test finds in the cell is in its list.
                for (std::uint32_t i = 0u; i < total; ++i)
                {
                    if (!Touches(smin, smax, lamps[i], strictScale, strictMetres)) { continue; }
                    ++pairs;
                    const bool spot = i >= points;
                    const std::vector<std::uint32_t>& list = spot ? listSpots : listPoints;
                    const std::uint32_t id = spot ? i - points : i;
                    if (!std::binary_search(list.begin(), list.end(), id))
                    {
                        ++strictMissing;
                        note(cellName() + (spot ? " lacks spot #" : " lacks point #") + std::to_string(id) +
                             " (lamp #" + std::to_string(i) + ", reach " + std::to_string(lamps[i].reach) + " m)");
                    }
                }
                // Wide: every entry is a lamp the build's margins (doubled) let in.
                for (std::uint32_t id : listPoints)
                {
                    if (id < points && !Touches(wmin, wmax, lamps[id], wideScale, wideMetres))
                    {
                        ++extra;
                        note(cellName() + " holds point #" + std::to_string(id) + " out of its reach");
                    }
                }
                for (std::uint32_t id : listSpots)
                {
                    if (points + id < total && !Touches(wmin, wmax, lamps[points + id], wideScale, wideMetres))
                    {
                        ++extra;
                        note(cellName() + " holds spot #" + std::to_string(id) + " out of its reach");
                    }
                }
            }
        }
    }

    const std::uint32_t verifyMisses = d.counters[LIGHT_GRID_COUNTER_MISS_SCREEN];
    const std::uint32_t verifyPoints = d.counters[LIGHT_GRID_COUNTER_VERIFY_POINTS];
    const std::uint32_t verifyHits = d.counters[LIGHT_GRID_COUNTER_VERIFY_HITS];
    const bool judged = cells > 0u && lit > 0u && pairs > 0u && d.verifyRan && verifyPoints > 0u;
    const bool pass = judged && strictMissing == 0u && extra == 0u && order == 0u && overflow == 0u && verifyMisses == 0u;
    if (verifyMisses != 0u) { note("the verify pass counted " + std::to_string(verifyMisses) + " misses"); }
    const char* verdict = !judged ? "not judged" : (pass ? "PASS" : "FAIL");
    if (pass)
    {
        LOG_INFO(logging::LogCategory::App,
                 "light grid self-test{}: PASS -- frame {}: {} lamps ({} points, {} spots; {} lit), {} cells ({} x {} x {} "
                 "at {} px), {} (cell, lamp) pairs the strict test requires, {} entries; verify: {} points, {} lamp hits, 0 "
                 "misses", ArmName(arm), p.frame, total, points, total - points, lit, cells, s.CellsX(), s.CellsY(), s.slices,
                 s.pixels, pairs, entries, verifyPoints, verifyHits);
    }
    else
    {
        LOG_ERROR(logging::LogCategory::App,
                  "light grid self-test{}: {} -- frame {}: {} lamps ({} points, {} spots; {} lit), {} cells, {} pairs, {} "
                  "entries; strict-missing {}, out of reach {}, out of order {}, overflowed {}; verify: {} points, {} hits, {} "
                  "misses{}; first: {}", ArmName(arm), verdict, p.frame, total, points, total - points, lit, cells, pairs,
                  entries, strictMissing, extra, order, overflow, verifyPoints, verifyHits, verifyMisses,
                  d.verifyRan ? "" : " (the verify pass did not run)", first.empty() ? "-" : first);
    }
    Finish(ctx, !judged ? 2 : (pass ? 0 : 1));
}
}

// ---- "--light-grid-selftest=world|world-drop" (docs/light_grid_plan.md, L8): the class's note is in GateHarnesses.h ----
namespace harness
{
namespace
{
static_assert(WorldLightGrid::kConsumerCount == 3u, "WorldLightGridSelfTestHarness::kConsumers");
constexpr std::uint32_t kWorldLamps = 256u;
constexpr double kWorldSpan = 100.0;             // the set's half-width around the camera in X and Z (m)
constexpr std::uint32_t kWorldBoxSamples = 8192u; // uniform over the box and 5 % past it
constexpr std::uint32_t kWorldEdgeSamples = 1024u; // on the cells' edges
constexpr int kWorldVerifyFrames = 60;           // the consumers' GPU verify, read as two totals' difference
constexpr double kArmReach = 10.0;

const char* WorldArmName(int arm) { return arm == kLightGridArmWorldDrop ? "=world-drop" : "=world"; }

struct WorldLamp
{
    double x = 0.0, y = 0.0, z = 0.0, r = 0.0;
    bool spot = false;
    std::uint32_t id = 0u; // within its type
};

// The consumers' own tests (shaders/rt_lights.hlsli RtPointInReach / RtSpotInReach), no margin.
bool Reaches(const WorldLamp& l, const Math::float3& p)
{
    if (!(l.r > 0.0)) { return false; }
    const double dx = double(p.x) - l.x, dy = double(p.y) - l.y, dz = double(p.z) - l.z;
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    return l.spot ? d < l.r : !(d > l.r);
}

std::string PointName(const Math::float3& p)
{
    char b[96];
    std::snprintf(b, sizeof(b), "(%.4f, %.4f, %.4f)", static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z));
    return b;
}
} // namespace

bool WorldLightGridSelfTestHarness::Wanted() const
{
    return Boot().harness.lightGridSelftest && Boot().harness.lightGridSelftestArm >= kLightGridArmWorld &&
           phase_ != Phase::Done;
}

int WorldLightGridSelfTestHarness::Verdict() const { return Boot().harness.lightGridSelftestExit; }

void WorldLightGridSelfTestHarness::Finish(FrameContext& ctx, int exit)
{
    Boot().harness.lightGridSelftestExit = exit;
    lightgrid::g_worldDropLamp_game = ~0u;
    phase_ = Phase::Done;
    ctx.running = false;
}

void WorldLightGridSelfTestHarness::OnFrame(FrameContext& ctx)
{
    const int arm = Boot().harness.lightGridSelftestArm;
    if (!started_)
    {
        started_ = true;
        start_ = GetTimeSeconds();
        Boot().harness.lightGridSelftestExit = 2; // until the verdict: a run that ends another way did not pass
    }
    ++frames_;
    switch (phase_)
    {
    case Phase::Warmup:
        if (GetTimeSeconds() - start_ < Boot().frame.shotDelaySec) { return; }
        PlaceLamps(ctx);
        phase_ = Phase::Settle;
        frames_ = 0;
        return;
    case Phase::Settle:
    {
        if (frames_ < kSettleFrames) { return; }
        threading::WaitRenderForGame("WorldLightGridSelfTestHarness: the grid");
        const WorldLightGrid* grid = ctx.scene.GetWorldLightGrid();
        const WorldLightGrid::Cpu* g = grid ? &grid->GetCpu() : nullptr;
        // Built from the placed set: its counts, and the arms' lamp where it was put (the build's own copy of the lamps).
        const bool fromPlaced = g && grid->Ready() && g->built && g->points >= firstPoint_ + addedPoints_ &&
                                g->spots >= firstSpot_ + addedSpots_ && armLamp_ < g->pointLamps.size() &&
                                std::fabs(g->pointLamps[armLamp_].x - armX_) < 1.0e-3f &&
                                std::fabs(g->pointLamps[armLamp_].y - armY_) < 1.0e-3f &&
                                std::fabs(g->pointLamps[armLamp_].z - armZ_) < 1.0e-3f &&
                                g->params.dropLamp == (arm == kLightGridArmWorldDrop ? armLamp_ : ~0u);
        if (!fromPlaced)
        {
            if (frames_ < kDumpTimeoutFrames) { return; }
            LOG_ERROR(logging::LogCategory::App, "world light grid self-test{}: not judged -- the grid was never built from "
                      "the placed lamps (lights.worldGrid on, {} frames; {})", WorldArmName(arm), frames_,
                      !grid ? "no grid" : (!grid->Ready() ? "not ready" : "other lamps"));
            Finish(ctx, 2);
            return;
        }
        JudgeGrid(*grid);
        // The GPU verify from here: its totals now, read again after kWorldVerifyFrames.
        const WorldLightGrid::VerifyStats& v = grid->GetVerifyStats();
        for (std::uint32_t c = 0u; c < kConsumers; ++c)
        {
            framesBefore_[c] = v.consumer[c].frames;
            pointsBefore_[c] = v.consumer[c].pointsTotal;
            missesBefore_[c] = v.consumer[c].missesTotal;
        }
        phase_ = Phase::Verify;
        frames_ = 0;
        return;
    }
    case Phase::Verify:
        if (frames_ < kWorldVerifyFrames) { return; }
        Judge(ctx);
        return;
    case Phase::Done:
        return;
    }
}

// The set from the fixed sequence around the camera, written as the editor writes lamps (the render half parked).
void WorldLightGridSelfTestHarness::PlaceLamps(FrameContext& ctx)
{
    const int arm = Boot().harness.lightGridSelftestArm;
    threading::ParkRenderForGame("WorldLightGridSelfTestHarness: the lamps");
    LightManager& lm = ctx.scene.GetLightManager();
    const Camera& camera = ctx.scene.CameraRef();
    const Math::float3 eye = camera.GetPosition();
    const Math::float3 fwd = camera.GetDirection();

    firstPoint_ = static_cast<std::uint32_t>(lm.PointLights().size());
    firstSpot_ = static_cast<std::uint32_t>(lm.SpotLights().size());
    Sequence seq;
    seq.s ^= 0x574F524C44ull; // "WORLD"
    for (std::uint32_t k = 0u; k < kWorldLamps; ++k)
    {
        Math::float3 position;
        double reach = 0.0;
        if (k == 0u) // the arms' lamp: 4 m ahead, 10 m of reach
        {
            position = Math::float3(eye.x + 4.0f * fwd.x, eye.y + 4.0f * fwd.y, eye.z + 4.0f * fwd.z);
            reach = kArmReach;
        }
        else if (k == 1u || k == 2u) // far off: the box wider than the cells
        {
            const float s = k == 1u ? 1.0f : -1.0f;
            position = Math::float3(eye.x + s * 150.0f, eye.y + 5.0f, eye.z + s * 120.0f);
            reach = 2.0;
        }
        else
        {
            position = Math::float3(static_cast<float>(eye.x + seq.Range(-kWorldSpan, kWorldSpan)),
                                    static_cast<float>(eye.y + seq.Range(-5.0, 30.0)),
                                    static_cast<float>(eye.z + seq.Range(-kWorldSpan, kWorldSpan)));
            reach = 0.05 * std::pow(600.0, seq.Next()); // 0.05 .. 30 m, log-uniform
        }
        const Math::float3 colour(static_cast<float>(seq.Range(0.3, 1.0)), static_cast<float>(seq.Range(0.3, 1.0)),
                                  static_cast<float>(seq.Range(0.3, 1.0)));
        if (k != 0u && k % 5u == 0u)
        {
            SpotLightDesc d;
            d.position = position;
            d.range = static_cast<float>(reach);
            Math::float3 dir(static_cast<float>(seq.Range(-1.0, 1.0)), static_cast<float>(seq.Range(-1.0, -0.2)),
                             static_cast<float>(seq.Range(-1.0, 1.0)));
            const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
            d.direction = Math::float3(dir.x / len, dir.y / len, dir.z / len);
            d.color = colour;
            d.luminousFluxLm = 400.0f;
            lm.SpotLights().push_back({});
            lm.SpotLights().back().SetDesc(d);
            ++addedSpots_;
        }
        else
        {
            PointLightDesc d;
            d.position = position;
            d.radius = static_cast<float>(reach);
            d.color = colour;
            d.luminousFluxLm = 400.0f;
            lm.PointLights().push_back({});
            lm.PointLights().back().SetDesc(d);
            ++addedPoints_;
            if (k == 0u)
            {
                armX_ = position.x;
                armY_ = position.y;
                armZ_ = position.z;
            }
        }
    }
    lm.UpdateSpotLightCache();
    if (!lm.PointLights().empty()) { lm.EnsurePointLightBuffer(&ctx.renderer, lm.PointLights().size()); }
    if (lm.GetSpotLightCount() > 0) { lm.EnsureSpotLightBuffer(&ctx.renderer, lm.GetSpotLightCount()); }

    armLamp_ = firstPoint_; // points first in the grid's numbering
    lightgrid::g_worldEnabled_game = true;
    lightgrid::g_verify_game = true;
    lightgrid::g_worldDropLamp_game = arm == kLightGridArmWorldDrop ? armLamp_ : ~0u;
    LOG_INFO(logging::LogCategory::App, "world light grid self-test{}: placed {} lamps ({} points from #{}, {} spots from "
             "#{}); the arms' lamp is point #{} at {}, {} m of reach", WorldArmName(arm), kWorldLamps, addedPoints_,
             firstPoint_, addedSpots_, firstSpot_, armLamp_, PointName(Math::float3(armX_, armY_, armZ_)), kArmReach);
}

// The build against the consumers' own tests at the sample points, and its lists' shape.
void WorldLightGridSelfTestHarness::JudgeGrid(const WorldLightGrid& grid)
{
    const WorldLightGrid::Cpu& g = grid.GetCpu();
    CpuResult& r = cpu_;
    r = CpuResult{};
    r.version = g.version;
    r.points = g.points;
    r.spots = g.spots;
    r.cellsX = g.cellsX;
    r.cellsZ = g.cellsZ;
    r.cell = g.cell;
    r.entries = g.Entries();
    r.doublings = g.doublings;
    const auto note = [&r](const std::string& what) { if (r.first.empty()) { r.first = what; } };

    std::vector<WorldLamp> lamps;
    lamps.reserve(g.pointLamps.size() + g.spotLamps.size());
    for (std::uint32_t i = 0u; i < g.pointLamps.size(); ++i)
    {
        const Math::float4& l = g.pointLamps[i];
        lamps.push_back(WorldLamp{ l.x, l.y, l.z, l.w, false, i });
    }
    for (std::uint32_t j = 0u; j < g.spotLamps.size(); ++j)
    {
        const Math::float4& l = g.spotLamps[j];
        lamps.push_back(WorldLamp{ l.x, l.y, l.z, l.w, true, j });
    }
    for (const WorldLamp& l : lamps) { r.lit += l.r > 0.0 ? 1u : 0u; }

    // The lists: inside the list, ascending without a repeat, lamps that exist; each lamp's square (margin doubled) on its
    // cell's rectangle (the last column and row reach the box's far side).
    const std::uint32_t cells = g.cellsX * g.cellsZ;
    const double wideScale = 1.0 + 2.0 * (static_cast<double>(WorldLightGrid::kMarginScale) - 1.0);
    const double wideMetres = 2.0 * static_cast<double>(WorldLightGrid::kMarginMetres);
    if (g.headers.size() < size_t(cells) * 2u)
    {
        ++r.order;
        note("the headers hold " + std::to_string(g.headers.size() / 2u) + " cells of " + std::to_string(cells));
    }
    for (std::uint32_t c = 0u; c < cells && 2u * c + 1u < g.headers.size(); ++c)
    {
        const std::uint32_t cx = c % g.cellsX, cz = c / g.cellsX;
        const std::uint32_t start = g.headers[2u * c];
        const std::uint32_t np = g.headers[2u * c + 1u] & 0xFFFFu, ns = g.headers[2u * c + 1u] >> 16;
        const auto cellName = [&]() { return "cell (" + std::to_string(cx) + ", " + std::to_string(cz) + ")"; };
        if (std::uint64_t(start) + np + ns > g.list.size())
        {
            ++r.order;
            note(cellName() + " points past the list");
            continue;
        }
        const double x0 = double(g.boxMin.x) + double(cx) * g.cell;
        const double z0 = double(g.boxMin.z) + double(cz) * g.cell;
        const double x1 = cx + 1u == g.cellsX ? std::max(x0 + g.cell, double(g.boxMax.x)) : x0 + g.cell;
        const double z1 = cz + 1u == g.cellsZ ? std::max(z0 + g.cell, double(g.boxMax.z)) : z0 + g.cell;
        for (std::uint32_t k = 0u; k < np + ns; ++k)
        {
            const bool spot = k >= np;
            const std::uint32_t id = g.list[start + k];
            const std::uint32_t count = spot ? g.spots : g.points;
            const bool firstOfType = k == 0u || k == np;
            if (id >= count || (!firstOfType && id <= g.list[start + k - 1u]))
            {
                ++r.order;
                note(cellName() + (spot ? " spot" : " point") + " list out of order at entry " + std::to_string(k));
                break;
            }
            const WorldLamp& l = lamps[spot ? g.points + id : id];
            const double rr = l.r * wideScale + wideMetres;
            const double slack = 1.0e-3 + 1.0e-6 * (std::fabs(l.x) + std::fabs(l.z));
            if (l.x + rr < x0 - slack || l.x - rr > x1 + slack || l.z + rr < z0 - slack || l.z - rr > z1 + slack)
            {
                ++r.extra;
                note(cellName() + " holds " + (spot ? "spot #" : "point #") + std::to_string(id) + " out of its reach");
            }
        }
    }

    // The points: every lamp that reaches one (the consumers' test) is in its cell's list; none reaches outside the box.
    const auto judge = [&](const Math::float3& p) {
        ++r.samples;
        std::uint32_t cx = 0u, cz = 0u;
        const bool inside = g.CellOf(p, cx, cz);
        r.inside += inside ? 1u : 0u;
        std::uint32_t start = 0u, np = 0u, ns = 0u;
        if (inside && 2u * (cz * g.cellsX + cx) + 1u < g.headers.size())
        {
            const std::uint32_t c = cz * g.cellsX + cx;
            start = g.headers[2u * c];
            np = g.headers[2u * c + 1u] & 0xFFFFu;
            ns = g.headers[2u * c + 1u] >> 16;
            if (std::uint64_t(start) + np + ns > g.list.size()) { np = ns = 0u; } // counted above
        }
        for (const WorldLamp& l : lamps)
        {
            if (!Reaches(l, p)) { continue; }
            ++r.pairs;
            if (!inside)
            {
                ++r.outsideReach;
                note("the point " + PointName(p) + " outside the box is in reach of " + (l.spot ? "spot #" : "point #") +
                     std::to_string(l.id));
                continue;
            }
            const auto first = g.list.begin() + start + (l.spot ? np : 0u);
            const auto last = first + (l.spot ? ns : np);
            if (!std::binary_search(first, last, l.id))
            {
                ++r.missing;
                note("the point " + PointName(p) + " (cell " + std::to_string(cx) + ", " + std::to_string(cz) + ") lacks " +
                     (l.spot ? "spot #" : "point #") + std::to_string(l.id) + " (reach " + std::to_string(l.r) + " m)");
            }
        }
    };
    Sequence seq;
    seq.s ^= 0x53414D504C45ull; // "SAMPLE"
    if (g.boxMin.x <= g.boxMax.x)
    {
        const double ext[3] = { double(g.boxMax.x) - g.boxMin.x, double(g.boxMax.y) - g.boxMin.y,
                                double(g.boxMax.z) - g.boxMin.z };
        const double lo[3] = { g.boxMin.x - 0.05 * ext[0], g.boxMin.y - 0.05 * ext[1], g.boxMin.z - 0.05 * ext[2] };
        for (std::uint32_t k = 0u; k < kWorldBoxSamples; ++k)
        {
            judge(Math::float3(static_cast<float>(lo[0] + 1.1 * ext[0] * seq.Next()),
                               static_cast<float>(lo[1] + 1.1 * ext[1] * seq.Next()),
                               static_cast<float>(lo[2] + 1.1 * ext[2] * seq.Next())));
        }
        // The cells' edges, a float step either side.
        for (std::uint32_t k = 0u; k < kWorldEdgeSamples; ++k)
        {
            const float ex = g.boxMin.x + static_cast<float>(std::floor(seq.Next() * (g.cellsX + 1u))) * g.cell;
            const float ez = g.boxMin.z + static_cast<float>(std::floor(seq.Next() * (g.cellsZ + 1u))) * g.cell;
            const float y = static_cast<float>(g.boxMin.y + ext[1] * seq.Next());
            const int side = static_cast<int>(seq.Next() * 3.0);
            const auto step = [side](float v) {
                return side == 0 ? v : std::nextafter(v, side == 1 ? -1.0e30f : 1.0e30f);
            };
            judge(Math::float3(step(ex), y, step(ez)));
        }
    }
    // Inside each lamp's sphere, up to its surface.
    const double fractions[3] = { 0.5, 0.999, 0.99999 };
    for (const WorldLamp& l : lamps)
    {
        if (!(l.r > 0.0)) { continue; }
        for (double f : fractions)
        {
            for (int k = 0; k < 2; ++k)
            {
                double u[3] = { seq.Range(-1.0, 1.0), seq.Range(-1.0, 1.0), seq.Range(-1.0, 1.0) };
                const double len = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
                if (len < 1.0e-3) { continue; }
                judge(Math::float3(static_cast<float>(l.x + u[0] / len * l.r * f), static_cast<float>(l.y + u[1] / len * l.r * f),
                                   static_cast<float>(l.z + u[2] / len * l.r * f)));
            }
        }
    }
}

void WorldLightGridSelfTestHarness::Judge(FrameContext& ctx)
{
    const int arm = Boot().harness.lightGridSelftestArm;
    threading::WaitRenderForGame("WorldLightGridSelfTestHarness: the verify");
    const WorldLightGrid* grid = ctx.scene.GetWorldLightGrid();
    std::uint64_t frames[kConsumers] = {}, points[kConsumers] = {}, misses[kConsumers] = {};
    std::uint64_t gpuPoints = 0u, gpuMisses = 0u;
    if (grid)
    {
        const WorldLightGrid::VerifyStats& v = grid->GetVerifyStats();
        for (std::uint32_t c = 0u; c < kConsumers; ++c)
        {
            frames[c] = v.consumer[c].frames - framesBefore_[c];
            points[c] = v.consumer[c].pointsTotal - pointsBefore_[c];
            misses[c] = v.consumer[c].missesTotal - missesBefore_[c];
            gpuPoints += points[c];
            gpuMisses += misses[c];
        }
    }
    const CpuResult& r = cpu_;
    const bool cpuClean = r.missing == 0u && r.outsideReach == 0u && r.extra == 0u && r.order == 0u;
    const bool judged = r.lit > 0u && r.inside > 0u && r.pairs > 0u && gpuPoints > 0u;
    const bool pass = judged && cpuClean && gpuMisses == 0u;
    std::string first = r.first;
    if (first.empty() && gpuMisses != 0u) { first = "the GPU verify counted " + std::to_string(gpuMisses) + " misses"; }
    const char* verdict = !judged ? "not judged" : (pass ? "PASS" : "FAIL");
    char gpu[256];
    std::snprintf(gpu, sizeof(gpu), "rt %llu frames %llu points %llu misses, glass %llu / %llu / %llu, gi %llu / %llu / %llu",
                  static_cast<unsigned long long>(frames[0]), static_cast<unsigned long long>(points[0]),
                  static_cast<unsigned long long>(misses[0]), static_cast<unsigned long long>(frames[1]),
                  static_cast<unsigned long long>(points[1]), static_cast<unsigned long long>(misses[1]),
                  static_cast<unsigned long long>(frames[2]), static_cast<unsigned long long>(points[2]),
                  static_cast<unsigned long long>(misses[2]));
    if (pass)
    {
        LOG_INFO(logging::LogCategory::App,
                 "world light grid self-test{}: PASS -- build {}: {} lamps ({} points, {} spots; {} lit), {} x {} cells of {:.2f} "
                 "m (doubled {} x), {} entries; {} points judged ({} in the box), {} (point, lamp) pairs the consumers' test "
                 "finds; GPU verify over {} frames: {}", WorldArmName(arm), r.version, r.points + r.spots, r.points, r.spots,
                 r.lit, r.cellsX, r.cellsZ, r.cell, r.doublings, r.entries, r.samples, r.inside, r.pairs,
                 kWorldVerifyFrames, gpu);
    }
    else
    {
        LOG_ERROR(logging::LogCategory::App,
                  "world light grid self-test{}: {} -- build {}: {} lamps ({} points, {} spots; {} lit), {} x {} cells of "
                  "{:.2f} m, {} entries; {} points ({} in the box), {} pairs; missing {}, reached outside the box {}, out of "
                  "reach {}, out of order {}; GPU verify over {} frames: {}{}; first: {}", WorldArmName(arm), verdict,
                  r.version, r.points + r.spots, r.points, r.spots, r.lit, r.cellsX, r.cellsZ, r.cell, r.entries, r.samples,
                  r.inside, r.pairs, r.missing, r.outsideReach, r.extra, r.order, kWorldVerifyFrames, gpu,
                  gpuPoints == 0u ? " (no consumer verified: RT reflections and GI off?)" : "", first.empty() ? "-" : first);
    }
    Finish(ctx, !judged ? 2 : (pass ? 0 : 1));
}
}
