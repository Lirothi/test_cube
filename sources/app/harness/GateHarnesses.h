#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app/harness/Harness.h"

class WorldLightGrid; // rendering/lighting/WorldLightGrid.h (the world light grid's self-test)

// The gate harnesses (architecture plan R3.3): moved out of App::Run's after-frame step.
namespace harness
{
// Levels the loop has finished loading (loadPendingLevel), so the scalability check knows when a reload is in.
inline int g_levelLoadsCompleted = 0;

// "--mem-readout" / "--mem-selftest" (rendering/core/MemGates.h): every frame the self-test's leak and the readout's
// sample; the readout's verdict ends the run, its failing series are main's exit code.
class MemGateHarness final : public Harness
{
public:
    const char* Name() const override { return "mem-readout"; }
    bool Wanted() const override { return true; } // memgate does nothing unless a switch configured it
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;
};

// "--rt-audit" (app/diagnostics/RtAudit.h): its verdict ends the run; the moved fields are main's exit code. The audit's
// probes (the jitter, the frozen hashes) stay where they look, in App::Run's loop.
class RtAuditHarness final : public Harness
{
public:
    const char* Name() const override { return "rt-audit"; }
    bool Wanted() const override { return true; } // rtaudit::Finished is false unless --rt-audit configured it
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;
};

struct ScalabilityCheck;

// "--scalability-check" (docs/scalability_plan.md §8.1, §8.2): one step a frame; its verdict ends the run, its failed
// reads are main's exit code (Boot().harness.scalabilityCheckExit).
class ScalabilityCheckHarness final : public Harness
{
public:
    // Reads a knob by its --set name (App.cpp's ReadSweepValue); false = it cannot be read.
    using ReadSetting = std::function<bool(Scene&, const SceneRenderSettings&, const std::string&, float&)>;
    explicit ScalabilityCheckHarness(ReadSetting read);
    ~ScalabilityCheckHarness() override;
    const char* Name() const override { return "scalability-check"; }
    bool Wanted() const override;
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;

private:
    std::unique_ptr<ScalabilityCheck> check_;
};

// "--light-grid-selftest[=drop|extra]" (docs/light_grid_plan.md §3 "Где живёт", step L1): the screen light grid against
// the CPU, cell by cell, on the level the run loads (the plan's input: data/levels/tmp_lg_lamps.json, wind_test with its
// "Lamps" group on, at night). After the warmup (--shot-delay) it places a set of lamps from a fixed seed -- 256, every
// fifth a spot, reaches 0.05-30 m, centres in and around the camera's pyramid from the near plane to the last slice --
// as the editor writes lamps (the render half parked, LightManager's lists, Ensure*LightBuffer), turns lights.grid and
// lights.gridVerify on, then moves 32 of them onto the slices' boundaries (some through one, some just touching one)
// with the grid's own slices, and asks for a frame's grid whole (lightgrid::g_dumpRequest). That frame's cells are
// compared with two lists the CPU makes from the same inputs -- the camera, the slices, the lamps as the GPU read them:
//   strict: the consumers' own test (distance < reach) against the exact box, no margin -- every one must be in the
//           cell's list (or the cell walks every lamp);
//   wide:   the build's margins doubled -- every entry of the list must be in it;
// and each list must ascend without a repeat, points then spots. Cells whose list did not fit (overflow) are a FAIL:
// the input must fit the budget to judge the lists. The frame's verify pass must have checked points and found no miss.
// The arms are the controls: `drop` leaves one lamp in view out of every cell (must FAIL: strict, and the verify pass
// counts misses), `extra` puts it into every cell (must FAIL: wide). Verdict a LOG line naming the lamps, cells, pairs
// and points judged; exit (Boot().harness.lightGridSelftestExit, main) 0 PASS, 1 FAIL, 2 nothing judged / no verdict.
class LightGridSelfTestHarness final : public Harness
{
public:
    const char* Name() const override { return "light-grid-selftest"; }
    bool Wanted() const override;
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;

private:
    enum class Phase { Warmup, Settle, Boundaries, Dump, Done };
    void PlaceLamps(FrameContext& ctx);
    bool PlaceBoundaryLamps(FrameContext& ctx);
    void Judge(FrameContext& ctx);
    void Finish(FrameContext& ctx, int exit);

    Phase phase_ = Phase::Warmup;
    bool started_ = false;
    double start_ = 0.0;
    int frames_ = 0; // frames in the current phase
    std::uint32_t firstPoint_ = 0u, firstSpot_ = 0u; // the added lamps' first indices
    std::uint32_t addedPoints_ = 0u, addedSpots_ = 0u;
    std::uint32_t armLamp_ = 0u; // the lamp the arms act on (a point in front of the camera)
    std::uint32_t dumpRequest_ = 0u;
};

// --light-grid-selftest's world arms (Boot().harness.lightGridSelftestArm; app/BootParse.cpp): the world light grid's.
inline constexpr int kLightGridArmWorld = 3;
inline constexpr int kLightGridArmWorldDrop = 4;

// "--light-grid-selftest=world|world-drop" (docs/light_grid_plan.md, step L8): the world light grid (the ray hits') against
// the CPU, on the level the run loads (data/levels/tmp_lg_lamps.json: wind_test with its "Lamps" group on, at night).
// After the warmup (--shot-delay) it places 256 lamps from a fixed seed -- every fifth a spot, reaches 0.05-30 m, centres
// over 200 x 200 m around the camera and up to 30 m above it, two of them ~150 m off so the box is wider than the knobs'
// cells -- as the editor writes lamps, and turns lights.worldGrid and lights.gridVerify on. The first is the arms' lamp: a
// point 4 m ahead, 10 m of reach, which the RT reflections' hits and the GI probes near the camera see. Once the grid was
// built from them, the CPU judges the grid the build made (WorldLightGrid::Cpu) at ~11 000 points -- uniform over the box
// and 5 % past it, on the cells' edges (each one a float step either side) and inside every lamp's sphere up to its
// surface -- with the consumers' own reach tests (shaders/rt_lights.hlsli, no margin): every lamp that reaches a point
// inside the box must be in its cell's list, none may reach a point outside it; each list ascends without a repeat
// (points, then spots) and holds only lamps whose square, its margin doubled, touches the cell. Then 60 frames of the
// consumers' GPU verify (rt, glass, gi: every lamp walked at the hit, each that reaches looked up in its cell) must have
// checked points and found no miss. The control `world-drop` leaves the arms' lamp out of every cell (in the box still):
// must FAIL -- the CPU's strict test and the GPU's counters. Verdict a LOG line naming the lamps, cells, points, pairs and
// the consumers' counts; exit (Boot().harness.lightGridSelftestExit, main) 0 PASS, 1 FAIL, 2 nothing judged / no verdict.
class WorldLightGridSelfTestHarness final : public Harness
{
public:
    const char* Name() const override { return "light-grid-selftest=world"; }
    bool Wanted() const override;
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;

private:
    enum class Phase { Warmup, Settle, Verify, Done };
    static constexpr std::uint32_t kConsumers = 3u; // WorldLightGrid::kConsumerCount (rt, glass, gi)
    // What the CPU's judgement found (JudgeGrid).
    struct CpuResult
    {
        std::uint64_t version = 0u;
        std::uint32_t points = 0u, spots = 0u, lit = 0u, cellsX = 0u, cellsZ = 0u, entries = 0u, doublings = 0u;
        float cell = 0.0f;
        std::uint64_t samples = 0u, inside = 0u, pairs = 0u;
        std::uint64_t missing = 0u, outsideReach = 0u, extra = 0u, order = 0u;
        std::string first; // the first failure, named
    };
    void PlaceLamps(FrameContext& ctx);
    void JudgeGrid(const WorldLightGrid& grid); // its build (WorldLightGrid::Cpu), the render half waited
    void Judge(FrameContext& ctx);
    void Finish(FrameContext& ctx, int exit);

    Phase phase_ = Phase::Warmup;
    bool started_ = false;
    double start_ = 0.0;
    int frames_ = 0;
    std::uint32_t firstPoint_ = 0u, firstSpot_ = 0u;
    std::uint32_t addedPoints_ = 0u, addedSpots_ = 0u;
    std::uint32_t armLamp_ = 0u;
    float armX_ = 0.0f, armY_ = 0.0f, armZ_ = 0.0f;
    CpuResult cpu_{};
    std::uint64_t framesBefore_[kConsumers] = {}, pointsBefore_[kConsumers] = {}, missesBefore_[kConsumers] = {};
};
}
