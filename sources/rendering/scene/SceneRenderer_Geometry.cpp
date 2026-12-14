// R2 (docs/scene_renderer_refactor_plan.md): object submission: the draw walks and the two passes that own an inner render graph.
//
// Moved out of SceneRenderer.cpp VERBATIM — same class, same methods, one subject per
// file. The include block is the one the original file carries; trimming it per TU is
// deliberately NOT part of this step, because an unused include is not a defect and a
// trimmed one is a second thing to review.

#include "core/logging/Log.h"
#include "rendering/core/RenderStats.h"
#include "rendering/scene/SceneRenderer.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <fstream>
#include <DirectXPackedVector.h> // P8C-2o: the kernel is FP16 on disk
#include <memory>
#include <utility>
#include <vector>

#include "rendering/core/RenderConstants.h"

#include "rendering/view/Camera.h"
#include "rendering/debug/DebugDraw.h"
#include "core/Helpers.h" // GetTimeSeconds (P2 adaptation delta)
#include "core/diagnostics/DiagPaths.h" // P8C-2o kernel survey verdict
#include "rendering/core/ComputeDispatch.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/RenderGraph.h"
#include "rendering/core/RenderPass.h"
#include "rendering/renderables/GBufferRenderable.h" // per-slot RT materials (B3 follow-up)
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/VirtualShadowMap.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "ocean/OceanRenderable.h" // caustics: flipbook SRV + water level + shared clock
#include "rendering/wind/WindState.h" // W3: fold WindState into the gbuffer per-view CB
#include "core/task/TaskSystem.h"
#include "text/TextManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/containers/inl_vector.h"
#include "rendering/renderables/GlassPassSrvs.h" // Pass_Translucent: glass.hlsl's per-pass table

// R1 (docs/scene_renderer_refactor_plan.md): the helpers every pass body uses moved to an
// INTERNAL header, verbatim, so the bodies can be split across translation units. The
// using-directive keeps every call site spelled exactly as it was.
#include "rendering/scene/SceneRenderInternal.h"
#include "rendering/visibility/OcclusionQueries.h" // occlusion plan S3a: Pass_OcclusionQueries
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: Pass_VisTest
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <string>
#include <string_view>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <initializer_list>
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include <optional>
using namespace scene_internal;

// ---- RenderObjectBatch ----
void SceneRenderer::RenderObjectBatch(Renderer* renderer,
    const std::vector<RenderableObjectBase*>& objects,
    size_t batchIndex,
    RenderPass pass,
    const Camera& camera,
    bool useBundles,
    BatchTargets targets,
    size_t chunkSize,
    D3D12_GPU_VIRTUAL_ADDRESS viewCB,
    uint32_t localOrderBase)
{
    if (objects.empty()) {
        return;
    }

    //chunkSize = 16;

    auto& tasks = TaskSystem::Get();
    const size_t N = objects.size();

    // The call's state goes to a frame slot (ObjectBatchJob): the workers outlive this call, and a
    // lambda carrying it all spilled out of std::function's small buffer -- an allocation per call.
    const uint32_t slot = objectBatchJobCount_.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kMaxObjectBatchJobs)
    {
        RendererInvariantFailure("RenderObjectBatch: out of job slots this frame (raise kMaxObjectBatchJobs)");
    }
    ObjectBatchJob& job = objectBatchJobs_[slot];
    job.renderer = renderer;
    job.camera = &camera;
    job.objects = &objects;
    job.viewCB = viewCB;
    // Barrier plan step 5: carry the pass's transition log onto the fan-out workers, so the
    // comparator observes what they record. Captured HERE, on the pass thread, where the log is
    // installed; without it these passes look silent because they are unobserved, not correct.
    job.cmpLog = Renderer::CurrentThreadTransitionLog();
    // Step 7: the compiled barriers travel with the log — a fan-out worker must emit its
    // pass's barriers too, or the flip loses exactly the passes that record in parallel.
    job.cmpBarriers = Renderer::CurrentThreadCompiledBarriers();
    job.chunkSize = chunkSize;
    job.batchIndex = batchIndex;
    job.localOrderBase = localOrderBase;
    job.pass = pass;
    job.targets = targets;
    job.useBundles = useBundles;
    auto renderJob = [&j = static_cast<const ObjectBatchJob&>(job)](std::size_t jobIndex)
    {
        Renderer::TransitionLogScope cmpScope(j.cmpLog);
        Renderer::CompiledBarrierScope cmpBarrierScope(j.cmpBarriers);
        CPU_SCOPE(ProfilerScopes::kRenderObjectBatchAsync);
        Renderer* const renderer = j.renderer;
        const Camera& camera = *j.camera;
        const std::vector<RenderableObjectBase*>& objects = *j.objects;
        const size_t begin = jobIndex * j.chunkSize;
        const size_t end = std::min(begin + j.chunkSize, objects.size());

        if (j.useBundles) {
            auto b = renderer->BeginThreadCommandBundle(nullptr);
            // Bundles are never named, so they take --gbv-passes' verdict here: a listed pass's
            // bundle draws are validated with the rest of the pass.
            render::gbv::ApplyPassPatchMode(b.cl, j.pass);
            for (size_t i = begin; i < end; ++i) {
                if (auto* obj = objects[i]) {
                    if (j.pass == RenderPass::Translucent_Complex) { obj->RenderTranslucent(renderer, b.cl, camera, j.viewCB); }
                    else { obj->Render(renderer, b.cl, camera, j.viewCB); }
                }
            }
            // Base + chunk index is the deterministic submit order within the batch's
            // bundle namespace (transparents must blend in sorted-queue order).
            renderer->EndThreadCommandBundle(b, j.batchIndex,
                j.localOrderBase + static_cast<uint32_t>(jobIndex));
        }
        else {
            auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
            // Named after the pass that fanned out, like every other list. Unnamed, a pooled list
            // kept whatever name its last owner gave it, and the ocean's triangles were reported
            // (in PIX, in DRED breadcrumbs, in the Frame tab) as "Lighting" or "VolumetricFog".
            SetCommandListName(t.cl, j.pass);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kRenderObjectBatchGpu);
                const BatchTargets targets = j.targets;
                if (targets == BatchTargets::GBuffer)
                {
                    renderer->BindGBuffer(t.cl, Renderer::ClearMode::None); // no clear!
                }
                else
                {
                    const auto& D = renderer->GetDeferredForFrame();
                    renderer->Transition(t.cl, D.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                    if constexpr (render::kObjectIdChannel)
                    {
                        renderer->Transition(t.cl, D.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                    }
                    if (targets == BatchTargets::Water)
                    {
                        // Plan S1: the water's G-buffer layer, declared at Main_Transparent's `rebind`.
                        renderer->Transition(t.cl, D.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                        renderer->Transition(t.cl, D.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                        renderer->Transition(t.cl, D.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                        renderer->Transition(t.cl, D.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                        renderer->BindWaterTargets(t.cl);
                    }
                    else
                    {
                        renderer->BindSceneColorWithVelocity(t.cl, Renderer::ClearMode::None, true);
                    }
                }

                // Main_Translucent's glass list also holds OPAQUE objects with glass material slots
                // (HasTranslucentSlots): there they draw those slots, not their G-buffer.
                for (size_t i = begin; i < end; ++i) {
                    if (auto* obj = objects[i]) {
                        if (j.pass == RenderPass::Translucent_Complex) { obj->RenderTranslucent(renderer, t.cl, camera, j.viewCB); }
                        else { obj->Render(renderer, t.cl, camera, j.viewCB); }
                    }
                }
            }
            // Base + chunk index is the deterministic submit order within the batch's
            // direct namespace (transparents must blend in sorted-queue order).
            renderer->EndThreadCommandList(t, j.batchIndex,
                j.localOrderBase + static_cast<uint32_t>(jobIndex));
        }
    };
    static_assert(sizeof(renderJob) <= 48, "renderJob must stay inside std::function's small buffer");

#if TASKSYSTEM_ENABLE_PARALLEL_EXECUTION
    tasks.DispatchTrack((N + chunkSize - 1) / chunkSize, renderJob, 1);
#else
    (void)tasks;
    const size_t jobCount = (N + chunkSize - 1) / chunkSize;
    for (size_t jobIndex = 0; jobIndex < jobCount; ++jobIndex) {
        renderJob(jobIndex);
    }
#endif
}

// ---- PrepareOpaqueDrawStates + Pass_ObjectCompute ----
void SceneRenderer::PrepareOpaqueDrawStates(RenderGraphPassContext& p, const SceneView* views,
                                            size_t viewCount, bool indirect)
{
    if (!frame_ || !views || viewCount == 0) { return; }
    GpuScene* const gpuScene = frame_->gpuScene;

    // The VISIBLE buckets of the pass's own views, not every opaque object. This used to be the
    // whole object list on the reasoning that "a culled object's redundant barrier is free" —
    // true under the tracker, exactly backwards under the flip. A compiled barrier that no body
    // ever asks for stalls the rest of the pass's points (a request may only match the CURRENT
    // one) and leaves the compile's model one transition ahead of the GPU. Measured: the GI cloud
    // registered here while the GPU-driven path drew it through the cull instead, which put
    // D3D12 error 527 on the SpotShadow/PointShadow atlases across half the frame's lists.
    tc::inl_vector<const RenderableObjectBase*, 16> registered;
    auto prepareOne = [&](RenderableObjectBase* obj) {
        if (!obj) { return; }
        // The bodies' own gate (Pass_CSM / Pass_SpotShadows / Pass_PointShadows): with GPU-driven
        // shadows on, only the GPU-instanced casters the GI fold did NOT take are drawn here —
        // everything else casts through the indirect cull and its RenderShadow is never called.
        const bool gpuInstanced = obj->IsGpuInstancedCaster();
        if (indirect && (!gpuInstanced || gpuScene->IsGiFoldedActive(obj))) { return; }
        if (gpuInstanced)
        {
            // The only kind that registers PER-OBJECT state (its instance buffer), so the only
            // kind worth de-duplicating across views against kResourceUsesPerPassBudget. Everything
            // else's PrepareRender is empty, so repeats there cost nothing.
            for (const RenderableObjectBase* seen : registered) { if (seen == obj) { return; } }
            if (registered.size() < registered.capacity()) { registered.push_back(obj); }
        }
        obj->PrepareRender(p);
    };

    for (size_t v = 0; v < viewCount; ++v)
    {
        const auto& visibleBuckets = views[v].queue.VisibleBuckets();
        for (auto* obj : visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)])  { prepareOne(obj); }
        for (auto* obj : visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)]) { prepareOne(obj); }
    }
}

void SceneRenderer::Pass_ObjectCompute(Renderer* renderer, RenderGraphPassContext ctx,
    const ObjectComputeList& objects, Profiler::ScopeNameKey gpuScope)
{
    // pass-flow S7b: `objects` is what the builder declared for — no second walk of the scene and
    // no second copy of the "does this object's compute record anything" test.
    auto compute = ctx.BeginCL();
    SetCommandListName(compute.cl, ctx.pass);
    {
        // Step 9: the scope NAME comes from the caller. Both halves of the split run this same
        // body, and a hard-coded name would put them on one trace row — which is exactly what the
        // first cut did: two "Pass_ObjectCompute" events per frame and no GpuInstanceCompute at all.
        GPU_SCOPE(compute.cl, gpuScope);
        for (RenderableObjectBase* obj : objects)
        {
            obj->ExecuteCompute(renderer, compute.cl);
        }
    }

    ctx.EndCL(compute);
}

// ---- Pass_GBuffer (+ its inner graph) ----
void SceneRenderer::Pass_GBuffer(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const SceneView& mainView, std::uint32_t bindPoint)
{
    const auto& D = renderer->GetDeferredForFrame();

    // Shared per-view CB (b1) for every opaque object in this pass.
    const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildGBufferViewCB(renderer, camera, frame_->wind, frame_->dirLight);

    // pass-flow S7d: the inner driver DECLARES NOTHING. Its states are the outer pass's — declared
    // once by the Main_GBuffer builder — and it emits that point as a marker. The inner graph runs
    // its bodies inline on this thread, which is where the outer pass's compiled barriers are
    // installed, so the marker resolves to exactly those barriers.
    RenderGraph<kGBufferRenderGraphPassCount> rgGB(ctx.batchIndex);
    const size_t pDriver = rgGB.AddPass(RenderPass::GBuffer_Driver, {},
        [this, renderer, bindPoint](RenderGraphPassContext sub) {
        auto driver = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(driver.cl, sub.pass);
        {
            GPU_SCOPE(driver.cl, ProfilerScopes::kGBufferDriver);
            renderer->EmitPoint(driver.cl, bindPoint);
            renderer->BindGBuffer(driver.cl, Renderer::ClearMode::ColorDepth);
        }
        renderer->RegisterPassDriver(driver.cl, sub.batchIndex);
        });

    // 1.2 Opaque simple → bundles
    const size_t pOpaqueSimple = rgGB.AddPass(RenderPass::GBuffer_OpaqueSimple, { pDriver }, [this, renderer, &camera, &mainView, viewCB](RenderGraphPassContext sub) {
        const auto& visibleBuckets = mainView.queue.VisibleBuckets();
        const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
        if (!opaqueSimple.empty())
        {
            // Auto-instancing leaves one heavyweight object per mesh/material run. Small chunks
            // let the three palm species record concurrently without paying one bundle per tiny
            // terrain object. localOrder preserves deterministic execution order.
            RenderObjectBatch(renderer, opaqueSimple, sub.batchIndex, sub.pass, camera, /*useBundles=*/true, BatchTargets::GBuffer, 2, viewCB);
        }
        });

    // 1.3 Opaque complex → direct command list, no clears
    const size_t pOpaqueComplex = rgGB.AddPass(RenderPass::GBuffer_OpaqueComplex, { pDriver }, [this, renderer, &camera, &mainView, viewCB](RenderGraphPassContext sub) {
        const auto& visibleBuckets = mainView.queue.VisibleBuckets();
        const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];
        if (!opaqueComplex.empty())
        {
            RenderObjectBatch(renderer, opaqueComplex, sub.batchIndex, sub.pass, camera, /*useBundles=*/false, BatchTargets::GBuffer, 32, viewCB);
        }
        });

    // 1.4 Occlusion plan S4: the GPU-driven half of the opaque G-buffer -- the registry's camera
    // args, one ExecuteIndirect per (group, LOD), on its own list in parallel with the CPU tail
    // (the objects the registry did not take). Depth-tested opaque draws, so the order among the
    // three is free; the position only has to be past the driver's clear.
    size_t pIndirect = static_cast<size_t>(-1);
    if (frame_->gbufferIndirect && frame_->gpuScene)
    {
        pIndirect = rgGB.AddPass(RenderPass::GBuffer_Indirect, { pDriver }, [this, renderer, viewCB](RenderGraphPassContext sub) {
            // ONE list, deliberately. A fan-out over 7 worker lists by virtual-group range (the
            // RenderObjectBatch shape) was measured at K=4: the per-list cost (allocator, target
            // binds, cold PSO/VB state on every chunk) took the CPU record from 0.16 to 0.43 ms
            // total and the GPU from 0.19 to 0.28 ms, for ~1000 ExecuteIndirect that record in
            // 0.16 ms on one thread anyway.
            GpuScene* const gpuScene = frame_->gpuScene;
            auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
            SetCommandListName(t.cl, sub.pass);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kGBufferIndirect);
                CPU_SCOPE(ProfilerScopes::kGBufferIndirect);
                renderer->BindGBuffer(t.cl, Renderer::ClearMode::None); // the driver cleared
                gpuScene->Camera().RecordIndirectGBufferDraws(*gpuScene, renderer, t.cl, viewCB, renderer->GetWireframeMode(),
                                                      0u, gpuScene->VirtualGroupCount());
            }
            renderer->EndThreadCommandList(t, sub.batchIndex, kGBufferIndirectLocalOrder);
            });
    }

    // The selection outline's stencil of the selected opaque objects (render::kSelectionOutline).
    if (render::kSelectionOutline && frame_->selectedEditorObjectCount != 0)
    {
        RenderGraph<kGBufferRenderGraphPassCount>::DependencyList selectedDeps;
        selectedDeps.push_back(pOpaqueSimple);
        selectedDeps.push_back(pOpaqueComplex);
        if (pIndirect != static_cast<size_t>(-1)) { selectedDeps.push_back(pIndirect); }
        rgGB.AddPass(RenderPass::GBuffer_Selected, selectedDeps, [this, renderer, &camera, &mainView](RenderGraphPassContext sub) {
            auto material = resources_.GetSelectionStencilMaterial();
            if (!frame_->objects || !material)
            {
                return;
            }

            auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
            SetCommandListName(t.cl, sub.pass);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kRenderObjectBatchGpu);

                const auto& D = renderer->GetDeferredForFrame();
                t.cl->OMSetRenderTargets(0, nullptr, FALSE, &D.dsv);

                const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()), 0.0f, 1.0f };
                const D3D12_RECT sr{ 0, 0, static_cast<LONG>(renderer->GetRenderWidth()), static_cast<LONG>(renderer->GetRenderHeight()) };
                t.cl->RSSetViewports(1, &vp);
                t.cl->RSSetScissorRects(1, &sr);

                t.cl->OMSetStencilRef(kSelectionStencilBit);
                for (const std::unique_ptr<RenderableObjectBase>& owned : *frame_->objects)
                {
                    RenderableObjectBase* object = owned.get();
                    if (object && ShouldRenderSelectionStencil(*frame_, mainView, *object, false))
                    {
                        object->RenderSelectionStencil(renderer, t.cl, material.get(), camera);
                    }
                }
                t.cl->OMSetStencilRef(0);
            }
            renderer->EndThreadCommandList(t, sub.batchIndex, kSelectionStencilGBufferLocalOrder);
            });
    }

    rgGB.Execute(renderer);
}

// The inspector preview. See shaders/debug_preview_cs.hlsl for why this pass exists at all:
// ImGui can only multiply an image by an 8-bit tint, so brightening has to happen before ImGui.

// Shared by Pass_Transparent and Pass_Translucent, which used to be one pass: the two halves fan
// out with the same chunk size so their submission-order arithmetic stays comparable.
static constexpr size_t kTransparentChunkSize = 32;

// Plan S1: does the ocean draw this frame? Exactly the list Transparent_Water iterates, so the
// builders that declare (Main_Transparent) and hand back (Main_TransparentFog) the water's G-buffer
// layer agree with the draw that writes it.
bool SceneRenderer::WaterDrawsThisFrame() const
{
    return frame_ && frame_->mainView && !frame_->mainView->transparentWater.empty();
}

// R4.4: the sun's shadow for the direct draws, which lack frame access (the glass panes and slots, the water), into
// Renderer::DirectInputs. Called by PublishDirectInputs (the two passes' builders).
void SceneRenderer::PublishShadowInputs(Renderer* renderer)
{
    render::DirectPassInputs& in = renderer->DirectInputsToPublish();
    // Both stand-ins exist from here on (Renderer::EnsureVsmDummySrvs), whatever is substituted below.
    const D3D12_CPU_DESCRIPTOR_HANDLE dummyBuffer = renderer->VsmDummyBufferSrv();
    const D3D12_CPU_DESCRIPTOR_HANDLE dummyTexture = renderer->VsmDummyTexSrv();
    // Step 21: the VSM page-table + pool SRVs (t9/t10) for the glass draws. Valid once a level is loaded; the
    // pool/page-table are already SRV here (the light passes declared them). glass.hlsl only reads them when
    // vsmParams.x != 0. Step 24b: when VSM is off/freed (Legacy mode) the inert DUMMY SRVs stand in, so the glass draw
    // still binds valid descriptors instead of skipping; the light passes use VsmDummy*Srv() the same way.
    const bool vsmResident = frame_->vsm && frame_->vsm->IsAllocated();
    const D3D12_CPU_DESCRIPTOR_HANDLE pageTable = vsmResident ? frame_->vsm->PageTableSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    const D3D12_CPU_DESCRIPTOR_HANDLE pool = vsmResident ? frame_->vsm->PagePoolSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    in.vsmPageTable = pageTable.ptr ? pageTable : dummyBuffer;
    in.vsmPool = pool.ptr ? pool : dummyTexture;
    // Plan S7, the direct read (t14): the shadow cache pool, at its rest here (null = none, the draw binds its spot atlas).
    in.localShadowPool = LocalShadowPoolSrv({});
    // S15: the same transport for the SDSM partitions (t13). Null outside SDSM mode, which
    // substitutes the inert dummy buffer -- glass gates on csmSdsmParams.x.
    const D3D12_CPU_DESCRIPTOR_HANDLE partitions = frame_->sdsm ? frame_->sdsm->PartitionSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    in.sdsmPartitions = partitions.ptr ? partitions : dummyBuffer;
    // S16: and the atlas slot itself, which holds MOMENTS under EVSM (null = the depth atlas).
    in.sdsmMoments = (decisions_.sdsmEvsm && frame_->sdsm) ? frame_->sdsm->MomentsSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

// The direct draws' transports (R4.4: the sun's shadow; L2/L7: the light grid and the lamps' buffers) and, for
// Main_Translucent, glass.hlsl's per-pass table -- gathered ONCE for every glass draw of the pass (the panes and the glass
// material slots alike), after the transports, which it reads. Called by the two passes' BUILDERS, which run one after
// another before any pass records: in the bodies they raced. Main_Translucent's recording is not ordered after
// Main_Transparent's (its edge is a prereq, the GPU's order), the light grid's publish cleared the lamps' handles before
// setting them again, and the ocean's table read a handle it had just found non-zero: zero, and the driver died copying
// it (nvwgf2umx reading 0x0 in StageDescriptorRange under OceanRenderable::RecordGraphics, 2026-12-11, J6's measurement).
// The light buffers and the shadows' resources were made before the graph (SceneRenderer::Render's prepare); the glass
// gather may still make a lamp buffer of one -- here, on the render thread, before anything records.
void SceneRenderer::PublishDirectInputs(Renderer* renderer, bool glass)
{
    PublishShadowInputs(renderer);
    PublishLightGridInputs(renderer);
    if (!glass) { return; }
    render::GlassPassSrvs glassSrvs{};
    const bool glassReady = frame_->lightManager && render::GatherGlassPassSrvs(renderer, *frame_->lightManager, frame_->skybox, glassSrvs);
    render::DirectPassInputs& in = renderer->DirectInputsToPublish();
    in.glassValid = glassReady;
    if (glassReady) { in.glass = glassSrvs; }
}

// ---- Pass_Transparent (+ its inner graph) ----
void SceneRenderer::Pass_Transparent(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const SceneView& mainView, const TransparentPoints& pts)
{
    // Shared per-view/per-frame CB (b1) for every transparent object in this pass. Its light grid fields are the glass
    // pass's (L2), and the water walks its lamps by them (L7).
    std::uint8_t lightGridFields[kGlassViewLightGridBytes];
    WriteLightGridReader(lightGridFields);
    const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildGlassViewCB(renderer, camera, *frame_, decisions_.fogVolumeParams, decisions_.fogVolumeZParams, decisions_.glassRefl, SkyVisShaderParams(), lightGridFields);

    // The VSM, SDSM and local-pool transports and the light grid with the lamps' buffers the water walks (its t22-t25,
    // t31-t34) were published by this pass's builder (PublishDirectInputs): here they are only read.
    RenderGraph<kTransparentRenderGraphPassCount> rgTr(ctx.batchIndex);

    // Driver: RTV=SceneColor, DSV=GBuffer. No clear. Do NOT close the driver list.
    // pass-flow S7d: the driver names no resource and no state. Its four points were declared by
    // the Main_Transparent builder from the same decisions it captured here, and the inner graph
    // runs inline on this thread, so the markers resolve to the outer pass's compiled barriers.
    rgTr.AddPass(RenderPass::Transparent_Driver, {}, [renderer, pts](RenderGraphPassContext sub) {
        auto driver = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(driver.cl, sub.pass);
        {
            GPU_SCOPE(driver.cl, ProfilerScopes::kTransparentDriver);
            const auto& D = renderer->GetDeferredForFrame();
            // 1. Snapshot depth + opaque colour for the refraction/reflection reads.
            renderer->EmitPoint(driver.cl, pts.copy);
            if (pts.copyDepth)
            {
                driver.cl->CopyResource(D.depthCopy.Get(), D.depth.Get());
            }
            if (pts.copyScene)
            {
                driver.cl->CopyResource(D.sceneOpaque.Get(), D.scene.Get());
            }

            // 2. The copies PS-readable for the water draw. (The reflection compute that used to run
            // here traces after the draw now, in Main_WaterReflection.)
            renderer->EmitPoint(driver.cl, pts.pixel);

            // 3. Rebind the forward targets (with the water's G-buffer layer when the water draws).
            renderer->EmitPoint(driver.cl, pts.rebind);
            if (pts.water)
            {
                renderer->BindWaterTargets(driver.cl);
            }
            else
            {
                renderer->BindSceneColorWithVelocity(driver.cl, Renderer::ClearMode::None, true);
            }
        }
        renderer->RegisterPassDriver(driver.cl, sub.batchIndex);
        });

    // B6.1: THIS PASS DRAWS ONLY THE DEPTH-WRITING TRANSPARENTS -- the ocean. Everything that blends
    // without writing depth (glass, particles) moved to Main_Translucent, which runs AFTER
    // Main_TransparentFog. That is UE ordering (DeferredShadingRenderer.cpp:3230 water, 3262 sky and
    // fog, then translucency), and it is what lets ONE screen-space pass fog the water and the opaque
    // scene with the same code: by the time it runs the water is in the depth buffer, and nothing
    // alpha-blended has been laid on top of it yet.
    //
    // Direct lists, not bundles: bundles execute inside the pass driver before every direct list
    // regardless of render-graph dependencies, which once made the direct-list ocean composite over
    // particle bundles.
    const auto& waterObjects = mainView.transparentWater;
    rgTr.AddPass(RenderPass::Transparent_Water, {}, [this, renderer, &camera, &waterObjects, viewCB](RenderGraphPassContext sub) {
        if (!waterObjects.empty())
        {
            RenderObjectBatch(renderer, waterObjects, sub.batchIndex, sub.pass, camera, /*useBundles=*/false,
                BatchTargets::Water, kTransparentChunkSize, viewCB);
        }
        });

    rgTr.Execute(renderer);
}

// ---- Pass_Translucent (+ its inner graph) ----
// The alpha-blended half of the old transparent pass: glass and particles, drawn AFTER
// Main_TransparentFog. Neither writes depth, so a screen-space fog pass cannot reach them; they
// carry fog in their own shaders, exactly as UE translucency does, and drawing them after the fog is
// what keeps that fog from being applied to them twice.
void SceneRenderer::Pass_Translucent(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const SceneView& mainView, std::uint32_t rebindPoint,
    std::uint32_t copyWaterPoint, bool copyWater)
{
    std::uint8_t lightGridFields[kGlassViewLightGridBytes];
    WriteLightGridReader(lightGridFields);
    const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildGlassViewCB(renderer, camera, *frame_, decisions_.fogVolumeParams, decisions_.fogVolumeZParams, decisions_.glassRefl, SkyVisShaderParams(), lightGridFields);

    // The transports and glass.hlsl's per-pass table were published by this pass's builder (PublishDirectInputs), before
    // any pass records: here they are only read.
    RenderGraph<kTranslucentRenderGraphPassCount> rgTl(ctx.batchIndex);

    // The driver owns this pass single barrier point and re-binds the forward targets; the fan-out
    // chunks re-apply the same states per chunk, so one registration covers them.
    rgTl.AddPass(RenderPass::Translucent_Driver, {}, [renderer, rebindPoint, copyWaterPoint, copyWater](RenderGraphPassContext sub) {
        auto driver = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(driver.cl, sub.pass);
        {
            GPU_SCOPE(driver.cl, ProfilerScopes::kTransparentDriver);
            // The depth with the water in it, for the particles' soft fade (DirectPassInputs::particleDepthWater).
            renderer->EmitPoint(driver.cl, copyWaterPoint);
            if (copyWater)
            {
                const auto& D = renderer->GetDeferredForFrame();
                driver.cl->CopyResource(D.depthWater.Get(), D.depth.Get());
            }
            renderer->EmitPoint(driver.cl, rebindPoint);
            renderer->BindSceneColorWithVelocity(driver.cl, Renderer::ClearMode::None, true);
        }
        renderer->RegisterPassDriver(driver.cl, sub.batchIndex);
        });

    // COMPLEX (glass) before SIMPLE (particles); the local-order ranges keep that order on the GPU
    // through SubmitTimeline.
    const auto& translucentComplex = mainView.translucentComplex;
    const auto& visibleBuckets = mainView.queue.VisibleBuckets();
    const auto& transparentSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::TransparentSimple)];
    const size_t complexChunkCount =
        (translucentComplex.size() + kTransparentChunkSize - 1) / kTransparentChunkSize;
    const size_t simpleChunkCount =
        (transparentSimple.size() + kTransparentChunkSize - 1) / kTransparentChunkSize;
    assert(complexChunkCount + simpleChunkCount <= UINT32_MAX);
    const uint32_t simpleLocalOrderBase = static_cast<uint32_t>(complexChunkCount);

    [[maybe_unused]] const size_t pTranslucentComplex = rgTl.AddPass(RenderPass::Translucent_Complex, {}, [this, renderer, &camera, &translucentComplex, viewCB](RenderGraphPassContext sub) {
        if (!translucentComplex.empty())
        {
            RenderObjectBatch(renderer, translucentComplex, sub.batchIndex, sub.pass, camera, /*useBundles=*/false,
                BatchTargets::SceneVelocity, kTransparentChunkSize, viewCB);
        }
        });

    [[maybe_unused]] const size_t pTranslucentSimple = rgTl.AddPass(RenderPass::Translucent_Simple, { pTranslucentComplex }, [this, renderer, &camera, &mainView, viewCB, simpleLocalOrderBase](RenderGraphPassContext sub) {
        const auto& visibleBuckets = mainView.queue.VisibleBuckets();
        const auto& transparentSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::TransparentSimple)];
        if (!transparentSimple.empty())
        {
            RenderObjectBatch(renderer, transparentSimple, sub.batchIndex, sub.pass, camera, /*useBundles=*/false,
                BatchTargets::SceneVelocity, kTransparentChunkSize, viewCB, simpleLocalOrderBase);
        }
        });

    // ...and of the selected transparent ones (render::kSelectionOutline).
    if (render::kSelectionOutline && frame_ && frame_->selectedEditorObjectCount != 0)
    {
        RenderGraph<kTranslucentRenderGraphPassCount>::DependencyList selectedDeps;
        selectedDeps.push_back(pTranslucentSimple);
        selectedDeps.push_back(pTranslucentComplex);
        rgTl.AddPass(RenderPass::Translucent_Selected, selectedDeps, [this, renderer, &camera, &mainView](RenderGraphPassContext sub) {
            auto material = resources_.GetSelectionStencilMaterial();
            if (!frame_->objects || !material)
            {
                return;
            }

            auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
            SetCommandListName(t.cl, sub.pass);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kRenderObjectBatchGpu);

                const auto& D = renderer->GetDeferredForFrame();
                renderer->Transition(t.cl, D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
                t.cl->OMSetRenderTargets(0, nullptr, FALSE, &D.dsv);

                const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()), 0.0f, 1.0f };
                const D3D12_RECT sr{ 0, 0, static_cast<LONG>(renderer->GetRenderWidth()), static_cast<LONG>(renderer->GetRenderHeight()) };
                t.cl->RSSetViewports(1, &vp);
                t.cl->RSSetScissorRects(1, &sr);

                t.cl->OMSetStencilRef(kSelectionStencilBit);
                for (const std::unique_ptr<RenderableObjectBase>& owned : *frame_->objects)
                {
                    RenderableObjectBase* object = owned.get();
                    if (object && ShouldRenderSelectionStencil(*frame_, mainView, *object, true))
                    {
                        object->RenderSelectionStencil(renderer, t.cl, material.get(), camera);
                    }
                }
                t.cl->OMSetStencilRef(0);
            }
            renderer->EndThreadCommandList(t, sub.batchIndex, kSelectionStencilTransparentLocalOrder);
            });
    }

    rgTl.Execute(renderer);
}

// ---- Pass_TransparentFog ----
// B6.1: ONE fog application for the opaque scene and the water, in one piece of code.
//
// UE's order, which this reproduces: water (DeferredShadingRenderer.cpp:3230), then the screen-space
// sky + fog over the depth buffer that now contains it (:3262), then translucency. Compose already
// fogged the opaque half before the forward pass, so this pass masks itself to the pixels a
// depth-writing transparent won -- see the mask note in fog_apply.hlsl. Everything it computes comes
// from the same helpers compose and the ocean used, so moving the work here is a change of PLACE and
// not of maths.
void SceneRenderer::Pass_TransparentFog(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    const auto& D = renderer->GetDeferredForFrame();
    auto material = resources_.GetFogApplyMaterial();
    const UINT cbBytes = resources_.GetFogApplyCBSizeBytes();

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassTransparent);
        renderer->EmitPoint(t.cl, point);
        // The hand-over point is unconditional even when the draw below is skipped: the states it
        // names are what Main_Translucent expects to find, and a barrier set that appears and
        // disappears with a material load is the kind of thing that works in every scene but one.
        const HeightFogPacked fog =
            PackHeightFog(frame_->settings.heightFog, frame_->dirLight != nullptr,
                          frame_->dirLight ? frame_->dirLight->GetOuterSpaceLuminance() : 0.0f);
        const bool fogOn = fog.params0.x > 0.0f;
        // `cbBytes` is load-bearing and not defensive noise: the constant buffer only appears in
        // reflection while the PIXEL shader actually READS it. Any edit that returns early enough to
        // let dxc strip those reads takes the whole cbuffer out of reflection, this reports 0, and
        // the pass silently stops drawing -- which is exactly how two rounds of shader probes ended
        // up measuring an empty frame and blaming the depth buffer.
        if (material && material->GetPipelineState() && cbBytes != 0 && fogOn &&
            D.depthSRV.ptr != 0 && D.depthCopySRV.ptr != 0)
        {
            const Skybox* iblSky = frame_->skybox;
            FogApplyConstants c{};
            c.invView = camera.GetInvViewMatrix();
            c.invProj = camera.GetInvProjMatrix();
            c.viewProjNoJitter = camera.GetViewProjMatrixNoJitter();
            c.camPosWS = float4(camera.GetPosition(), 0.0f);
            c.fogParams0 = fog.params0;
            c.fogParams1 = fog.params1;
            c.fogParams2 = fog.params2;
            c.fogInscatter = fog.inscatter;
            c.fogSunDirectional = fog.sunDirectional;
            if (frame_->dirLight)
            {
                // Negated HERE, exactly as compose receives it: the shader is handed the direction
                // TO the sun, not the one the light travels.
                c.fogSunDir = float4(-frame_->dirLight->GetDirection(), 0.0f);
                c.fogSunColor = float4(frame_->dirLight->GetEffectiveColor(), 0.0f);
            }
            c.fogVolumeParams = decisions_.fogVolumeParams;
            c.fogVolumeZParams = decisions_.fogVolumeZParams;
            c.fogApplyMisc = float4(iblSky ? iblSky->GetExposure() : 1.0f,
                                    static_cast<float>(g_fogDebugView), preExposure_, 0.0f);
            // The aerial perspective, exactly as compose is handed it (SceneRenderer_Lighting.cpp).
            c.aerialParams = float4(skyAtmosphere_.AerialBuilt() ? 1.0f : 0.0f,
                                    std::max(0.0f, frame_->settings.skyAtmosphere.aerialStartDepthMetres),
                                    1.0f / std::max(preExposure_, 1.e-8f), 0.0f);

            auto cbAlloc = renderer->GetFrameResource()->AllocDynamic(
                cbBytes, render::kConstantBufferAlignment);
            static_assert(sizeof(FogApplyConstants) <= 512,
                          "FogApplyConstants outgrew the fog_apply.hlsl cbuffer it mirrors");
            std::memcpy(cbAlloc.cpu, &c, sizeof(c));

            RenderContext rc{};
            rc.cbv[0] = cbAlloc.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable(
                { D.depthSRV, D.depthCopySRV,
                  iblSky ? iblSky->EnvironmentSrv() : renderer->VsmDummyTexSrv(),
                  D.fogIntegratedSRV.ptr != 0 ? D.fogIntegratedSRV : renderer->VsmDummyTexSrv(),
                  // t4: the sky's camera volume; a dummy keeps the VOLATILE range populated when it was
                  // not built this frame (aerialParams.x = 0, never sampled then).
                  skyAtmosphere_.AerialBuilt() ? skyAtmosphere_.AerialSrv() : renderer->VsmDummyTexSrv() }).gpu;
            const auto samplers = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() };
            rc.samplerTable[0] = renderer->GetSamplerManager()->GetTable(renderer, samplers);

            // Colour only: the depth buffer is an SRV here, so nothing may hold it as a DSV.
            renderer->BindSceneColor(t.cl, Renderer::ClearMode::None, /*withDepth=*/false);
            material->Bind(t.cl, rc);
            t.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            t.cl->DrawInstanced(3, 1, 0, 0);
            render::g_renderStats.AddDraw(3u, 1u);
        }
    }
    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// ---- Pass_DebugDraw + Pass_SelectionOutline ----
void SceneRenderer::Pass_DebugDraw(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    // pass-flow S6: the "has anything been submitted this frame" gate is the builder's; it used
    // to be asked here and again in the Prepare.
    DebugDrawSystem* debugDraw = renderer->GetDebugDrawSystem();

    const auto& D = renderer->GetDeferredForFrame();
    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassDebugDraw);
        renderer->EmitPoint(t.cl, point);
        renderer->BindSceneColor(t.cl, Renderer::ClearMode::None, true);

        // Tessy's cluster view: the camera row's clusters in colour, under the debug lines. The camera's own PerView
        // (the jittered matrix and the wind the G-buffer drew with), so the very same triangles land on the depth.
        if (frame_->gpuScene && frame_->gpuScene->Atlas().TessyViewThisFrame())
        {
            frame_->gpuScene->Atlas().RecordTessyView(*frame_->gpuScene, renderer, t.cl,
                                               BuildGBufferViewCB(renderer, camera, frame_->wind, frame_->dirLight));
        }
        if (debugDraw && debugDraw->HasCommands())
        {
            debugDraw->Render(renderer, t.cl, camera.GetViewMatrix(), camera.GetProjMatrix());
        }
    }

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// The selection outline (render::kSelectionOutline; architecture plan R11: compiled in every build).
void SceneRenderer::Pass_SelectionOutline(Renderer* renderer, RenderGraphPassContext ctx,
    std::uint32_t point)
{
    // pass-flow S5: no gates here — the builder decided this pass runs (selection count at Add
    // time, material/CB/handles at Prepare time) and declared from that decision. Returning after
    // the declarations were made is what leaves depth and scene one transition behind the compile.
    auto material = resources_.GetSelectionOutlineMaterial();
    const UINT cbSize = resources_.GetSelectionOutlineCBSizeBytes();
    const auto& D = renderer->GetDeferredForFrame();

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        renderer->EmitPoint(t.cl, point);

        SelectionOutlinePassConstants constants{};
        constants.screenSize = float2(
            static_cast<float>(std::max(renderer->GetRenderWidth(), 1u)),
            static_cast<float>(std::max(renderer->GetRenderHeight(), 1u)));
        constants.selectedBit = kSelectionStencilBit;
        constants.outlineRadius = std::clamp<std::uint32_t>(frame_->selectionOutlineRadius, 1u, 8u);
        // P16.1: an authored, DISPLAY-REFERRED colour written into scene colour BEFORE the tone
        // curve. What the curve finally sees is `outlineColor * whatever the tonemap still applies`,
        // so the authored value has to be divided by exactly that -- and nothing else:
        //   * pre-exposed (the default), the WRITERS applied the exposure and the tonemap applies
        //     1.0, so the authored value goes in unchanged;
        //   * with pre-exposure off, scene colour is still physical -- P16 put it in cd/m^2, and a
        //     sunny beach sits near 1e4 -- and the tonemap scales it by the exposure multiplier, so
        //     the outline has to be scaled UP by the inverse.
        // Multiplying BY the pre-exposure, which is what this did, is that backwards: measured at
        // EV100 14.3 the factor is 7.1e-5, so the outline was written as 7e-5 into a buffer whose
        // sand sits around 0.3, and a 0.92 blend toward it painted the contour BLACK.
        // Alpha is the blend weight and stays put.
        float tonemapExposure = 1.0f;
        if (!render::g_preExposureEnabled)
        {
            ExposureMetering& metering = renderer->Exposure();
            if (frame_->cameraExposure.enabled && metering.IsReady())
            {
                const float ev = metering.LatestReadback().adaptedEv100;
                if (std::isfinite(ev))
                {
                    const float m = render::ExposureMultiplierFromEv100(ev);
                    if (std::isfinite(m) && m > 0.0f) { tonemapExposure = m; }
                }
            }
        }
        const float outlineScale = 1.0f / std::max(tonemapExposure, 1.0e-8f);
        constants.outlineColor = float4(1.0f * outlineScale, 0.82f * outlineScale,
                                        0.12f * outlineScale, 0.92f);

        RecordComputeDispatch(renderer, t.cl, material.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteSelectionOutlineConstants(constants, dest); },
            { D.stencilSRV },
            { D.sceneUAV },
            {},
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.scene.Get());
    }
    ctx.EndCL(t);
}

// ---- Pass_OcclusionQueries (occlusion plan S3a) ----
// The camera prepare's box queries against the G-buffer depth: depth bound read-only (the
// binding the skybox uses under DEPTH_READ), no colour target, render-resolution viewport. The
// heap records the batches and resolves the counts into this frame slot's readback region.
void SceneRenderer::Pass_OcclusionQueries(Renderer* renderer, RenderGraphPassContext ctx, uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassOcclusionQueries);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        t.cl->OMSetRenderTargets(0, nullptr, FALSE, &D.dsv);
        const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(renderer->GetRenderWidth()),
                                 static_cast<float>(renderer->GetRenderHeight()), 0.0f, 1.0f };
        const D3D12_RECT sr{ 0, 0, static_cast<LONG>(renderer->GetRenderWidth()), static_cast<LONG>(renderer->GetRenderHeight()) };
        t.cl->RSSetViewports(1, &vp);
        t.cl->RSSetScissorRects(1, &sr);

        if (frame_->occlusionPlan && frame_->occlusionQueries)
        {
            frame_->occlusionQueries->Record(renderer, t.cl, *frame_->occlusionPlan, renderer->GetCurrentFrameIndex());
        }
    }
    ctx.EndCL(t);
}

// ---- Pass_VisTest (occlusion plan S3b) ----
// One dispatch of vis_test_cs.hlsl over the plan's boxes against the furthest HZB, then the copy
// of the verdicts into this frame slot's readback region. Both barrier points are emitted
// whatever the tester does with them (a declared point left unemitted breaks the pass after).
void SceneRenderer::Pass_VisTest(Renderer* renderer, RenderGraphPassContext ctx, uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassVisTest);
        const auto& D = renderer->GetDeferredForFrame();
        vis::HzbOcclusionTester* tester = frame_->hzbTester;
        const vis::OcclusionQueryPlan* plan = frame_->occlusionPlan;
        const UINT slot = renderer->GetCurrentFrameIndex();

        renderer->EmitPoint(t.cl, point);
        if (tester && plan)
        {
            tester->RecordTest(renderer, t.cl, *plan, slot, renderer->GetRenderWidth(), renderer->GetRenderHeight(),
                               D.hzbSRV, D.hzbWidth, D.hzbHeight);
        }
        renderer->EmitPoint(t.cl, point + 1u);
        if (tester) { tester->RecordReadback(t.cl, slot); }
    }
    ctx.EndCL(t);
}

// ---- Occlusion plan S5: the camera's HZB post cull and pass B ----
void SceneRenderer::Pass_CamCullPost(Renderer* renderer, RenderGraphPassContext ctx,
    const GpuScene::CamCullPostDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassCamCullPost);
        if (frame_->gpuScene) { frame_->gpuScene->Camera().RecordCamCullPost(*frame_->gpuScene, renderer, t.cl, dec); }
    }
    ctx.EndCL(t);
}

// One list: pass B is the main cull's bad guesses, a handful of casters on a settled frame, and
// the mostly-empty ExecuteIndirect per candidate group is the measured, accepted cost. The view
// CB is rebuilt (the same constants as pass A's, from the same camera and wind), the targets bound
// without a clear -- pass B adds pixels to the G-buffer pass A left.
void SceneRenderer::Pass_GBufferB(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
    std::uint32_t bindPoint)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGBufferB);
        renderer->EmitPoint(t.cl, bindPoint);
        renderer->BindGBuffer(t.cl, Renderer::ClearMode::None);
        GpuScene* const gpuScene = frame_->gpuScene;
        if (gpuScene)
        {
            const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildGBufferViewCB(renderer, camera, frame_->wind, frame_->dirLight);
            gpuScene->Camera().RecordIndirectGBufferDraws(*gpuScene, renderer, t.cl, viewCB, renderer->GetWireframeMode(),
                                                  0u, gpuScene->VirtualGroupCount(), /*passB=*/true);
        }
    }
    ctx.EndCL(t);
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// gbuffer.base: the G-buffer and its two-pass HZB occlusion.
void SceneRenderer::BuildGBuffer(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // pass-flow S7d: the G-buffer's target states used to be written TWICE — here, and again as
    // the inner graph's driver `declares` — with a comment asking the two lists to stay in step.
    // Now there is ONE list, and the inner driver emits the point this builder declared instead of
    // applying a declaration of its own.
    gb.pGbuf = rg.AddPass2(RenderPass::Main_GBuffer, { gb.pPointShadow },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const std::uint32_t bindPoint = p.usePoint ? *p.usePoint : 0u;
        const auto& DG = p.renderer->GetDeferredForFrame();
        p.Use(DG.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        if constexpr (render::kObjectIdChannel) { p.Use(DG.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET); }
        p.Use(DG.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);

        // Objects transition their own buffers inside Render, on the fan-out worker (GPU-
        // instanced clouds flip the instance buffer back to SRV).
        p.NextPoint();
        // The G-buffer never draws through the indirect shadow path, so its walk registers every
        // visible opaque object.
        if (frame_->mainView) { PrepareOpaqueDrawStates(p, frame_->mainView, 1, /*indirect=*/false); }
        return [this, renderer, bindPoint](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassGBuffer);
            Pass_GBuffer(renderer, c, *frame_->camera, *frame_->mainView, bindPoint);
        };
    });

    // Occlusion plan S5: the camera's two-pass HZB occlusion. The main cull (Main_ShadowCull)
    // deferred every indirect G-buffer candidate LAST frame's pyramid hid; pass A (the indirect
    // half of Main_GBuffer) drew the rest. Now: the pyramid of pass A's depth (Main_HzbA), the
    // deferred candidates retested against it with this frame's matrices (Main_CamCullPost), and
    // pass B into the same G-buffer (Main_GBufferB). Everything that used to chain off
    // Main_GBuffer chains off `pGbufDone` -- pass B when it exists -- so no consumer reads a
    // G-buffer still missing pass B's pixels. Registered only on frames DecideFrame turned the
    // feature on; the registry can still decline in its own builder (CamHzbThisFrame), in which
    // case the three are empty and the frame equals an off frame.
    gb.pHzbA = GraphBuild::kNone;
    gb.pCamCullPost = GraphBuild::kNone;
    gb.pGbufB = GraphBuild::kNone;
    if (decisions_.camHzb)
    {
        gb.pHzbA = rg.AddPass2(RenderPass::Main_HzbA, { gb.pGbuf },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& D = renderer->GetDeferredForFrame();
                if (!frame_->gpuScene || !frame_->gpuScene->Camera().CamHzbThisFrame()) { return {}; }
                if (!resources_.GetHzbMaterial() || resources_.GetHzbCBSizeBytes() == 0u ||
                    D.depthSRV.ptr == 0 || D.hzb.Get() == nullptr || D.hzbClosest.Get() == nullptr ||
                    D.hzbMips == 0)
                {
                    return {};
                }
                ctx.NextPoint();
                const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                // The shape of Main_Hzb below, minus the gb1 hand-over: that belongs to the FINAL
                // pyramid's pass, which is the one Main_RTTrace depends on.
                ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.NextPoint();
                ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassHzbA);
                    Pass_Hzb(renderer, c, point, /*passA=*/true);
                };
            });
        gb.pCamCullPost = rg.AddPass2(RenderPass::Main_CamCullPost, { gb.pHzbA },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->gpuScene) { return {}; }
                GpuScene::CamCullPostDecisions dec = frame_->gpuScene->Camera().PrepareCamCullPostPass(*frame_->gpuScene, ctx);
                if (!dec.active) { return {}; }
                if (dec.tessy && frame_->wind) // Tessy N5: the deferred clusters' sway pad, as pass A padded them
                {
                    const vfx::WindState& w = *frame_->wind;
                    const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                    const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                    for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
                }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCamCullPost);
                    Pass_CamCullPost(renderer, c, dec);
                };
            });
        gb.pGbufB = rg.AddPass2(RenderPass::Main_GBufferB, { gb.pCamCullPost },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->gpuScene || !frame_->gpuScene->Camera().CamHzbThisFrame()) { return {}; }
                const std::uint32_t bindPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                // Main_GBuffer's target list, verbatim: pass B draws with the same PSOs into the
                // same targets (Main_HzbA read depth in between).
                const auto& DG = ctx.renderer->GetDeferredForFrame();
                ctx.Use(DG.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                if constexpr (render::kObjectIdChannel) { ctx.Use(DG.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET); }
                ctx.Use(DG.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
                return [this, renderer, bindPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassGBufferB);
                    Pass_GBufferB(renderer, c, *frame_->camera, bindPoint);
                };
            });
    }
    gb.pGbufDone = (gb.pGbufB != GraphBuild::kNone) ? gb.pGbufB : gb.pGbuf;
}

// visibility.occlusionQueries: the camera's box queries against the depth.
void SceneRenderer::BuildOcclusionQueries(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Occlusion plan S3a: the camera prepare's box queries, drawn against the G-buffer depth
    // (read-only, no colour) right after the G-buffer -- UE's RenderOcclusion sits after the base
    // pass, before translucency, so glass and water never occlude. The builder declares nothing
    // on frames without a plan (method off, nothing to ask); Main_Hzb lists this pass as a
    // prerequisite so the depth's DEPTH_READ use is ordered before its NON_PIXEL consumers.
    gb.pOcclusion = rg.AddPass2(RenderPass::Main_OcclusionQueries, { gb.pGbufDone },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const vis::OcclusionQueryPlan* plan = frame_->occlusionPlan;
            const auto& D = renderer->GetDeferredForFrame();
            if (!plan || plan->method != vis::OcclusionMethod::Queries || plan->batches.empty() ||
                !frame_->occlusionQueries || D.dsv.ptr == 0)
            {
                return {};
            }
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_READ);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassOcclusionQueries);
                Pass_OcclusionQueries(renderer, c, point);
            };
        });
}

// visibility.hzbTest: the camera's boxes against the pyramid.
void SceneRenderer::BuildVisTest(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Occlusion plan S3b: the camera prepare's boxes tested against the pyramid just built --
    // UE's FHZBOcclusionTester::Submit runs right after its HZB build, for the same reason. Two
    // points: the dispatch (pyramid readable, results UAV) and the readback copy (results
    // COPY_SOURCE, which is where the frame leaves them). Nothing downstream depends on this
    // pass; its output is read by the CPU `vis.queryLatency` frames later. The gate repeats the
    // pyramid's own: a plan with the Hzb method on a frame with no pyramid must not run a test
    // against whatever the texture holds.
    gb.pVisTest = rg.AddPass2(RenderPass::Main_VisTest, { gb.pHzb },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const vis::OcclusionQueryPlan* plan = frame_->occlusionPlan;
            vis::HzbOcclusionTester* tester = frame_->hzbTester;
            const auto& D = renderer->GetDeferredForFrame();
            const bool hzbBuilt = resources_.GetHzbMaterial() && resources_.GetHzbCBSizeBytes() != 0u &&
                                  D.depthSRV.ptr != 0 && D.hzb.Get() != nullptr && D.hzbClosest.Get() != nullptr &&
                                  D.hzbMips != 0;
            if (!plan || plan->method != vis::OcclusionMethod::Hzb || plan->boxes.empty() ||
                !tester || !tester->Ready() || !hzbBuilt || D.hzbSRV.ptr == 0)
            {
                return {};
            }
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(tester->ResultsBuffer(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            ctx.Use(tester->ResultsBuffer(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassVisTest);
                Pass_VisTest(renderer, c, point);
            };
        });
}

// gbuffer: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideCameraOcclusion(Renderer* renderer, const SceneFrameData& frame)
{
    // Occlusion plan S5: the camera's two-pass HZB occlusion inside the indirect G-buffer. ONE
    // decision, here, because three passes exist or not by it and every consumer of the G-buffer
    // chains off whichever pass finishes it. The PREVIOUS pyramid may be tested against when the
    // slot before this one built it LAST frame, at this render size, under the same camera
    // history (an explicit cut makes last frame's matrices meaningless) -- otherwise the main
    // cull defers nothing this frame and the three passes cost one pyramid build: the frame's
    // SHAPE does not depend on history, only its work does. The registry gets the matrices and
    // the two pyramids now, before any builder runs (its own builder applies the final gate).
    decisions_.camHzb = false;
    if (frame.gpuScene)
    {
        GpuScene::CameraHzbParams p{};
        ID3D12Resource* prevHzb = nullptr;
        ID3D12Resource* curHzb = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE prevSrv{};
        D3D12_CPU_DESCRIPTOR_HANDLE curSrv{};
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        // The same gates as the Main_Hzb builder's: a frame this passes is a frame Main_HzbA
        // cannot decline, so the post cull never retests against a pyramid nobody rebuilt.
        const bool hzbReady = resources_.GetHzbMaterial() && resources_.GetHzbCBSizeBytes() != 0u &&
                              D.depthSRV.ptr != 0 && D.hzb.Get() != nullptr && D.hzbClosest.Get() != nullptr &&
                              D.hzbMips != 0 && D.hzbSRV.ptr != 0 && P.hzb.Get() != nullptr && P.hzbSRV.ptr != 0;
        if (render::g_gbufferHzbCullEnabled && frame.gbufferIndirect && frame.camera && hzbReady)
        {
            const Camera& cam = *frame.camera;
            const UINT w = renderer->GetRenderWidth();
            const UINT h = renderer->GetRenderHeight();
            const UINT prevSlot = (renderer->GetCurrentFrameIndex() + render::kFrameCount - 1u) % render::kFrameCount;
            const std::uint64_t frameNo = renderer->GetTotalFrameNumber();
            const CamHzbBuilt& b = camHzbBuilt_[prevSlot];
            const bool prevValid = frameNo > 0 && b.frame == frameNo - 1u && b.width == w && b.height == h &&
                                   b.revision == cam.GetHistoryRevision() &&
                                   P.hzbWidth == D.hzbWidth && P.hzbHeight == D.hzbHeight;
            // The previous pyramid was reduced from last frame's JITTERED depth, so it is tested
            // with last frame's jittered pair (the plan text says no-jitter; exact beats close).
            p.gCamPrevViewProj = cam.GetPrevViewProjMatrix();
            p.gCamPrevViewToClip = cam.GetPrevProjMatrix();
            p.gCamViewProj = cam.GetViewProjMatrix();
            p.gCamViewToClip = cam.GetProjMatrix();
            p.gCamViewRect[0] = 0;
            p.gCamViewRect[1] = 0;
            p.gCamViewRect[2] = static_cast<std::int32_t>(w);
            p.gCamViewRect[3] = static_cast<std::int32_t>(h);
            p.gCamHzbSize.x = D.hzbWidth;
            p.gCamHzbSize.y = D.hzbHeight;
            p.gCamHzbPrevValid = prevValid ? 1u : 0u;
            p.gCamHzbOn = 1u;
            prevHzb = P.hzb.Get();
            prevSrv = P.hzbSRV;
            curHzb = D.hzb.Get();
            curSrv = D.hzbSRV;
            decisions_.camHzb = true;
        }
        if (p.gCamHzbOn == 0u && frame.camera)
        {
            // Without the pyramid the camera's matrix and target still go in: Tessy's cluster cull drops a cluster that
            // holds no pixel centre of them (tessy.clusterCull) -- the G-buffer's jittered matrix, as above.
            p.gCamViewProj = frame.camera->GetViewProjMatrix();
            p.gCamViewRect[2] = static_cast<std::int32_t>(renderer->GetRenderWidth());
            p.gCamViewRect[3] = static_cast<std::int32_t>(renderer->GetRenderHeight());
        }
        frame.gpuScene->Camera().SetCameraHzb(p, prevHzb, prevSrv, curHzb, curSrv);
        const int state = decisions_.camHzb ? (1 + static_cast<int>(p.gCamHzbPrevValid)) : 0;
        if (state != camHzbLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "camera hzb cull: on={} prev-valid={} (frame {})",
                     decisions_.camHzb ? 1 : 0, p.gCamHzbPrevValid, renderer->GetTotalFrameNumber());
            camHzbLogged_ = state;
        }
    }
}

// forward.translucency: the transparents, the water's reflection, their fog, the translucents.
void SceneRenderer::BuildForward(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // No declarations: the driver sequences depth/scene copies (COPY_SOURCE/DEST flips mid-list)
    // before rebinding the targets — inherently ordered work. When glass reflections are active,
    // order the transparent pass after the glass-reflection compute (it samples glassReflection;
    // gb.pCompose + the AS build are covered transitively through it).
    //
    // ASYNC COMPUTE: `gb.pObjectCompute` runs on the compute queue and this is its ONLY graphics
    // consumer — the ocean surface samples the sim's maps here, and particle emitters are
    // transparent objects drawn in this same pass. The graph derives a cross-queue fence from
    // prereqs and mtDeps and NOT from resource declarations, so this entry is what makes the wait
    // exist at all. Dropping it as "already covered by the barriers" would be a read of maps the
    // compute queue is still writing.
    RenderGraph<kMainRenderGraphPassCount>::DependencyList transpDeps;
    transpDeps.push_back(gb.pCompose);
    if (decisions_.glassRefl) { transpDeps.push_back(gb.pGlassReflect); }
    transpDeps.push_back(gb.pObjectCompute);
    transpDeps.push_back(gb.pWaterMask);
    // L7: the water walks its lamps by the light grid this frame built (DeclareLightGridRead below).
    if (gb.pLightGrid != GraphBuild::kNone) { transpDeps.push_back(gb.pLightGrid); }
    auto pTransp = rg.AddPass2(RenderPass::Main_Transparent, transpDeps, /*mtDeps=*/{}, /*declares=*/{},
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DT = p.renderer->GetDeferredForFrame();
        TransparentPoints pts{};
        pts.copyDepth = DT.depthCopy.Get() != nullptr;
        pts.copyScene = DT.sceneOpaque.Get() != nullptr;
        // 1. Snapshot depth + opaque colour for the refraction/reflection reads.
        pts.copy = p.usePoint ? *p.usePoint : 0u;
        if (pts.copyDepth)
        {
            p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (pts.copyScene)
        {
            p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        // 2. The copies become PS-readable for the water draw, on every path. (The reflection
        // compute that used to sit between the copy and this point traces after the draw now, in
        // Main_WaterReflection, from the water's G-buffer layer.)
        p.NextPoint();
        pts.pixel = p.usePoint ? *p.usePoint : 0u;
        if (frame_->skybox) frame_->skybox->DeclareEnvironment(p, kSrvAll);
        // Plan S7, the direct read: glass binds the shadow cache pool (t14), at its rest.
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { p.Use(pool, render::LocalShadowCache::kRestState); }
        DeclareLocalShadowAtlasRead(p); // L7: the lamps' shadows on the water (t35 / t36)
        p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // The water masks' crossings (Main_WaterMask left them there; the surface reads them at t30).
        if (frame_->ocean) { frame_->ocean->DeclareWaterMaskRead(p); }
        // L7: the light grid the water walks its lamps by (t33 / t34), when this frame built it.
        DeclareLightGridRead(p);
        // Volumetric fog (plan A5): the ocean, glass and particles bind the integrated volume EVERY
        // frame (their tables must stay populated; the shaders gate on fogVolumeParams.x), so it is
        // declared PS-readable every frame too -- a descriptor over a NON_PIXEL resource is what GBV
        // flags on the ocean's fallback slots. On fog frames this is the UAV -> NPS -> PIXEL tail.
        if (DT.fogIntegrated.Get())
        {
            p.Use(DT.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        // Plan C3 on the water: the cloud shadow map, PIXEL-readable for the ocean's forward draw
        // (its rest is NON_PIXEL, the lighting's and the fog's state). "Built this frame" was
        // committed by the cloud shadow builder earlier in this phase; the ocean gets the SRV and
        // the projection together, or nothing (its gate is then 0 and the table holds a dummy).
        if (frame_->ocean)
        {
            if (volumetricCloud_.ShadowBuilt())
            {
                p.Use(volumetricCloud_.ShadowResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                frame_->ocean->SetCloudShadow(volumetricCloud_.ShadowViewProj(),
                    float4(volumetricCloud_.ShadowSurfaceStrength(), volumetricCloud_.ShadowFarDepthKm(),
                           std::clamp(frame_->settings.volumetricCloud.oceanBodyShadow, 0.0f, 1.0f), 0.0f),
                    volumetricCloud_.ShadowSrv());
            }
            else
            {
                frame_->ocean->SetCloudShadow(mat4{}, float4(0.0f, 0.0f, 0.0f, 0.0f), {});
            }
        }
        // The transports the water's table reads (R4.4, L7), published here: a builder runs before any pass records.
        PublishDirectInputs(p.renderer, /*glass=*/false);
        // 3. Rebind the forward targets. The fan-out chunks re-apply the velocity/objectID
        // pair per chunk; same states, so one registration covers them.
        p.NextPoint();
        pts.rebind = p.usePoint ? *p.usePoint : 0u;
        p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
        p.Use(DT.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        if constexpr (render::kObjectIdChannel) { p.Use(DT.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET); }
        // Plan S1 (docs/ocean_gbuffer_ssr_unification_plan.md): the water's G-buffer layer, UE's
        // SingleLayerWater. Lighting and compose are done with these four, so the water overwrites
        // them where it covers the opaque scene. Main_WaterReflection reads them and returns them
        // to their resting state -- the out-of-graph peeks (texture inspector, debug preview)
        // borrow from there.
        pts.water = WaterDrawsThisFrame();
        if (pts.water)
        {
            p.Use(DT.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        p.Use(DT.glassReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // 4. Per-object reads (ocean displacement, particle sim buffers), on fan-out workers.
        if (frame_->objects)
        {
            p.NextPoint();
            for (const auto& obj : *frame_->objects)
            {
                // B6.1: only the depth-writing half draws here. The rest is Main_Translucent's.
                if (!obj || !obj->IsTransparent() || !obj->IsDepthWritingTransparent()) { continue; }
                obj->PrepareRender(p);
            }
        }
        return [this, renderer, pts](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassTransparent);
            Pass_Transparent(renderer, c, *frame_->camera, *frame_->mainView, pts);
        };
    });

    // Ocean G-buffer plan S3/S4 (docs/ocean_gbuffer_ssr_unification_plan.md): the water's reflection,
    // traced AFTER the water draw from its G-buffer layer, resolved and composited into scene colour
    // before the fog. Its own OUTER pass and not points inside Main_Transparent: the trace reads the
    // depth the water wrote, a DEPTH_WRITE -> shader-read flip that cannot sit between that pass's
    // fan-out water chunks (the same reason Main_TransparentFog is a pass of its own, see below).
    auto pWater = rg.AddPass2(RenderPass::Main_WaterReflection, { pTransp },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DW = p.renderer->GetDeferredForFrame();
        const auto& PW = p.renderer->GetDeferredForPrevFrame();
        WaterReflectionPoints pts{};
        const bool water = WaterDrawsThisFrame();
        const auto ssr = resources_.GetSsrMaterial();
        pts.trace = water && ssr && ssr->GetPipelineState() && resources_.GetSsrCBSizeBytes() != 0u &&
                    DW.depthCopy.Get() != nullptr && DW.depthCopySRV.ptr != 0 &&
                    DW.oceanReflection.Get() != nullptr && DW.oceanReflectionUAV.ptr != 0 &&
                    PW.sceneSRV.ptr != 0;
        // The resolve, with its own history at the water reflection's size (same rules as the opaque one).
        {
            const auto temporal = resources_.GetSsrTemporalMaterial();
            const UINT ow = p.renderer->GetOceanReflectionTextureWidth();
            const UINT oh = p.renderer->GetOceanReflectionTextureHeight();
            // UE's rule (SceneFrameData waterReflectionTemporal): not while DLSS accumulates the frame itself.
            pts.temporalRun = pts.trace && frame_->settings.waterReflectionTemporal &&
                (!decisions_.willDlss || frame_->settings.waterReflectionTemporalUnderDlss) &&
                temporal && temporal->GetPipelineState() && resources_.GetSsrTemporalCBSizeBytes() != 0u &&
                DW.oceanReflectionHistory.Get() != nullptr && DW.oceanReflectionHistoryUAV.ptr != 0 &&
                PW.oceanReflectionHistorySRV.ptr != 0 && DW.oceanReflectionSRV.ptr != 0;
            const bool sameSize = oceanHistoryWidth_ == ow && oceanHistoryHeight_ == oh;
            oceanHistoryValid_ = pts.temporalRun && oceanHistoryFrames_ > 0u && sameSize;
            oceanHistoryFrames_ = pts.temporalRun ? (sameSize ? oceanHistoryFrames_ + 1u : 1u) : 0u;
            oceanHistoryWidth_ = ow;
            oceanHistoryHeight_ = oh;
        }
        const auto composite = resources_.GetWaterCompositeMaterial();
        pts.compositeRun = pts.trace && composite && composite->GetPipelineState() &&
                           resources_.GetWaterCompositeCBSizeBytes() != 0u && DW.sceneUAV.ptr != 0;

        // 1. The layer back to rest (every frame the water drew -- also the frames nothing traces), and
        // the trace's reads and target.
        pts.entry = p.usePoint ? *p.usePoint : 0u;
        if (water)
        {
            p.Use(DW.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gb2.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.trace)
        {
            p.Use(DW.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.depthCopy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (DW.hzb.Get()) { p.Use(DW.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
            p.Use(DW.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(PW.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        // 2. The resolve.
        p.NextPoint();
        pts.temporal = p.usePoint ? *p.usePoint : 0u;
        if (pts.temporalRun)
        {
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            p.Use(PW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // 3. The composite -- and, whether or not it runs, both reflection targets back to rest.
        p.NextPoint();
        pts.composite = p.usePoint ? *p.usePoint : 0u;
        if (pts.trace)
        {
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.temporalRun)
        {
            p.Use(DW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.compositeRun)
        {
            p.Use(DW.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        return [this, renderer, pts](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassWaterReflection);
            Pass_WaterReflection(renderer, c, *frame_->camera, pts);
        };
    });

    // B6.1: the alpha-blended forward draws, split out of Main_Transparent so that a screen-space fog
    // pass can sit between the two. Glass and particles neither write depth nor sit in the depth buffer,
    // so that pass cannot reach them -- they carry fog in their own shaders, as UE's translucency does,
    // and drawing them after it is what keeps the fog from reaching them twice. No copies and no ocean
    // reflection here: those belong to the water half and already ran.
    // B6.1: the fog, between the depth-writing transparents and the alpha-blended ones. Its own
    // OUTER pass and not a sub-pass of either, because it flips `depth` from DEPTH_WRITE to a shader
    // read and back -- a real state change, which the barrier compile expresses between passes but
    // not between two groups of fan-out chunks inside one (those resolve against a single current
    // point and can only ask for states already canonical there).
    auto pFog = rg.AddPass2(RenderPass::Main_TransparentFog, { pWater }, /*mtDeps=*/{},
        { { D.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
          { D.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
          { D.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET } },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            ctx.UseDeclared();
            if (frame_->skybox) { frame_->skybox->DeclareEnvironment(ctx, kSrvAll); }
            // D7 HAND-BACK for `Main_CloudShadow`, which is on the ASYNC COMPUTE queue -- and the
            // only declaration in this pass for a resource it does not use.
            //
            // The dependency it serves is CROSS-FRAME. The ocean samples the cloud shadow map in a
            // pixel shader (Main_Transparent, :1785) and leaves it in PIXEL_SHADER_RESOURCE; NEXT
            // frame the compute queue wants to write it, and an async acquire may not start from a
            // direct-queue-only state. So the graphics side hands it back here -- the first pass
            // after the ocean, registered unconditionally, riding a point it already emits.
            //
            // Guarded on ShadowBuilt() for the same reason the ocean's declaration is: with clouds
            // off the map is never written and never read, and a transition for a resource nobody
            // touched is noise in the barrier program.
            if (volumetricCloud_.ShadowBuilt())
            {
                ctx.Use(volumetricCloud_.ShadowResource(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            const auto& DF = ctx.renderer->GetDeferredForFrame();
            if (DF.fogIntegrated.Get())
            {
                ctx.Use(DF.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            // Part-B review: the water gets the aerial perspective the opaque scene got in compose.
            // Declared only on the frames the volume was built (the shader gates on aerialParams.x).
            if (skyAtmosphere_.AerialBuilt())
            {
                ctx.Use(skyAtmosphere_.AerialResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassTransparent);
                Pass_TransparentFog(renderer, c, *frame_->camera, point);
            };
        });

    // L2: glass walks the light grid's cells, so the pass opens after the grid's build (a frame without it: the one cell).
    RenderGraph<kMainRenderGraphPassCount>::DependencyList translucentDeps;
    RenderGraph<kMainRenderGraphPassCount>::PushDependency(translucentDeps, pFog);
    if (gb.pLightGrid != GraphBuild::kNone)
    {
        RenderGraph<kMainRenderGraphPassCount>::PushDependency(translucentDeps, gb.pLightGrid);
    }
    gb.pTranslucent = rg.AddPass2(RenderPass::Main_Translucent, translucentDeps, /*mtDeps=*/{}, /*declares=*/{},
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DT = p.renderer->GetDeferredForFrame();
        // 0. The depth with the water in it (Main_Transparent drew it), copied for the particles' soft fade
        // (DirectPassInputs::particleDepthWater): a drop falling into the sea fades instead of being cut by the water's depth.
        // The point is emitted every frame, the copy only when it is wanted.
        const bool copyWater = g_particleSoftWater && WaterDrawsThisFrame() && DT.depthWater.Get() != nullptr &&
                               DT.depthWaterSRV.ptr != 0;
        p.renderer->DirectInputsToPublish().particleDepthWater = copyWater ? DT.depthWaterSRV : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const std::uint32_t copyWaterPoint = p.usePoint ? *p.usePoint : 0u;
        if (copyWater)
        {
            p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.depthWater.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        p.NextPoint();
        // 1. Everything the alpha-blended draws read, plus the forward targets. Nothing flips state
        // inside this pass, so it is one point; the fan-out chunks re-apply the same states per chunk.
        const std::uint32_t rebind = p.usePoint ? *p.usePoint : 0u;
        if (copyWater) { p.Use(DT.depthWater.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); }
        if (frame_->skybox) { frame_->skybox->DeclareEnvironment(p, kSrvAll); }
        // Plan S7, the direct read: glass binds the shadow cache pool (t14), at its rest.
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { p.Use(pool, render::LocalShadowCache::kRestState); }
        DeclareLocalShadowAtlasRead(p); // glass's local shadows (Legacy, SDSM)
        p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (DT.fogIntegrated.Get())
        {
            p.Use(DT.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        p.Use(DT.glassReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // Plan S on glass slots (t21): bound every frame, read when glassSkyVis.x says it was traced.
        if (DT.skyVis.Get()) { p.Use(DT.skyVis.Get(), kSrvAll); }
        DeclareLightGridRead(p); // L2: glass's t15 / t16, when this frame built the grid
        p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
        p.Use(DT.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        if constexpr (render::kObjectIdChannel) { p.Use(DT.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET); }
        // 2. Per-object reads (particle sim buffers), on fan-out workers -- the same shape the
        // undivided pass had, and the point the workers' own Transition calls resolve against.
        if (frame_->objects)
        {
            p.NextPoint();
            for (const auto& obj : *frame_->objects)
            {
                if (!obj || !obj->IsTransparent() || obj->IsDepthWritingTransparent()) { continue; }
                obj->PrepareRender(p);
            }
        }
        // The transports and glass.hlsl's per-pass table (R4.4, L2), published here: a builder runs before any pass records.
        PublishDirectInputs(p.renderer, /*glass=*/true);
        return [this, renderer, rebind, copyWaterPoint, copyWater](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassTransparent);
            Pass_Translucent(renderer, c, *frame_->camera, *frame_->mainView, rebind, copyWaterPoint, copyWater);
        };
    });
}

// editor.objectIdPick: the editor's click-to-select -- the object-id channel read back under the cursor, on a frame a pick
// is pending (render::kObjectIdChannel; architecture plan R11).
void SceneRenderer::BuildObjectIdPick(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    gb.pObjectIdReadback = gb.pLightShafts;
    if (render::kObjectIdChannel && renderer->HasPendingObjectIdPick())
    {
        // pass-flow S5: with AddPass2 the builder is attached at Add time, so the old trap this
        // `if` guarded against (a Prepare set on an index that ALIASES pTransp when there is no
        // pending pick) cannot happen — there is no second call to misplace.
        gb.pObjectIdReadback = rg.AddPass2(RenderPass::Main_ObjectIdReadback, { gb.pLightShafts }, /*mtDeps=*/{},
            { { D.objectID.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE } },
            [renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [renderer, point](RenderGraphPassContext c) {
                    auto t = c.BeginCL();
                    SetCommandListName(t.cl, c.pass);
                    renderer->EmitPoint(t.cl, point);
                    renderer->RecordObjectIdPickReadback(t.cl);
                    c.EndCL(t);
                };
            });
    }
}

// overlays.debugDraw: the debug geometry and Tessy's cluster view.
void SceneRenderer::BuildDebugDraw(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;

    auto pDebugDraw = rg.AddPass2(RenderPass::Main_DebugDraw, { gb.pObjectIdReadback }, /*mtDeps=*/{},
        { { D.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
          { D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE } },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            DebugDrawSystem* const dd = renderer->GetDebugDrawSystem();
            // Tessy's cluster view draws here too; Main_ShadowCull's builder (earlier in this build) decided it.
            const bool tessyView = frame_->gpuScene && frame_->gpuScene->Atlas().TessyViewThisFrame();
            if ((!dd || !dd->HasCommands()) && !tessyView) { return {}; } // nothing submitted this frame
            ctx.UseDeclared();
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassDebugDraw);
                Pass_DebugDraw(renderer, c, *frame_->camera, point);
            };
        });

    gb.pSelectionOutline = pDebugDraw;
}

// editor.selectionOutline: the outline over the selected objects (render::kSelectionOutline; architecture plan R11).
void SceneRenderer::BuildSelectionOutline(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    if (render::kSelectionOutline && frame_->selectedEditorObjectCount != 0)
    {
        // pass-flow S5: the material / CB-size / handle checks the body used to make AFTER
        // declaring depth -> NPS and scene -> UAV are the builder's now.
        gb.pSelectionOutline = rg.AddPass2(RenderPass::Main_SelectionOutline, { gb.pSelectionOutline }, /*mtDeps=*/{},
            { { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!resources_.GetSelectionOutlineMaterial() ||
                    resources_.GetSelectionOutlineCBSizeBytes() == 0)
                {
                    return {};
                }
                const auto& DS = renderer->GetDeferredForFrame();
                if (DS.stencilSRV.ptr == 0 || DS.sceneUAV.ptr == 0) { return {}; }
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    Pass_SelectionOutline(renderer, c, point);
                };
            });
    }
}
