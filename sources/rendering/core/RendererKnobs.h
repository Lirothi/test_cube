#pragma once
// Architecture plan R23 (docs/architecture_review_plan.md): the renderer's process switches -- each a render-side
// value with its game twin (core/threading/Knob.h) -- out of Renderer.h, verbatim, so that boot, the settings rows
// and Developer Controls read them without the renderer's closure. Renderer.h includes this header.
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

namespace render {
// Barrier plan step 6: at the end of every frame, diff each resource's tracked state against
// the canonical state it declared, and log the ones that drifted. DEFAULT OFF (`--canonical-check`)
// — it walks the whole declaration table once per frame under the tracker's lock. This is the
// measurement that says whether D2's "every frame ends at canonical" invariant is real, and
// exactly which resources need an epilogue transition before Step 7 makes it load-bearing.
inline bool g_canonicalCheck = false;
inline bool g_canonicalCheck_game = false;
inline const bool g_canonicalCheck_knob = ::knob::Register(g_canonicalCheck_game, g_canonicalCheck, "render::g_canonicalCheck");

// Step 8: recompile the barriers every frame EVEN ON A CACHE HIT and diff the result against what
// the cache would have served. The only honest way to ship a cache on the barrier path — run it
// over the full --scene-stress churn and require silence. `--barrier-cache-verify`.
inline bool g_barrierCacheVerify = false;
inline bool g_barrierCacheVerify_game = false;
inline const bool g_barrierCacheVerify_knob = ::knob::Register(g_barrierCacheVerify_game, g_barrierCacheVerify, "render::g_barrierCacheVerify");
// Step 7: per-emission trace of the compiled barriers — which point each Transition request
// matched, and `[flip-miss]` (with the CURRENT point's contents) when it matched none. Loud; for
// chasing a specific resource only. `--barrier-flip-trace`.
inline bool g_barrierFlipTrace = false;
inline bool g_barrierFlipTrace_game = false;
inline const bool g_barrierFlipTrace_knob = ::knob::Register(g_barrierFlipTrace_game, g_barrierFlipTrace, "render::g_barrierFlipTrace");

// Async-compute plan step 1: `--compute-lane-probe` runs a ONE-SHOT check that the COMPUTE lane of
// the FrameResource pools actually works, and logs the verdict to the session log ([caps] line).
//
// It exists because that lane has never executed: `FrameResource` has pooled per-type allocators
// and lists since long before this plan, but nothing in the engine had ever asked for a COMPUTE
// one, so `CreateCommandList(COMPUTE)`, its `Reset` and the `SetDescriptorHeaps` that follows were
// all untested code paths. Proving them in isolation, at boot, on one throwaway list, is far
// cheaper than first running them concurrently with a real pass in step 8.
//
// The probe SUBMITS NOTHING — it opens a list, checks it, closes it and drops it. Default off.
inline bool g_computeLaneProbe = false;
inline bool g_computeLaneProbe_game = false;
inline const bool g_computeLaneProbe_knob = ::knob::Register(g_computeLaneProbe_game, g_computeLaneProbe, "render::g_computeLaneProbe");

// Async-compute plan step 2: `--async-empty-submit` submits ONE empty COMPUTE command list to the
// async queue every frame, so the two-queue frame fence is exercised by a real submission instead
// of by a queue that never receives work.
//
// It is the step's proof device, not a feature: without it the compute fence is signalled on an
// idle queue and completes instantly, so every "wait for both queues" added in step 2 would be
// vacuously true and the machinery would ship untested. Step 8 replaces it with the first real
// pass. Default off.
inline bool g_asyncEmptySubmit = false;
inline bool g_asyncEmptySubmit_game = false;
inline const bool g_asyncEmptySubmit_knob = ::knob::Register(g_asyncEmptySubmit_game, g_asyncEmptySubmit, "render::g_asyncEmptySubmit");

// Async-compute plan step 3: `--async-order-probe` makes the empty compute submission SIGNAL the
// cross-queue fence and the next frame's graphics submission WAIT on it, producing a pair whose
// order is known by construction. The two-track trace must then show every `Async.EmptySubmit`
// ending before the following `GPU.Frame` starts — which is how the shared timebase (two queues,
// two calibrations) gets checked rather than assumed.
//
// It deliberately SERIALISES the queues, so it is separate from --async-empty-submit and is never
// on by default. It is also the first exercise of step 2's dormant SignalCrossQueue/WaitCrossQueue.
// "--no-streamline": skip slInit/slSetD3DDevice entirely. NOT the same as "--dlss=off", which
// only skips slEvaluateFeature -- the SDK still proxies the device and the command queue, and a
// proxy can hold fences and queue waits that no engine-side instrumentation can see. When a
// stall shows an idle queue, a healthy device and no cross-queue edge of ours outstanding, this
// is the only switch that actually takes the SDK out of the picture.
inline bool g_noStreamline = false;
inline bool g_noStreamline_game = false;
inline const bool g_noStreamline_knob = ::knob::Register(g_noStreamline_game, g_noStreamline, "render::g_noStreamline");

// "--dlss-mvec=engine|camera|legacy": what the upscaler is told about our motion vectors.
// 0 = engine MVs with the NGX sign convention applied (the shipping path, see the DlssHandler
// constructor); 1 = ignore ours and let Streamline derive camera motion from depth + the
// clip-to-prev-clip matrices (an oracle for static geometry); 2 = the pre-fix sign, kept for
// the A/B that found the "sand smears under DLSS in motion" bug (2026-09-11). Headless recipe:
// --cam-fly at 24 m/s past a textured ground, --shot after a second of motion, compare.
inline int g_dlssMvecMode = 0;
inline int g_dlssMvecMode_game = 0;
inline const bool g_dlssMvecMode_knob = ::knob::Register(g_dlssMvecMode_game, g_dlssMvecMode, "render::g_dlssMvecMode");

inline bool g_asyncOrderProbe = false;
inline bool g_asyncOrderProbe_game = false;
inline const bool g_asyncOrderProbe_knob = ::knob::Register(g_asyncOrderProbe_game, g_asyncOrderProbe, "render::g_asyncOrderProbe");

// Async-compute plan step 6: `--dump-submit-order` writes the frame's SUBMITTED command-list arrays
// — by debug name, in submission order, per queue — to logs/submit_order.log, once, then stops.
//
// It exists to make step 6's acceptance checkable: per-queue submission must leave the GRAPHICS
// array byte-identical to what a single-queue submit produced. Names rather than pointers, because
// pointers differ between runs and say nothing; the names are the pass identities, which is what
// "the array is unchanged" actually means.
inline bool g_dumpSubmitOrder = false;
inline bool g_dumpSubmitOrder_game = false;
inline const bool g_dumpSubmitOrder_knob = ::knob::Register(g_dumpSubmitOrder_game, g_dumpSubmitOrder, "render::g_dumpSubmitOrder");

// Async-compute plan step 8 (design D4): `--no-async-compute` forces EVERY pass back onto the
// graphics queue, whatever it was registered as.
//
// PERMANENT, exactly as `--legacy-barriers` is for the barrier model. A suspected async regression
// must be one flag away from being bisected, not a rebuild away — and on hardware or in a
// configuration where the second queue misbehaves, this is the switch that makes the renderer
// whole again without touching code.
//
// Applied at the ONE place the queue is decided (RenderGraph::AddPass2Internal), so it cannot be
// half-honoured: a pass forced to Graphics also declares, compiles and submits as Graphics.
//
// ALSO FLIPPABLE AT RUNTIME (developer window, Render tab), which is sound for three reasons and
// would be a landmine without any one of them:
//   - the graph is rebuilt from scratch every frame (SceneRenderer::Render -> RenderGraph::Reset),
//     so the read above happens per frame, on the main thread, before ExecuteParallel;
//   - the barrier compile cache carries the pass QUEUE in its key (CompileInputsUnchanged), so a
//     flip misses the slot instead of serving barriers compiled for the other queue;
//   - SubmitTimeline::BeginBatch sets the batch queue explicitly, so a pooled slot cannot keep the
//     queue it had last frame.
// The ON->OFF direction is already exercised mid-session by `--rt-force-as-fail` (step 11): both
// async passes vanish from the graph while the two-queue machinery stays live.
// "--async-pass=<list>": which passes are ALLOWED on the async compute queue, by name. Four of the
// passes that ask for it are listed (Main_BuildAS, Main_ObjectCompute, Main_RTTrace, Main_CloudTrace;
// Main_CloudShadow is not), and `--no-async-compute`
// is all-or-nothing -- which proves the second queue is involved in a hang but not WHICH pair of
// passes. This narrows that in one repro each instead of by argument.
// Empty string = the default, every pass keeps whatever queue it asked for.
// Examples: `--async-pass=none`, `--async-pass=BuildAS`, `--async-pass=BuildAS,RTTrace`.
inline bool g_asyncPassBuildAS = true;
inline bool g_asyncPassBuildAS_game = true;
inline const bool g_asyncPassBuildAS_knob = ::knob::Register(g_asyncPassBuildAS_game, g_asyncPassBuildAS, "render::g_asyncPassBuildAS");
inline bool g_asyncPassObjectCompute = true;
inline bool g_asyncPassObjectCompute_game = true;
inline const bool g_asyncPassObjectCompute_knob = ::knob::Register(g_asyncPassObjectCompute_game, g_asyncPassObjectCompute, "render::g_asyncPassObjectCompute");
inline bool g_asyncPassRtTrace = true;
inline bool g_asyncPassRtTrace_game = true;
inline const bool g_asyncPassRtTrace_knob = ::knob::Register(g_asyncPassRtTrace_game, g_asyncPassRtTrace, "render::g_asyncPassRtTrace");
inline bool g_asyncPassCloudTrace = true;
inline bool g_asyncPassCloudTrace_game = true;
inline const bool g_asyncPassCloudTrace_knob = ::knob::Register(g_asyncPassCloudTrace_game, g_asyncPassCloudTrace, "render::g_asyncPassCloudTrace");

inline bool g_noAsyncCompute = false;
inline bool g_noAsyncCompute_game = false;
inline const bool g_noAsyncCompute_knob = ::knob::Register(g_noAsyncCompute_game, g_noAsyncCompute, "render::g_noAsyncCompute");

// Frame pacing: UE's two independent switches, both default off exactly as UE ships them.
//   g_vsync  = r.VSync (ConsoleManager.cpp:4330, default 0) with rhi.SyncInterval 1
//              (RHIUtilities.cpp:91). SwapchainManager::Present owns the flag rule.
//   g_maxFps = t.MaxFPS (UnrealEngine.cpp:12136, default 0 = uncapped). App::Run sleeps out the
//              rest of 1/maxFps the way UEngine::UpdateTimeAndHandleMaxTickRate does.
// They exist because uncapped, a 3 ms frame holds the GPU at 99 % with three frames queued and
// never leaves it idle, and a browser playing video on the next monitor drops frames.
// Measured 2026-09-22, 4090, boot level, one Release binary:
//   uncapped          3.26 ms  99 %  329 W
//   maxFps 120        8.33 ms  51 %  207 W
//   vsync (240 Hz)    4.17 ms  88 %  302 W
// On a fast panel it is the cap, not vsync, that gives the GPU back.
// Floor 10: App::Run clamps deltaTime to 0.1 s, so below 10 fps the simulation would run slower
// than the wall clock -- and a 1 fps cap would leave the UI that undoes it barely usable.
inline constexpr int kMaxFpsFloor = 10;
inline constexpr int kMaxFpsCeiling = 1000;
inline bool g_vsync = false;
inline bool g_vsync_game = false;
inline const bool g_vsync_knob = ::knob::Register(g_vsync_game, g_vsync, "render::g_vsync");
inline int g_maxFps = 0;
inline int g_maxFps_game = 0;
inline const bool g_maxFps_knob = ::knob::Register(g_maxFps_game, g_maxFps, "render::g_maxFps");

// 0 (or less) = uncapped; anything else lands in [kMaxFpsFloor, kMaxFpsCeiling].
inline int ClampMaxFps(int fps)
{
    if (fps <= 0) { return 0; }
    return fps < kMaxFpsFloor ? kMaxFpsFloor : (fps > kMaxFpsCeiling ? kMaxFpsCeiling : fps);
}

// `--dr-check`: poll GetDeviceRemovedReason() once per BeginFrame, so a device removal leaves a
// file behind no matter where it surfaces — a failed Present, a fence wait that never returns, a
// TDR between frames.
//
// DEFAULT OFF, by request. Not because of cost: it was measured at **0.207 us** per call (20000
// calls, three Release runs: 0.2060 / 0.2069 / 0.2109), which once per frame against a ~3270 us CPU
// frame is 0.006 % — some fifty times under the 0.6 % run-to-run spread, i.e. unmeasurable. Off is
// a deliberate choice to keep the frame loop free of a diagnostic nobody is currently using.
//
// The report from Present's own catch block is NOT gated by this and always runs: that path costs
// nothing until something has already gone wrong, so there is no reason to be able to lose it. The
// poll is what additionally catches a removal that never reaches Present — turn it on when hunting
// one (the open async-toggle report is exactly that case).
inline bool g_deviceRemovalCheck = false;
inline bool g_deviceRemovalCheck_game = false;
inline const bool g_deviceRemovalCheck_knob = ::knob::Register(g_deviceRemovalCheck_game, g_deviceRemovalCheck, "render::g_deviceRemovalCheck");
} // namespace render
