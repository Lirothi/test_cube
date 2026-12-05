#pragma once
// Architecture plan R23.1 (docs/architecture_review_plan.md): what a pass's Prepare and body see of the render graph --
// its context, the uses it registers, the states it declares, the list's name -- without the graph (RenderGraph.h) and
// the renderer behind it. A renderable, the bloom and the RT build name the context; the graph's own translation units
// include the graph. The context's methods that reach the renderer or the graph's switches are in
// RenderGraphPassContext.cpp.
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include <d3d12.h>

#include "core/containers/inl_vector.h"
#include "rendering/core/GbvPassFilter.h"
#include "rendering/core/RenderPass.h"
#include "rhi/RenderQueue.h"
#include "rhi/RendererInvariantFailure.h"
#include "rhi/ThreadCL.h"

class Renderer;

// A resource state a pass declares it needs before it runs. The pass body applies them with
// ctx.ApplyDeclaredStates(cl) and its Prepare registers them with ctx.UseDeclared(), so they are
// compiled into real barriers ahead of execution like every other registered use.
struct ResourceStateDecl {
    ID3D12Resource* resource = nullptr;   // null entries are skipped
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};
// Capacity 10 was exactly the VSM-mode lighting pass's declaration count, so P6B item 7 adding
// ONE more (the AO target it now samples) overflowed it. inl_vector only ASSERTS on overflow,
// which means Debug aborts and RELEASE SILENTLY CORRUPTS -- the Release build looked fine and
// was writing past the inline storage. Sized with headroom rather than to the current maximum.
using ResourceStateDeclList = tc::inl_vector<ResourceStateDecl, 16>;

// --- Barrier plan, Part A step A.1s (see docs/enhanced_barriers_migration_plan.md) ---
//
// A pass may supply a Prepare callback that runs per frame, SERIALLY, before any
// recording begins, and registers every resource state the pass will need via
// ctx.Use(). The registrations are ORDERED and repeatable: the same resource appears
// once per point at which the pass needs it in a different state, which is the normal
// case (VirtualShadowMap::RecordPageRender moves nine resources through 2-3 states).
// ctx.NextPoint() closes one barrier point and opens the next; the pass body marks the
// same boundaries with ctx.Barrier(cl, n).
//
// At Step 7 these registrations became the ONLY source of barriers: CompileBarriers turns them
// into D3D12_RESOURCE_BARRIER arrays before any body records, and Renderer::Transition emits the
// array for the point the body has reached. Every pass has a Prepare — a pass without one would
// now hit the invariant failure in Renderer::Transition rather than silently lose its barriers.
struct ResourceUse {
    ID3D12Resource*       resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    std::uint32_t         point = 0; // barrier point within the pass
};

// Registrations live in ONE arena per graph, not a list per pass: a per-pass inline
// list costs sizeof(list) x MaxPasses on the stack (a RenderGraph is a stack local in
// SceneRenderer::Render), which at 48 entries/pass added ~36 KB and tripped C6262.
// One append-only arena also matches how the compile reads them — in order.
// Capacity scales with the pass count; Use() hard-fails on overflow because
// inl_vector only asserts, i.e. is UNCHECKED in Release.
// Per-pass budget for both registered uses and observed transitions. 8 was too small —
// Compose declares 8 states alone and its body adds more. Lives entirely in the heap-side
// PrepareState, so raising it costs no stack (see the C6262 note in the plan's Executor Guide).
// 24 in turn was too small for Main_Transparent, whose driver alone performs 15 and whose
// fan-out chunks each add two more.
inline constexpr std::size_t kResourceUsesPerPassBudget = 48;
// Architecture plan R18.8b: the comparator's per-pass log of what a body transitioned, sized on its own. Tied to the
// budget above it overflowed every frame on Main_ObjectCompute: in Debug each particle emitter makes ~5 transitions
// (its debug readback's round trip too), 12 of them on wind_test, and an overflowed pass is not compared at all.
inline constexpr std::size_t kObservedTransitionsPerPass = 256;

// Debug name for a pass's command list: PIX, GBV and the breadcrumb dump all read it, so the
// list a body records into is named after the pass that opened it. Call right after BeginCL.
// R4: lives here rather than in the SceneRenderer's internal header because the RT AS build
// moved out of sources/app/scene/ and records a pass of its own.
// Also where `--gbv-passes` gives the list its GBV patch mode: this is the one call that every
// list a pass records into goes through -- BeginCL's, a body's own BeginThreadCommandList, and each
// fan-out worker's -- so naming the list and choosing what validates it cannot disagree.
namespace render {
// DRED is armed (rhi::Device::DredArmed, set by Renderer::Init): every pass also leaves a marker with its name in
// its list, which DRED 1.2 reports as the breadcrumb context of the ops after it -- the pass a hang stopped in,
// inside a list a group of passes shares (whose name is only its last member's). Renderer::DumpDredBreadcrumbs.
inline bool g_passMarkers = false;
} // namespace render

inline void SetCommandListName(ID3D12GraphicsCommandList* cl, RenderPass pass)
{
    const auto nameW = RenderPassToWString(pass);
    if (!nameW.empty() && cl)
    {
        cl->SetName(nameW.data());
        if (render::g_passMarkers)
        {
            // Metadata 0 = a UTF-16 string (PIX's WINPIX_EVENT_UNICODE_VERSION); the names are literals, so the
            // view ends at a terminator.
            cl->SetMarker(0u, nameW.data(), static_cast<UINT>((nameW.size() + 1u) * sizeof(wchar_t)));
        }
    }
    render::gbv::ApplyPassPatchMode(cl, pass);
}

namespace render {
// Resource DEBUG NAME, not just the pointer: a bare address makes mapping a diagnostic back to a
// `Use` call guesswork. Most engine resources get SetName() at creation; unnamed ones fall back to
// the address.
//
// Takes ID3D12Object, not ID3D12Resource: command lists carry debug names too, and step 6's
// submit-order dump needs exactly this formatting for them. One definition, so the barrier
// comparator, step 5's queue-legality check and that dump can never disagree about a name.
inline void DebugObjectLabel(ID3D12Object* res, char* out, size_t outSize)
{
    out[0] = '\0';
    if (!res) { std::snprintf(out, outSize, "<null>"); return; }
    wchar_t wide[128] = {};
    UINT bytes = sizeof(wide) - sizeof(wchar_t);
    if (SUCCEEDED(res->GetPrivateData(WKPDID_D3DDebugObjectNameW, &bytes, wide)) && wide[0]) {
        std::snprintf(out, outSize, "%ls", wide);
        return;
    }
    std::snprintf(out, outSize, "%p", static_cast<const void*>(res));
}
} // namespace render

struct RenderGraphPassContext {
    // Shared command-list state for a CL group (step 5). Lives on the group
    // task's stack; every member's context points at the same instance so they
    // record into one CL. Opened lazily on the first BeginCL (an all-early-out
    // group emits no CL); the group closes it once after its last member.
    struct GroupCL {
        rhi::ThreadCL shared{};
        bool opened = false;
    };

    Renderer* renderer = nullptr;
    size_t      batchIndex = (size_t)-1;
    RenderPass  pass{};
    const ResourceStateDeclList* declares = nullptr;
    GroupCL* groupCL = nullptr; // non-null => this pass is a member of a CL group

    // A.1s: the Prepare sink — the owning graph's arena, plus its capacity so Use()
    // can bounds-check without knowing the graph's template parameter. Non-null ONLY
    // while a Prepare callback runs; null during Record, which is what makes a stray
    // Use() there inert instead of appending into another pass's range.
    ResourceUse*  useArena = nullptr;
    std::uint32_t* useCount = nullptr;   // live size of the arena
    std::uint32_t  useCapacity = 0;
    std::uint32_t* usePoint = nullptr;

    // Async-compute step 4 (D1): the queue this pass was registered on. Read-only to the body —
    // a pass cannot change its own queue, because the barrier compile has already run by then.
    RenderQueue queue = RenderQueue::Graphics;

    // The command-list TYPE this pass's queue needs. Its own function so the mapping lives in one
    // place: step 6 submits per queue and step 8 moves the first pass, and both must agree with
    // whatever a body already opened.
    D3D12_COMMAND_LIST_TYPE CommandListType() const
    {
        return (queue == RenderQueue::AsyncCompute) ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                                    : D3D12_COMMAND_LIST_TYPE_DIRECT;
    }

    // Provision the pass's command list. Ungrouped: a fresh list of the pass's own queue type,
    // closed into the batch by EndCL. Grouped: the group's shared list (opened on first call), and
    // EndCL is a no-op — the group closes it after its last member.
    // Pass bodies are agnostic: same shape either way, only the provider differs.
    rhi::ThreadCL BeginCL(ID3D12PipelineState* initialPSO = nullptr) const;

    // --retire-selftest=pass: the armed pass's open list, once (render::g_passSelfTestHook).
    void RunSelfTestHook(ID3D12GraphicsCommandList* cl) const;

    // --crash-selftest=pass-throw@<Pass>:deep: the armed pass throws here, inside its body, its list just opened.
    void ThrowIfDeepSelfTest() const;

    void EndCL(rhi::ThreadCL& t) const;

    // Registers the pass's declared resource states on the given (just-opened)
    // command list. Call once, right after BeginCL, on the command list that
    // must observe the declared states first. In a group each member calls this
    // at its own recording position, so the tracker places intra-CL barriers
    // exactly between members (see step 5d).
    void ApplyDeclaredStates(ID3D12GraphicsCommandList* cl) const;

    // --- A.1s: Prepare-side registration (valid only inside a Prepare callback) ---

    // Register that this pass needs `resource` in `state` at the current barrier
    // point. Call in the order the pass actually needs them; repeats are expected.
    void Use(ID3D12Resource* resource, D3D12_RESOURCE_STATES state) const
    {
        if (!useArena || !useCount || !resource) { return; }
        if (*useCount >= useCapacity) {
            // Raising the budget is the fix; silently dropping a Use means a missing
            // barrier, which corrupts invisibly. Never downgrade this to an assert.
            RendererInvariantFailure("RenderGraph::Use: resource-use arena exhausted (raise kResourceUsesPerPassBudget)");
        }
        // Architecture plan R18.8 (review 10.6.4): the barrier points are bounded by the same budget, and NextPoint
        // counts them without one. A use past it was skipped by the compile -- a barrier never emitted.
        if (usePoint && *usePoint >= kResourceUsesPerPassBudget) {
            RendererInvariantFailure("RenderGraph::Use: a barrier point past kResourceUsesPerPassBudget (its barriers would never be emitted)");
        }
        // Async-compute step 5 (D6): queue legality is checked HERE, at registration, where the
        // pass, the resource and the state are all in hand and the message can name all three.
        // Waiting for the debug layer means the failure surfaces as a barrier error on some other
        // resource three passes later — the compile advances its model past a barrier that could
        // never be emitted, and everything downstream of it gets a wrong before-state.
        if (queue == RenderQueue::AsyncCompute) { CheckAsyncQueueLegality(resource, state); }
        useArena[*useCount] = ResourceUse{ resource, state, usePoint ? *usePoint : 0u };
        ++(*useCount);
    }

    // Step 5: the two things an AsyncCompute pass may not register. Out of line so `Use` stays a
    // straight-line append on the path every pass takes.
    void CheckAsyncQueueLegality(ID3D12Resource* resource, D3D12_RESOURCE_STATES state) const;

    // Register everything the pass already lists in its AddPass `declares`. Most bodies
    // open with ApplyDeclaredStates(cl), so this reproduces exactly that — the right
    // starting point when converting a pass. Anything the body transitions BEYOND its
    // declarations still needs its own Use() call; the comparator names those.
    void UseDeclared() const
    {
        if (!declares) { return; }
        for (const ResourceStateDecl& decl : *declares) { Use(decl.resource, decl.state); }
    }

    // Close the current barrier point and open the next. The pass body emits the
    // matching boundary with Barrier(cl, n) using the same index.
    void NextPoint() const
    {
        if (usePoint) { ++(*usePoint); }
    }

    // --- A.1s: Record-side emission (DORMANT) ---

    // Will replay the precomputed barrier array compiled for (this pass, point).
    // A.1s emits nothing: passes still transition through Renderer::Transition, so
    // adding a call here today changes no behavior. A.2s builds the arrays and
    // compares them against the tracker; A.6s makes them authoritative.
    void Barrier(ID3D12GraphicsCommandList* cl, std::uint32_t point) const
    {
        (void)cl;
        (void)point;
    }
};
