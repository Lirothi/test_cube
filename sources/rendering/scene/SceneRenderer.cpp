#include "rendering/scene/SceneRenderer.h"
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include "core/logging/Log.h"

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
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7: the direct read's pool page size
#include "rendering/shadows/VirtualShadowMap.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/lighting/LightGridSettings.h" // L8: lights.worldGrid gathers the world grid's lamps
#include "ocean/OceanRenderable.h" // caustics: flipbook SRV + water level + shared clock
#include "rendering/wind/WindState.h" // W3: fold WindState into the gbuffer per-view CB
#include "core/task/TaskSystem.h"
#include "rendering/streaming/TextureStreaming.h" // A3: manager tick
#include "rendering/renderables/FrameBoundsSource.h" // R24: the frame's objects for the streaming manager
#include "text/TextManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include <optional>
#include "core/containers/inl_vector.h"

// R1 (docs/scene_renderer_refactor_plan.md): the helpers every pass body uses moved to an
// INTERNAL header, verbatim, so the bodies can be split across translation units. The
// using-directive keeps every call site spelled exactly as it was.
#include "rendering/scene/SceneRenderInternal.h"
using namespace scene_internal;

void SceneRenderer::InitializeCommonResources(Renderer* renderer, ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    resources_.Initialize(renderer, uploadCmdList, uploadKeepAlive);
    // R3: the bloom reads materials and CB sizes off the bootstrapper for the life of the
    // renderer, so it takes the pointer once rather than being handed it per call.
    bloom_.Initialize(&resources_);
}

void SceneRenderer::FinalizeLevelLoad(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive,
    Skybox* skybox)
{
    resources_.Finalize(renderer, objects, uploadCmdList, uploadKeepAlive, skybox);
}

void SceneRenderer::RefreshMaterialHandles(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    Skybox* skybox)
{
    resources_.RefreshMaterialHandles(renderer, objects, skybox);
}

void SceneRenderer::Reset()
{
    resources_ = SceneResourceBootstrapper{};
    rtAs_.Reset();
    skyAtmosphere_.Reset();
    volumetricCloud_.Reset();
    for (DdgiVolume& volume : ddgi_) { volume.Reset(); }
    cloudHistoryFrames_ = 0u; cloudLogged_ = -1;
    lightShaftHistoryFrames_ = 0u; lightShaftLastSeconds_ = -1.0;
    fogDistantRevision_ = 0u;
    decisions_.reflectionTemporal = false;
    ssrHistoryValid_ = false;
    ssrHistoryFrames_ = 0u;
    ssrHistoryWidth_ = 0u;
    ssrHistoryHeight_ = 0u;
    oceanHistoryValid_ = false;
    oceanHistoryFrames_ = 0u;
    oceanHistoryWidth_ = 0u;
    oceanHistoryHeight_ = 0u;
    ssrSceneColorHistoryValid_ = false;
    ssrSceneColorHistoryFrames_ = 0u;
    ssrSceneColorHistoryWidth_ = 0u;
    ssrSceneColorHistoryHeight_ = 0u;
    ssrSceneColorCameraRevision_ = 0u;
    frame_ = nullptr;
}

void SceneRenderer::InvalidateRaytracing()
{
    // RT-only subset of Reset() — keep materials/handles, rebuild the acceleration structures +
    // bindless geom-info next RT frame. The per-frame register loop (GetOrUpdateMesh) re-runs
    // and re-reads current material SRVs after this clear.
    rtAs_.Invalidate();
}

// Barrier plan step 4: everything the pass bodies used to create lazily, created here instead —
// once per frame, before the render graph is built and therefore before anything records.
//
// Two reasons. A pass's Prepare callback can only register a resource that already exists, which
// is what the rest of the plan is built on. And a lazy grow inside a recording body FREES the
// previous allocation while earlier in-flight frames may still be reading it — that is exactly
// how the spot/point light buffers produced the DXGI_DEVICE_HUNG the --scene-stress harness was
// written to catch. Growing here, before any command list is open, removes the class of bug
// rather than working around it per resource.
//
// Everything called here is idempotent and cheap when nothing changed.
void SceneRenderer::EnsureFrameResources(Renderer* renderer, GpuIdlePoint& idle)
{
    if (!renderer || !frame_) { return; }
    skyAtmosphere_.Prepare(renderer, frame_->settings.skyAtmosphere);
    // The clouds' and the GI probe volumes' fixed resources: their Reconcile, at the frame's GPU-idle point (R8.2d).

    if (frame_->gpuScene)
    {
        // Was lazy inside RecordCull. Prepare needs the GI-scatter PSO to already exist,
        // because IsGiIndirectActive() gates on it and decides whether the GI instance
        // buffers get registered at all.
        frame_->gpuScene->EnsureShaderResources(renderer);
    }

    if (frame_->vsm)
    {
        frame_->vsm->EnsureFrameResources(renderer, frame_->gpuScene);
    }

    if (frame_->ocean)
    {
        // Was lazy inside OceanSimulation::Update, i.e. inside Main_ObjectCompute's RECORD body.
        frame_->ocean->EnsureSimulationResources(renderer, idle); // R8.2d: the caustics atlas waits through the point
    }

    if (frame_->lightManager)
    {
        // Same counts the passes derive; LightManager's light set does not change during Render.
        LightManager& lm = *frame_->lightManager;
        const size_t spots = lm.GetSpotLightCount();
        if (spots > 0) { lm.EnsureSpotLightBuffer(renderer, spots); }
        const size_t points = lm.PointLights().size();
        if (points > 0) { lm.EnsurePointLightBuffer(renderer, points); }

        // The GPU light buffers are CPU-filled HERE, before the graph runs, not in the lighting
        // pass bodies any more (async prep): Pass_RTTrace consumes them and must not depend on
        // the lighting passes' RECORD -- on the compute queue it could not. Everything read here
        // is settled by now: the light set is frozen for the frame and the shadow slots were
        // assigned in Scene's update (SelectShadowedSpots/Points). This frame slot's fence was
        // waited at BeginFrame, so writing the persistently-mapped ring is safe.
        const UINT frameIdx = renderer->GetCurrentFrameIndex();
        // L8: the lamps the world light grid is built from, gathered beside their buffers -- the reaches as authored,
        // before the occlusion below zeroes some (UpdateWorldLightGrid; a superset whose key does not move with the camera).
        const bool worldGrid = lightgrid::g_worldEnabled;
        worldGridSpots_.assign(worldGrid ? spots : 0u, Math::float4(0.0f, 0.0f, 0.0f, 0.0f));
        worldGridPoints_.assign(worldGrid ? points : 0u, Math::float4(0.0f, 0.0f, 0.0f, 0.0f));
        if (auto* spotCPU = lm.GetSpotLightBufferCPU(frameIdx); spotCPU && spots > 0)
        {
            const auto& spotLights = lm.SpotLights();
            for (size_t i = 0; i < spots; ++i)
            {
                const auto& light = spotLights[i];
                const auto& desc = light.GetRenderDesc();
                spotCPU[i].positionRange = Math::float4(desc.position, desc.range);
                if (worldGrid) { worldGridSpots_[i] = spotCPU[i].positionRange; }
                spotCPU[i].directionCosOuter = Math::float4(light.GetDirection(), light.GetCosOuter());
                spotCPU[i].colorIntensity =
                    Math::float4(desc.color, render::CandelaFromLumens(light.EffectiveFluxLm())); // P16.5; plan L's level
                // .w = the OLD receiver bias (NDC): 0 under UE's, which lives in the depth pass (plan S1,
                // BuildSpotShadowViewCB) -- the receivers (spot pass, glass, fog) subtract whatever is here.
                // The TEXEL bias (render::LocalShadowTexelBias, local_shadow_bias.hlsli) is 0 here too: it moves the receiver.
                const bool texelBias = render::LocalShadowTexelBias();
                spotCPU[i].shadowParams = Math::float4(light.GetCosInner(),
                    static_cast<float>(lm.GetSpotShadowSlot(i)), light.GetInvAngleRange(),
                    ((render::g_localShadowBiasUe || texelBias) && !render::VsmActive()) ? 0.0f : light.GetShadowDepthBias()); // VSM: as before
                // .z = UE's shadow fade (plan S3, LightManager::SelectShadowedSpots); the VSM path does not read it.
                const float spotFade = (render::g_localShadowFadeUe && !render::VsmActive()) ? lm.GetSpotShadowFade(i) : 1.0f;
                // TEXEL bias: .x = push texels, .w = normal texels (> 0 marks the mode); otherwise .x = the world normal bias.
                spotCPU[i].shadowParams2 = texelBias
                    ? Math::float4(render::LocalShadowPushTexels(desc.shadowSlopeBias), std::max(desc.volumetricIntensity, 0.0f),
                                   spotFade, render::LocalShadowNormalTexels(desc.shadowBias)) // S8: the light's own knobs
                    : Math::float4(light.GetShadowNormalBias(), std::max(desc.volumetricIntensity, 0.0f), spotFade, 0.0f);
                // Plan S9: its square in its atlas page, in page UV (LightManager::PackShadowAtlases) -- corner, size,
                // page. A light without a place gets the whole first page (it has no slot then, nothing reads it).
                {
                    const float spotPage = static_cast<float>(std::max(renderer->GetDeferredForFrame().spotShadowRes, 1u));
                    const std::uint32_t spotRes = lm.GetSpotShadowResolution(i);
                    const LightManager::ShadowAtlasPlacement place = lm.GetSpotShadowPlacement(i);
                    spotCPU[i].shadowAtlas = (place.page >= 0 && spotRes != 0u)
                        ? Math::float4(static_cast<float>(place.x) / spotPage, static_cast<float>(place.y) / spotPage,
                                       std::min(static_cast<float>(spotRes) / spotPage, 1.0f), static_cast<float>(place.page))
                        : Math::float4(0.0f, 0.0f, 1.0f, 0.0f);
                    // Plan S7, the direct read: its square in the cache pool (a page of the same size, Scene checked) --
                    // the page negative, which is how the receivers know to read the pool (page -w - 1).
                    const LightManager::ShadowAtlasPlacement direct = lm.GetSpotShadowDirect(i);
                    if (direct.page >= 0 && spotRes != 0u && LocalShadowPoolResource())
                    {
                        spotCPU[i].shadowAtlas = Math::float4(static_cast<float>(direct.x) / spotPage,
                            static_cast<float>(direct.y) / spotPage, std::min(static_cast<float>(spotRes) / spotPage, 1.0f),
                            -1.0f - static_cast<float>(direct.page));
                    }
                }
                spotCPU[i].viewProj = light.GetViewProjMatrix();
                // .z = plan S9e: its VSM view (the receivers read it; they know no layout).
                const int spotSlot = lm.GetSpotShadowSlot(i);
                spotCPU[i].shadowParams4 = Math::float4(vsm::LocalMovingMipBias(lm.GetSpotMobility(i)), // S10e
                    render::SpotShadowLinearDepth() ? 1.0f / std::max(light.GetShadowFar() - light.GetShadowNear(), 1.0e-4f)
                                                    : 0.0f, // S4: the linear depth's scale, BuildSpotShadowViewCB's
                    spotSlot >= 0 ? static_cast<float>(vsm::SpotView(static_cast<std::uint32_t>(spotSlot))) : 0.0f, desc.sourceRadius);
                // Plan S2: the filter's inputs (local_shadow_filter.hlsli). UE's soft transition for a spot is
                // 1/SpotLightTransitionScale (60) x 2 x ShadowBias of its normalised depth (ShadowRendering.cpp:2059-2075),
                // which spans the light's range: the ramp is that many METRES here, (f - n) / 60 at the default bias.
                {
                    const float nearP = light.GetShadowNear(); // plan S4: the projection's own (render::SpotShadowNear)
                    const float farP = light.GetShadowFar();
                    const float transitionScale = 60.0f / std::max((farP - nearP) * 2.0f * std::max(desc.shadowBias, 0.0f), 1.0e-4f);
                    spotCPU[i].shadowParams3 = Math::float4(nearP, transitionScale, 7.0f * std::max(desc.shadowSharpen, 0.0f) + 1.0f,
                                                            render::g_localShadowFilterUe ? 1.0f : 0.0f);
                }
                // S3a.6: an occluded influence volume can light no visible pixel -- zero range and
                // intensity, keep the entry in place (the shadow slot mapping is by index). Plan L: a lamp
                // switched off (by day, or before it comes on) costs the same nothing.
                if ((frame_->spotLightOccluded && i < frame_->spotLightOccluded->size() && (*frame_->spotLightOccluded)[i]) ||
                    light.EffectiveFluxLm() <= 0.0f)
                {
                    spotCPU[i].positionRange.w = 0.0f;
                    spotCPU[i].colorIntensity.w = 0.0f;
                }
            }
        }
        if (auto* pointCPU = lm.GetPointLightBufferCPU(frameIdx); pointCPU && points > 0)
        {
            const auto& pointLights = lm.PointLights();
            for (size_t i = 0; i < points; ++i)
            {
                const auto& desc = pointLights[i].GetRenderDesc();
                pointCPU[i].position = desc.position;
                pointCPU[i].radius = desc.radius;
                if (worldGrid) { worldGridPoints_[i] = Math::float4(desc.position, desc.radius); }
                pointCPU[i].color = desc.color;
                pointCPU[i].intensity = render::CandelaFromLumens(desc.luminousFluxLm); // P16.5
                // Per-light cube-shadow params = (slot/-1, bias, near, far=radius); near MUST match Scene.cpp's
                // cube-face projection EXACTLY -- PointShadowFactor reconstructs the compare depth from it.
                // The bias (local_shadow_bias.hlsli): UE's (plan S1) = -DepthBias, the fraction of the distance
                // 0.02 x 512/Res x 2 x shadowBias (ShadowRendering.cpp:1977-1979, r.Shadow.PointLightDepthBias 0.02),
                // its slope scale 3 x shadowSlopeBias (r.Shadow.PointLightSlopeScaleDepthBias 3) in volumetric.y;
                // or the old +0.10 world metres (B4) with shadow.localBiasUe off.
                const float pointShadowNear = render::PointShadowNear(desc.radius); // plan S4: Scene.cpp's faces
                const float pointShadowFar = std::max(desc.radius, pointShadowNear + 0.1f);  // ...and their far
                // Plan S4: the light's own cube-face resolution; UE's bias is per that.
                const float pointSlice = static_cast<float>(std::max(renderer->GetDeferredForFrame().pointShadowRes, 1u));
                const std::uint32_t pointResOwn = lm.GetPointShadowResolution(i);
                const float pointRes = pointResOwn ? std::min(static_cast<float>(pointResOwn), pointSlice) : pointSlice;
                // Plan S9: its 3f x 2f block in a point page (3 x 2 faces of pointSlice), in page UV.
                const LightManager::ShadowAtlasPlacement pointPlace = lm.GetPointShadowPlacement(i);
                const float pointPageW = 3.0f * pointSlice;
                const float pointPageH = 2.0f * pointSlice;
                pointCPU[i].shadowAtlas = (pointPlace.page >= 0)
                    ? Math::float4(static_cast<float>(pointPlace.x) / pointPageW, static_cast<float>(pointPlace.y) / pointPageH,
                                   pointRes / pointPageW, pointRes / pointPageH)
                    : Math::float4(0.0f, 0.0f, 1.0f / 3.0f, 0.5f);
                const float ueDepthBias = 0.02f * 512.0f / pointRes * 2.0f * std::max(desc.shadowBias, 0.0f);
                // The TEXEL bias (local_shadow_bias.hlsli): volumetric.y = push texels, shadowFade.w = normal texels
                // (> 0 marks the mode), shadowParams.y = 0 -- the receiver moves, the compare carries no bias.
                const bool texelBias = render::LocalShadowTexelBias();
                pointCPU[i].volumetric = Math::float4(std::max(desc.volumetricIntensity, 0.0f), // plan A4d
                                                      texelBias ? render::LocalShadowPushTexels(desc.shadowSlopeBias) // S8
                                                                : 3.0f * std::max(desc.shadowSlopeBias, 0.0f),
                                                      7.0f * std::max(desc.shadowSharpen, 0.0f) + 1.0f, // S2: UE's sharpen
                                                      render::g_localShadowFilterUe ? 1.0f : 0.0f);      // S2: UE's disc
                pointCPU[i].shadowParams = Math::float4(
                    static_cast<float>(lm.GetPointShadowSlot(i)),
                    texelBias ? 0.0f
                              : ((render::g_localShadowBiasUe && !render::VsmActive()) ? -std::max(ueDepthBias, 1.0e-9f) : 0.10f), // VSM: as before
                    pointShadowNear, desc.radius);
                // Plan S3: UE's shadow fade (LightManager::SelectShadowedPoints); the VSM path does not read it.
                // .y = plan S9: the atlas page; .z = plan S4: 1 / the face resolution (the filter's texel).
                pointCPU[i].shadowFade = Math::float4(
                    (render::g_localShadowFadeUe && !render::VsmActive()) ? lm.GetPointShadowFade(i) : 1.0f,
                    static_cast<float>(std::max(pointPlace.page, 0)), 1.0f / pointRes,
                    texelBias ? render::LocalShadowNormalTexels(desc.shadowBias) : 0.0f); // S8: the light's own knob
                // Plan S7, the direct read: its 3f x 2f block in the cache pool (a square page, in its UV), the page
                // negative -- the receivers then read the pool (page -y - 1).
                const LightManager::ShadowAtlasPlacement direct = lm.GetPointShadowDirect(i);
                const float poolPage = LocalShadowPoolResource()
                    ? static_cast<float>(frame_->localShadowCache->PageSize()) : 0.0f;
                if (direct.page >= 0 && poolPage > 0.0f)
                {
                    pointCPU[i].shadowAtlas = Math::float4(static_cast<float>(direct.x) / poolPage,
                        static_cast<float>(direct.y) / poolPage, pointRes / poolPage, pointRes / poolPage);
                    pointCPU[i].shadowFade.y = -1.0f - static_cast<float>(direct.page);
                }
                // .z = plan S9e: the VSM view of its +X face (the five others follow it).
                const int pointSlot = lm.GetPointShadowSlot(i);
                pointCPU[i].shadowParams4 = Math::float4(vsm::LocalMovingMipBias(lm.GetPointMobility(i)), // S10e
                    render::PointShadowLinearDepth() ? 1.0f / std::max(pointShadowFar - pointShadowNear, 1.0e-4f)
                                                     : 0.0f, // S4: the faces' linear depth scale, BuildPointShadowViewCB's
                    pointSlot >= 0 ? static_cast<float>(vsm::PointFaceView(static_cast<std::uint32_t>(pointSlot) * 6u)) : 0.0f,
                    desc.sourceRadius);
                if ((frame_->pointLightOccluded && i < frame_->pointLightOccluded->size() && (*frame_->pointLightOccluded)[i]) ||
                    desc.luminousFluxLm <= 0.0f)
                {
                    pointCPU[i].radius = 0.0f;
                    pointCPU[i].intensity = 0.0f; // S3a.6 / plan L, see the spot loop
                }
            }
        }
    }
    UpdateWorldLightGrid(renderer); // L8: SceneRenderer_Lighting.cpp
}

void SceneRenderer::Render(Renderer* renderer, const SceneFrameData& frame, GpuIdlePoint& idle)
{
    if (!renderer)
    {
        return;
    }

    frame_ = &frame;
    {
        CPU_SCOPE(ProfilerScopes::kSceneRendererEnsureResources);
        EnsureFrameResources(renderer, idle);
    }
    {
        CPU_SCOPE(ProfilerScopes::kSceneRendererDecideFrame);
        DecideFrame(renderer, frame);
    }
    // Texture streaming A3: the manager's frame stage (snapshot / apply) before the graph is built,
    // so this frame's Main_TextureStreaming records what it asked for.
    if (streaming::TextureStreaming* ts = renderer->GetTextureStreaming())
    {
        CPU_SCOPE(ProfilerScopes::kTextureStreamingTick);
        const streaming::FrameBoundsSource objects(frame.objects); // R24: the frame's objects as the bounds builder reads them
        ts->TickManager(renderer, frame.camera, objects);
    }

    // Until the graph's first AddPass: the submit timeline, the overlay task, the queue-mode sync, the graph reset.
    std::optional<Profiler::ScopedCpu> graphSetupScope(std::in_place, ProfilerScopes::kSceneRendererGraphSetup);
    renderer->BeginSubmitTimeline();

    const bool showProfilerOverlay = frame.settings.showProfiler;
    TaskSystem::TaskHandle overlayPrepTask = TaskSystem::Get().Submit([renderer, showProfilerOverlay]()
    {
        TextManager* tm = renderer->GetTextManager();
        if (!tm)
        {
            return;
        }

        if (showProfilerOverlay)
        {
            Profiler::Get().EmitOverlay(tm, /*x=*/16, /*y=*/64, /*maxLines=*/20);
        }

        tm->Build(renderer, nullptr);
    });

    // The deferred targets are stable between BeginFrame and Present, so pass
    // declarations capture the frame's resources directly. The declared states
    // are registered as first-use states on each pass's main command list; the
    // actual barriers are injected between command lists at submit time.
    const auto& D = renderer->GetDeferredForFrame();
    const auto& P = renderer->GetDeferredForPrevFrame();

    // The main graph is ~16 KB (MaxPasses x Pass, each with a std::function). Built as a
    // local it put that on Render's stack every frame and left no headroom — C6262 fired
    // the moment anything was added to Pass. Owned on the heap and Reset() per frame
    // instead: same semantics (a freshly empty graph), no per-frame stack cost, and no
    // per-frame allocation either.
    using MainRenderGraph = RenderGraph<kMainRenderGraphPassCount>;
    if (!mainRenderGraph_) { mainRenderGraph_ = std::make_unique<MainRenderGraph>(); }
    // The async switch is read by every AddPass2 below, so this is where a change to it first
    // matters and the only place it can be applied without splitting a frame between two queue
    // topologies. The developer window is drawn between BeginFrame and here, which is why the
    // drain cannot live in BeginFrame: it would always be one frame behind the click.
    renderer->SyncAsyncQueueMode();
    mainRenderGraph_->Reset();
    MainRenderGraph& rg = *mainRenderGraph_;
    graphSetupScope.reset();

    // R8.2: the frame's SHAPE is a table of steps (SceneRenderer_Graph.cpp, kFrameSteps), in schedule order.
    // Registration only — every builder these steps attach runs later, inside ExecuteParallel.
    GraphBuild gb{ rg, D, P };
    BuildFrameGraph(renderer, gb);

    // RenderObjectBatch's slots: every job of the last frame was joined by the wait below.
    objectBatchJobCount_.store(0, std::memory_order_relaxed);
#if TASKSYSTEM_ENABLE_PARALLEL_EXECUTION
    rg.ExecuteParallel(renderer, TaskSystem::Get());
#else
    rg.Execute(renderer);
#endif

    {
        CPU_SCOPE(ProfilerScopes::kFrameAsyncWait);
        TaskSystem::Get().WaitForTrackedAsyncTasks();
    }

    using EpilogueRenderGraph = RenderGraph<kEpilogueRenderGraphPassCount>;
    if (!epilogueRenderGraph_) { epilogueRenderGraph_ = std::make_unique<EpilogueRenderGraph>(); }
    epilogueRenderGraph_->Reset();
    EpilogueRenderGraph& epilogueRG = *epilogueRenderGraph_;
    // pass-flow S5: binds the backbuffer RTV/DSV and draws ImGui + text; comparator-verified to
    // perform no transitions, so the builder declares nothing and returns the body. The prep task
    // stays a REFERENCE capture on both levels: it is a handle the body consumes (Wait + Release),
    // not a frame decision, and it outlives this graph's Execute.
    epilogueRG.AddPass2(RenderPass::Epilogue_Overlay, {},
        [this, renderer, &overlayPrepTask](RenderGraphPassContext&) -> std::function<void(RenderGraphPassContext)> {
            return [this, renderer, &overlayPrepTask](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassOverlay);
                Pass_Overlay(renderer, c, overlayPrepTask);
            };
        });
    epilogueRG.Execute(renderer);
    renderer->EndFrame();
    if constexpr (render::kObjectIdChannel) { renderer->ResolveObjectIdPickReadback(); } // the editor's pick, read back

    frame_ = nullptr;
}

void SceneRenderer::Pass_PrologueClear(Renderer* r, RenderGraphPassContext ctx, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassPrologueClear);
        // The ocean maps' D7 release for Main_ObjectCompute on the compute queue (see the builder).
        // Empty, and therefore free, on a level without an ocean.
        r->EmitPoint(t.cl, point);
        r->RecordBindAndClear(t.cl);
    }
    ctx.EndCL(t);
}
