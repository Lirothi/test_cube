#pragma once
// Architecture plan R23.1 (docs/architecture_review_plan.md): the render graph's switches -- the barrier comparator, the
// compile log, the barrier dump, the pass self-tests -- out of RenderGraph.h, so that what reads or sets one (the boot's
// parse and dump, the settings, the self-tests) does not take the graph and the renderer with it.
#include <atomic>

#include <d3d12.h>

#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

namespace render {
// Barrier plan step 3: diff every converted pass's registered state usage against what
// its body actually transitioned, and log the differences. DEFAULT OFF — it installs a
// per-thread log around each converted pass body and walks two lists per pass at end of
// frame. Turn it on while converting passes (step 5); it is the check that makes that
// conversion safe, since a Prepare that disagrees with its Record produces wrong barriers
// with no other symptom.
// Pass-flow S1: default ON in Debug so a Prepare/Record mismatch surfaces on ANY editor run,
// not only under --barrier-cmp. It is quiet when the engine is clean (logs only mismatches),
// and Release keeps it off — the observation log + end-of-frame diff are Debug-priced.
#ifdef _DEBUG
inline bool g_barrierComparator = true;
#else
inline bool g_barrierComparator = false;
#endif
inline bool g_barrierComparator_game = g_barrierComparator; // game thread plan G5: the game's copy
inline const bool g_barrierComparator_knob = ::knob::Register(g_barrierComparator_game, g_barrierComparator, "render::g_barrierComparator");
// Step 7: one line per frame with the compiled barrier count. DEFAULT OFF.
inline bool g_barrierCompileLog = false;
inline bool g_barrierCompileLog_game = false;
inline const bool g_barrierCompileLog_knob = ::knob::Register(g_barrierCompileLog_game, g_barrierCompileLog, "render::g_barrierCompileLog");
// Async-compute step 7: `--dump-barriers` writes every compiled barrier ONCE (pass, point,
// resource NAME, before -> after) to logs/barrier_dump.log, for a before/after diff of the compile.
inline bool g_dumpBarriers = false;
inline bool g_dumpBarriers_game = false;
inline const bool g_dumpBarriers_knob = ::knob::Register(g_dumpBarriers_game, g_dumpBarriers, "render::g_dumpBarriers");
// --crash-selftest=pass-throw[@<Pass>] (docs/architecture_review_plan.md R15.3): the named pass (a RenderPass value;
// -1 = off) throws once where RunPassBody calls its body, inside its frame task -- whose failure policy ends the
// process with a Fatal naming the pass. Set once at boot (main.cpp); not a knob.
inline std::atomic<int> g_passThrowSelfTest{ -1 };
inline std::atomic<bool> g_passThrowSelfTestThrown{ false };
// --crash-selftest=pass-throw@<Pass>:deep (the second review of wave 1): the throw comes from inside the pass body instead,
// right after its BeginCL -- its command list open -- so the report shows a throw from the body's own frames.
inline std::atomic<bool> g_passThrowSelfTestDeep{ false };
// --retire-selftest=pass (the second review of wave 1): once, inside the named pass's body right after its BeginCL, on the
// worker that runs the pass's task, `g_passSelfTestHook` is handed the pass's open list (RetireSelfTest.cpp records a copy
// into it and retires the copy's source from there). -1 / null = off.
using PassSelfTestHook = void (*)(ID3D12GraphicsCommandList* cl);
inline std::atomic<int> g_passSelfTestHookPass{ -1 };
inline std::atomic<PassSelfTestHook> g_passSelfTestHook{ nullptr };
} // namespace render
