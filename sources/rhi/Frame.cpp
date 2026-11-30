#include "rhi/Frame.h"

#include <cassert>

#include <algorithm>
#include <chrono>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "core/logging/Log.h"
#include "core/diagnostics/BootProfile.h" // R4.5e3: Submit's buckets
#include "core/threading/RenderThread.h" // threading::g_rhiThreadEnabled
#include "rhi/DeviceRemovalWatch.h"
#include "rhi/FrameResource.h"
#include "rhi/SubmitTopology.h"
#include "rhi/SwapchainManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/threading/Knob.h"
#include "core/threading/ThreadRole.h"
#include "core/threading/RenderThread.h"

namespace rhi
{
namespace
{
// R16.10: WaitForPreviousFrame by call site. Rare (idle points), so a mutex and a short vector.
struct GpuIdleSite
{
    const char* file = nullptr;
    std::uint32_t line = 0;
    std::uint32_t count = 0;
    std::uint32_t fromGame = 0; // of them, from the game half (a park as well as the idle)
    double ms = 0.0;
};
std::mutex g_gpuIdleMutex;
std::vector<GpuIdleSite> g_gpuIdleSites;
std::uint64_t g_gpuIdleSessionCount = 0;
double g_gpuIdleSessionMs = 0.0;

// "sources/editor/commands/SpawnMeshCommand.cpp" -> "editor/commands/SpawnMeshCommand.cpp" (the compiler's full path).
std::string_view ShortSourcePath(const char* file)
{
    std::string_view p(file ? file : "?");
    for (const std::string_view root : { std::string_view("sources\\"), std::string_view("sources/") })
    {
        const size_t at = p.rfind(root);
        if (at != std::string_view::npos) { return p.substr(at + root.size()); }
    }
    return p;
}

void NoteGpuIdleWait(const std::source_location& where, bool fromGame, double ms)
{
    std::lock_guard<std::mutex> lock(g_gpuIdleMutex);
    ++g_gpuIdleSessionCount;
    g_gpuIdleSessionMs += ms;
    auto it = std::find_if(g_gpuIdleSites.begin(), g_gpuIdleSites.end(), [&](const GpuIdleSite& s) {
        return s.line == where.line() && std::strcmp(s.file, where.file_name()) == 0;
    });
    if (it == g_gpuIdleSites.end())
    {
        g_gpuIdleSites.push_back(GpuIdleSite{ where.file_name(), where.line(), 0u, 0u, 0.0 });
        it = g_gpuIdleSites.end() - 1;
    }
    ++it->count;
    if (fromGame) { ++it->fromGame; }
    it->ms += ms;
}
} // namespace

void Frame::WaitForFrame(UINT frameIndex) {
    scheduler_.WaitForFrame(frameIndex);
}

void Frame::SignalFrame(UINT frameIndex, std::uint64_t frameNumber) {
    // Step 2: both queues, one value. device_.ComputeQueue() is null when the device refused one, which
    // FrameScheduler handles by advancing the compute fence from the CPU instead.
    scheduler_.SignalFrame(device_.Queue(), device_.ComputeQueue(), frameIndex, frameNumber);
}

void Frame::LogGpuIdleWaits(double seconds)
{
    std::vector<GpuIdleSite> sites;
    std::uint64_t sessionCount = 0;
    double sessionMs = 0.0;
    {
        std::lock_guard<std::mutex> lock(g_gpuIdleMutex);
        sites.swap(g_gpuIdleSites);
        sessionCount = g_gpuIdleSessionCount;
        sessionMs = g_gpuIdleSessionMs;
    }
    if (sites.empty()) { return; }
    std::sort(sites.begin(), sites.end(), [](const GpuIdleSite& a, const GpuIdleSite& b) { return a.ms > b.ms; });
    std::uint32_t total = 0;
    double totalMs = 0.0;
    std::string list;
    for (const GpuIdleSite& s : sites)
    {
        total += s.count;
        totalMs += s.ms;
        if (!list.empty()) { list += ", "; }
        list += std::format("{}:{} x{}{} ({:.1f} ms)", ShortSourcePath(s.file), s.line, s.count,
                            s.fromGame != 0u ? std::format(" ({} game)", s.fromGame) : std::string(), s.ms);
    }
    LOG_INFO(logging::LogCategory::RenderRhi, "gpu idle waits: {} in {:.0f} s, {:.1f} ms (session: {}, {:.1f} ms): {}", total,
             seconds, totalMs, sessionCount, sessionMs, list);
}

void Frame::WaitForPreviousFrame(std::source_location where) {
    // R16.10: counted and timed by its caller (LogGpuIdleWaits), whatever it waits for.
    CPU_SCOPE(ProfilerScopes::kGpuIdleWait);
    const auto waitStart = std::chrono::steady_clock::now();
    struct Note
    {
        const std::source_location& where;
        bool fromGame;
        std::chrono::steady_clock::time_point start;
        ~Note()
        {
            NoteGpuIdleWait(where, fromGame,
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    } note{ where, threading::CurrentRole() == threading::ThreadRole::Game, waitStart };
    // Fully wait for the GPU (for resize/destructor) — step 2: BOTH queues.
    //
    // This is the ONE function every idle path in the engine funnels through: ~50 call sites across
    // level switch, resize, editor commands, thumbnail eviction, screenshots and shutdown all call
    // it rather than touching the scheduler. That is why making it queue-correct here makes all of
    // them queue-correct, and why the plan puts this in step 2 instead of the hardening step — the
    // gates for every step in between are exactly that churn.
    // Game thread plan section 3.7: from the game half this is also where the render half PARKS -- until the next
    // hand-over the game may change what the render half walks (the scene's membership, the targets, the queue).
    const bool fromGame = threading::CurrentRole() == threading::ThreadRole::Game;
    if (fromGame)
    {
        threading::ParkRender(); // G8: a render thread finishes its frame in flight first (no thread: nothing)
        threading::NoteRenderParked();
    }
    FlushHandOverSubmits(); // G7: the game's deferred GPU work goes first, so the idle below covers it
    rhi_.Flush();           // G10: everything handed to the queues' road has reached them
    scheduler_.WaitForGpuIdle(device_.Queue(), device_.ComputeQueue());
    if (fromGame)
    {
        // G5: a parked render half takes the game's knobs at once -- a live setter that parks (a target rebuild)
        // reads the value the game half just set.
        knob::Exchange();
    }
}

bool Frame::HandOverSubmitsGoNow() const
{
    const threading::ThreadRole role = threading::CurrentRole();
    return role == threading::ThreadRole::Render || role == threading::ThreadRole::Sync ||
           (role == threading::ThreadRole::Game && threading::RenderParked());
}

void Frame::ExecuteOrDefer(ID3D12CommandList* list)
{
    if (!list) { return; }
    NoteWork(); // R8.1: handed out now, whether it goes at once or at the hand-over
    if (HandOverSubmitsGoNow())
    {
        FlushHandOverSubmits(); // keep the queue order: anything deferred before this goes first
        Microsoft::WRL::ComPtr<ID3D12CommandList> keep(list);
        rhi_.Run([this, keep]()
        {
            ID3D12CommandList* l = keep.Get();
            device_.Queue()->ExecuteCommandLists(1, &l);
        });
        return;
    }
    std::lock_guard<std::mutex> lock(handOverMutex_);
    HandOverOp op;
    op.list = list;
    handOverOps_.push_back(std::move(op));
}

bool Frame::SignalOrDefer(ID3D12Fence* fence, UINT64 value)
{
    if (!fence) { return false; }
    if (HandOverSubmitsGoNow())
    {
        FlushHandOverSubmits();
        if (!rhi_.Threaded())
        {
            return SUCCEEDED(device_.Queue()->Signal(fence, value));
        }
        Microsoft::WRL::ComPtr<ID3D12Fence> keep(fence);
        rhi_.Run([this, keep, value]()
        {
            if (FAILED(device_.Queue()->Signal(keep.Get(), value)))
            {
                LOG_ERROR(logging::LogCategory::RenderRhi, "a fence signal failed (value {})", value);
            }
        });
        return true;
    }
    std::lock_guard<std::mutex> lock(handOverMutex_);
    HandOverOp op;
    op.fence = fence;
    op.value = value;
    handOverOps_.push_back(std::move(op));
    return true;
}

void Frame::FlushHandOverSubmits()
{
    std::vector<HandOverOp> ops;
    {
        std::lock_guard<std::mutex> lock(handOverMutex_);
        if (handOverOps_.empty()) { return; }
        ops.swap(handOverOps_);
    }
    TC_CHECK_THREAD(HandOverSubmitsGoNow(), "render|sync, or game with the render half parked",
                    "rhi::Frame::FlushHandOverSubmits");
    rhi_.Run([this, ops = std::move(ops)]()
    {
        for (const HandOverOp& op : ops)
        {
            if (op.list)
            {
                ID3D12CommandList* list = op.list.Get();
                device_.Queue()->ExecuteCommandLists(1, &list);
            }
            else if (op.fence && FAILED(device_.Queue()->Signal(op.fence.Get(), op.value)))
            {
                LOG_ERROR(logging::LogCategory::RenderRhi, "hand-over: a deferred fence signal failed (value {})",
                          op.value);
            }
        }
    });
}
void Frame::WaitForSlot(UINT slot, bool deviceRemovalCheck)
{
    if (rhi_.Threaded() != threading::g_rhiThreadEnabled)
    {
        rhi_.SetThreaded(threading::g_rhiThreadEnabled);
    }
    WaitForSubmissionBeforeLast();
    if ((Device::GbvEnabled() || deviceRemovalCheck) && frameNumber_ <= 64 && (frameNumber_ & (frameNumber_ - 1)) == 0)
    {
        render::RefreshDeviceRemovalWatch();
    }

    // Wait for the GPU using its back buffer fence value
    WaitForFrame(slot);
    if (render::g_uploadRingCheck) {
        scheduler_.GetFrameResource(slot)->VerifyUpload("while the GPU had it");
    }
}

void Frame::BeginSlot(UINT slot, FrameResource* resources, ID3D12Device* device)
{
    ++frameNumber_;

    // Step 2: the invariant this whole step exists to protect (R6). Everything below recycles
    // per-frame state — command allocators, the descriptor and sampler rings, the upload ring — on
    // the assumption that the GPU is done with this SLOT. That is now a two-queue question, and a
    // path that resets the pools without having waited would corrupt silently: the symptom is a
    // descriptor address handed out twice, which GBV reports as a wrong descriptor TYPE somewhere
    // else entirely. Debug-only; WaitForFrame (WaitForSlot) is what makes it true.
    assert(scheduler_.IsFrameComplete(slot) &&
           "BeginFrame: per-frame pools reused before BOTH queues passed this slot's fence");

    // Reset per-frame pools
    if (resources) {
        resources->ResetCommandAllocators(device);
        resources->ResetCommandListsUsage();
        resources->GetDescAlloc().ResetPerFrame();
        resources->GetSamplerAlloc().ResetPerFrame();
        resources->ResetUpload();
    }
}


void Frame::Submit(const FrameSubmit& submit, SwapchainManager& swapchain)
{
    FrameResource* ringChecked = render::g_uploadRingCheck ? scheduler_.GetFrameResource(submit.frameIndex) : nullptr;
    if (ringChecked) {
        ringChecked->VerifyUpload("before the queue took it");
    }
    {
        CPU_SCOPE(ProfilerScopes::kService3);
        // Step 3's ordering probe: make the graphics queue wait for LAST frame's compute signal
        // before it starts this frame's work. A GPU-side wait — the CPU does not block. The value
        // is from the previous frame, so the signal was always submitted before this wait and the
        // pair can never deadlock.
        if (submit.orderProbe && asyncOrderProbeValue_.valid()) {
            scheduler_.WaitCrossQueue(device_.Queue(), asyncOrderProbeValue_);
        }

        // --- Step 6: per-queue submission with the graph's cross-queue fence edges (D2) ---
        //
        // Segments are submitted in BATCH ORDER, which is the order the graph unrolled them in.
        // Before a segment that carries a cross-queue wait, the producing queue is told to signal
        // (SignalCrossQueue) and this queue to wait (WaitCrossQueue) — both GPU-side, so the CPU
        // never blocks on a dependency between queues.
        //
        // A segment WITHOUT a wait is submitted with no synchronisation at all. That is the whole
        // point: two adjacent segments on different queues run concurrently unless the graph said
        // they must not. Ordering them "just in case" would delete the overlap this plan exists to
        // create.
        //
        // With every pass on Graphics there is exactly ONE segment, no waits, and this collapses to
        // the single ExecuteCommandLists it replaced.
        // The signal for batch B is enqueued IMMEDIATELY AFTER B's own segment, not at the moment
        // its consumer is submitted. That distinction is the whole difference between a fence edge
        // and a barrier across the frame: a signal issued later means "everything submitted to this
        // queue so far", which is almost always far more than the graph asked for. Measured on the
        // first cut of this loop — RTTrace ended up waiting for the entire graphics prefix and
        // overlapped the small light passes instead of Pass_VsmPageRender.
        crossQueueSignals_.clear();
        // Counted here rather than at graph-build time: what the developer window's async toggle
        // has to answer for is what reached the QUEUE, not what the graph intended. Reset per
        // frame, so the numbers describe this frame and cannot go stale when the toggle flips.
        render::g_asyncComputeLists = 0;
        render::g_crossQueueWaits = 0;
        for (const auto& seg : segments_[submit.frameIndex]) {
            const bool isCompute = (seg.queue == RenderQueue::AsyncCompute);
            UINT64 edgeWait = 0;
            UINT64 edgeSignal = 0;
            ID3D12CommandQueue* q = isCompute ? device_.ComputeQueue() : device_.Queue();
            if (q == nullptr) {
                RendererInvariantFailure("rhi::Frame::Submit: a segment targets a queue that does not exist");
            }
            if (seg.waitForBatch != SubmitTimeline::kNoCrossQueueWait) {
                FrameScheduler::CrossQueuePoint value{};
                for (const auto& sig : crossQueueSignals_) {
                    if (sig.first == seg.waitForBatch) { value = sig.second; break; }
                }
                if (!value.valid()) {
                    RendererInvariantFailure("rhi::Frame::Submit: cross-queue wait "
                                             "for a batch that was never signalled (segment order broken)");
                }
                scheduler_.WaitCrossQueue(q, value);
                ++render::g_crossQueueWaits;
                edgeWait = value.value;
            }
            if (!seg.lists.empty()) {
                // Bucketed, not scoped: this runs several times per frame forever. Under GBV the
                // runtime patches and validates every list HERE, which is the first place to look
                // when a frame costs seconds instead of milliseconds.
                const auto execBegin = std::chrono::steady_clock::now();
                q->ExecuteCommandLists(static_cast<UINT>(seg.lists.size()), seg.lists.data());
                if (boot::g_frameProfiling) {
                    boot::AddBucket("D3D12 ExecuteCommandLists",
                                    std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - execBegin).count(),
                                    isCompute ? "compute queue" : "graphics queue");
                    boot::AddCount("command lists submitted", static_cast<long long>(seg.lists.size()));
                }
                if (isCompute) {
                    render::g_asyncComputeLists += static_cast<std::uint32_t>(seg.lists.size());
                }
            }
            if (seg.signalAfter) {
                const FrameScheduler::CrossQueuePoint sig = scheduler_.SignalCrossQueue(q);
                crossQueueSignals_.emplace_back(seg.lastBatch, sig);
                edgeSignal = sig.value;
            }
            {
                render::SubmitEdge& e = render::g_submitEdgeRing[render::g_submitEdgeNext];
                e.frame = submit.totalFrame;
                e.compute = isCompute;
                e.lists = static_cast<unsigned>(seg.lists.size());
                e.waitValue = edgeWait;
                e.signalValue = edgeSignal;
                render::g_submitEdgeNext = (render::g_submitEdgeNext + 1) % render::kSubmitEdgeRing;
                if (render::g_submitEdgeCount < render::kSubmitEdgeRing) { ++render::g_submitEdgeCount; }
            }
        }
    }
    if (ringChecked) {
        ringChecked->VerifyUpload("during ExecuteCommandLists");
    }

    // Step 2's proof device: a deliberately EMPTY compute submission, so the two-queue frame fence
    // is exercised by something real rather than by a queue that never receives work. Opens a
    // COMPUTE list, closes it, submits it — no barriers, no dispatches, nothing to get wrong. The
    // signal that follows in SignalFrame then genuinely orders behind a GPU submission on that
    // queue, which is what makes "the slot waits for both" a claim with evidence.
    //
    // Off by default (`--async-empty-submit`); step 8 replaces it with the first real pass.
    if (submit.emptyCompute != nullptr && device_.ComputeQueue() != nullptr) {
        ID3D12CommandList* lists[] = { submit.emptyCompute };
        device_.ComputeQueue()->ExecuteCommandLists(1, lists);
        // Step 3 acceptance: a KNOWN-ORDERED cross-queue pair, so the shared timebase can be checked
        // rather than assumed. The compute queue signals here; the next frame's graphics submission
        // waits on that value before it starts (above). The trace must then show every
        // `Async.EmptySubmit` ending before the following `GPU.Frame` begins -- if the two rows were
        // calibrated independently and wrongly, that ordering would not hold.
        //
        // This deliberately SERIALISES the two queues, so it is its own flag and never on by default.
        if (submit.orderProbe) {
            asyncOrderProbeValue_ = scheduler_.SignalCrossQueue(device_.ComputeQueue());
        }
    }

    {
        CPU_SCOPE(ProfilerScopes::kService4);
        // Present is the most likely place a device removal surfaces; it throws, and the caller -- the RHI operation
        // Renderer::ExecuteTimelineAndPresent hands the road -- reports the removal before rethrowing (R4.5e: the report is
        // the renderer's). BeginFrame's per-frame check catches the cases that never reach here.
        {
            const auto presentBegin = std::chrono::steady_clock::now();
            swapchain.Present(submit.vsync);
            if (boot::g_frameProfiling) {
                boot::AddBucket("DXGI Present",
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - presentBegin).count(),
                                "swapchain");
            }
        }
    }
    SignalFrame(submit.frameIndex, submit.totalFrame);
    // G10a: the slot ExecuteTimelineAndPresent predicted for the next frame is the swapchain's (an RHI thread's next
    // frame records into it before this Present runs).
    const UINT actualNext = swapchain.CurrentBackBufferIndex();
    if (actualNext != submit.predictedNext)
    {
        LOG_ERROR_ONCE(logging::LogCategory::RenderRhi,
                       "frame submit: the swapchain's next backbuffer is {} where {} was predicted (frame {})",
                       actualNext, submit.predictedNext, submit.totalFrame);
    }
}

} // namespace rhi
