// Architecture plan R23.1: the out-of-line methods of RenderGraphPassContext (RenderGraphPassContext.h) -- the ones
// that reach the renderer or the graph's switches (RenderGraphKnobs.h), moved from RenderGraph.h as they were.
#include "rendering/core/RenderGraphPassContext.h"

#include <cstdio>
#include <stdexcept>

#include "rendering/core/RenderGraphKnobs.h"
#include "rendering/core/Renderer.h"
#include "rhi/BarrierTranslation.h"

Renderer::ThreadCL RenderGraphPassContext::BeginCL(ID3D12PipelineState* initialPSO) const
{
    if (groupCL) {
        // A CL GROUP shares one list, so its members share one queue — the group's, which is
        // DIRECT. Step 5 makes "an AsyncCompute pass inside a CL group" fail fast rather than
        // silently record onto the wrong queue here; until then no pass is async, so this
        // branch is unreachable with anything but Graphics.
        if (!groupCL->opened) {
            groupCL->shared = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT, initialPSO);
            groupCL->opened = true;
            // --gbv-passes: one list, one mode. EndCLGroup made every member listed if any was,
            // so the first member's verdict is the group's.
            render::gbv::ApplyPassPatchMode(groupCL->shared.cl, pass);
        }
        ThrowIfDeepSelfTest();
        RunSelfTestHook(groupCL->shared.cl);
        return groupCL->shared;
    }
    Renderer::ThreadCL t = renderer->BeginThreadCommandList(CommandListType(), initialPSO);
    render::gbv::ApplyPassPatchMode(t.cl, pass); // also on a body that never names its list
    ThrowIfDeepSelfTest();
    RunSelfTestHook(t.cl);
    return t;
}

void RenderGraphPassContext::RunSelfTestHook(ID3D12GraphicsCommandList* cl) const
{
    if (render::g_passSelfTestHookPass.load(std::memory_order_relaxed) != static_cast<int>(pass)) { return; }
    if (const render::PassSelfTestHook hook = render::g_passSelfTestHook.exchange(nullptr)) { hook(cl); }
}

void RenderGraphPassContext::ThrowIfDeepSelfTest() const
{
    if (render::g_passThrowSelfTestDeep.load(std::memory_order_relaxed) &&
        render::g_passThrowSelfTest.load(std::memory_order_relaxed) == static_cast<int>(pass) &&
        !render::g_passThrowSelfTestThrown.exchange(true)) {
        throw std::runtime_error("the crash self-test's exception inside a pass body, its command list open "
                                 "(--crash-selftest=pass-throw@<Pass>:deep)");
    }
}

void RenderGraphPassContext::EndCL(Renderer::ThreadCL& t) const
{
    if (groupCL) {
        return; // group owns the shared list's lifecycle (closed after last member)
    }
    // Lone list in its own batch -> local order 0.
    renderer->EndThreadCommandList(t, batchIndex, 0);
}

void RenderGraphPassContext::ApplyDeclaredStates(ID3D12GraphicsCommandList* cl) const
{
    if (!renderer || !declares || !cl) { return; }
    for (const ResourceStateDecl& decl : *declares) {
        renderer->Transition(cl, decl.resource, decl.state);
    }
}

// Async-compute plan step 5 (D5/D6) — what an AsyncCompute pass may not register.
//
// Both rules fail FAST rather than logging, because there is no safe way to continue: a compiled
// barrier that the compute queue cannot legally emit leaves the compile's model one transition
// ahead of the GPU, and every later user of that resource gets a wrong before-state. That is
// silent corruption, so it must stop at the registration that caused it, naming it.
void RenderGraphPassContext::CheckAsyncQueueLegality(ID3D12Resource* resource,
                                                     D3D12_RESOURCE_STATES state) const
{
    char label[160];
    render::DebugObjectLabel(resource, label, sizeof(label));

    // (a) Queue-illegal state (R10). The engine's DEFAULT read state `kSrvAll` carries the PIXEL
    // bit and is used at 32 sites, so this is the rule that will actually fire when a pass moves.
    if (barriers::IsDirectQueueExclusiveState(state)) {
        char msg[320];
        std::snprintf(msg, sizeof(msg),
                      "RenderGraph::Use: pass '%ls' is on the ASYNC COMPUTE queue but registers "
                      "res=%s in state 0x%X, which only the DIRECT queue can carry "
                      "(RENDER_TARGET / DEPTH_WRITE / DEPTH_READ / PIXEL_SHADER_RESOURCE). "
                      "Declare NON_PIXEL only here and let the graphics consumer acquire the "
                      "PIXEL half (design D7).",
                      RenderPassToWString(pass).data(), label, static_cast<unsigned>(state));
        RendererInvariantFailure(msg);
    }

    // (b) The swapchain. Present is a direct-queue affair and the backbuffer is not compile-managed
    // at all, so an async pass touching it would produce no barrier and no error — the worst
    // combination. Checked explicitly rather than left to (a): PRESENT is not a direct-exclusive
    // BIT, it is state 0.
    if (renderer && resource != nullptr && resource == renderer->GetCurrentBackbuffer()) {
        char msg[288];
        std::snprintf(msg, sizeof(msg),
                      "RenderGraph::Use: pass '%ls' is on the ASYNC COMPUTE queue and registers the "
                      "SWAPCHAIN backbuffer (res=%s). Presentation belongs to the direct queue "
                      "(design D5).",
                      RenderPassToWString(pass).data(), label);
        RendererInvariantFailure(msg);
    }
}
