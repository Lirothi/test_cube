// Interior lighting plan D: the GI probe volume (DDGI over inline RayQuery) -- the two graph passes and
// what lighting reads. The volume's resources and per-frame placement are rendering/lighting/DdgiVolume;
// the shaders ddgi_trace_cs.hlsl, ddgi_update_cs.hlsl and ddgi_common.hlsli.
#include "rendering/scene/SceneRenderer.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "core/logging/Log.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "materials/Material.h"
#include "rendering/core/ComputeDispatch.h"
#include "rhi/RenderContext.h"
#include "rendering/core/RenderContextPool.h"
#include "rendering/core/RenderGraph.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/lighting/DirectionalLight.h"
#include "rendering/lighting/LightManager.h"
#include "rendering/lighting/WorldLightGrid.h" // L8: the tail of the trace's constants, its counters
#include "rendering/lighting/Skybox.h"
#include "rendering/view/Camera.h"
#include "rendering/scene/SceneRenderInternal.h"
#include "shaders/shared/shader_types.h"
#include "shaders/shared/ddgi_constants.h" // DdgiConstants's fields, once (R5.3)
#include "shaders/shared/ddgi_usage.h" // DdgiUsageConstants's fields, once (R5.3)
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <initializer_list>
#include "core/task/TaskSystem.h"
#include "ocean/OceanRenderable.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/RenderPass.h"
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/VirtualShadowMap.h"
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/wind/WindState.h"
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/debug/DebugDraw.h"
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include <array>
#include <cassert>
#include <chrono>
#include <fstream>
#include <DirectXPackedVector.h> // P8C-2o: the kernel is FP16 on disk
#include <memory>
#include <utility>
#include "core/Helpers.h" // GetTimeSeconds (P2 adaptation delta)
#include "core/diagnostics/DiagPaths.h" // P8C-2o kernel survey verdict
#include "rendering/renderables/GBufferRenderable.h" // per-slot RT materials (B3 follow-up)
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "text/TextManager.h"
#include <optional>
#include "core/containers/inl_vector.h"

namespace {
// Mirrors `cbuffer DdgiConstants` in shaders/ddgi_constants.hlsli (row-major; a matrix, then rows of 4).
struct DdgiConstants
{
    // shaders/shared/ddgi_constants.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float3 = shader_shared::float3;
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using int4 = shader_shared::int4;
    using uint = shader_shared::uint;
    using uint4 = shader_shared::uint4;
    DDGI_CONSTANTS_FIELDS
};
static_assert(sizeof(DdgiConstants) == 64 + 15 * 16, "DdgiConstants mirrors ddgi_constants.hlsli");
// L8: the tail is WORLD_LIGHT_GRID_FIELDS (SceneRenderer::WriteWorldLightGrid writes it whole).
static_assert(offsetof(DdgiConstants, wlgBoxMin) + WorldLightGrid::kConstantsBytes == sizeof(DdgiConstants),
              "DdgiConstants ends with WORLD_LIGHT_GRID_FIELDS");
static_assert(offsetof(DdgiConstants, wlgBoxMin) % 16u == 0u, "WORLD_LIGHT_GRID_FIELDS start a cbuffer row");

// Mirrors `cbuffer DdgiUsageCB` in shaders/ddgi_usage_cs.hlsl.
struct DdgiUsageConstants
{
    // shaders/shared/ddgi_usage.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using int4 = shader_shared::int4;
    using uint4 = shader_shared::uint4;
    DDGI_USAGE_FIELDS
};
static_assert(sizeof(DdgiUsageConstants) == 2 * 64 + 7 * 16, "DdgiUsageConstants mirrors ddgi_usage_cs.hlsl");
// ddgi_constants.hlsli kDdgiTrace*: what a probe ray's hit is lit by.
constexpr uint32_t kGiTraceSkyRay = 1u;
constexpr uint32_t kGiTraceLights = 2u;
constexpr uint32_t kGiTraceBounceVisibility = 4u;
constexpr uint32_t kGiTraceSkipInactive = 8u;

// Bindless scene slots of the trace (BindlessTable kScenePerFrame = 61): reflections own 0-12 and 46-49, the debug
// view 13-16, the glass dispatch 17-25, the sky visibility 26-31, 40-41 and 50-53, the world light grid 56-60 (L8,
// SceneRenderer_Lighting.cpp: written once a frame, the trace reads them through WriteWorldLightGrid). Per cascade: rays,
// irradiance, depth, state -- the near one 33-36, the far one 42-45 -- and the usage stamps 54 / 55; the rest is shared.
constexpr UINT kGiSlotTlas = 32;
constexpr UINT kGiSlotRays[2] = { 33, 42 };
constexpr UINT kGiSlotIrradiance[2] = { 34, 43 };
constexpr UINT kGiSlotDepth[2] = { 35, 44 };
constexpr UINT kGiSlotState[2] = { 36, 45 };
constexpr UINT kGiSlotUsage[2] = { 54, 55 };
constexpr UINT kGiSlotSkyIrradiance = 37;
constexpr UINT kGiSlotSpots = 38;
constexpr UINT kGiSlotPoints = 39;
// The near cascade fades into the far one over its outer metres (DdgiIrradiance's edge fade, in cells):
// one cell alone (0.5 m) is a seam a walk across makes visible.
constexpr float kGiNearFadeMetres = 2.0f;

// The part both passes share: where the volume stands, which probes, the rays' rotation, which of them sleep.
DdgiConstants MakeVolumeConstants(const DdgiVolume::Frame& f, const SceneRenderSettings& s, uint32_t stamp)
{
    DdgiConstants c{};
    c.rayRotation = f.rayRotation;
    c.volumeBase[0] = f.baseCell[0];
    c.volumeBase[1] = f.baseCell[1];
    c.volumeBase[2] = f.baseCell[2];
    c.volumeBase[3] = static_cast<int32_t>(f.generation);
    c.volumeParams.x = f.spacing;
    c.volumeParams.y = std::clamp(s.giHysteresis, 0.0f, 0.99f);
    c.volumeParams.z = std::max(s.giRayDistance, 1.0f);
    // The depth moments only need to say "an occluder nearer than any point the probe lights":
    // those are at most a cell diagonal away, so twice the spacing keeps FP16 precise.
    c.volumeParams.w = 2.0f * f.spacing;
    c.schedule[0] = f.divisor;
    c.schedule[1] = f.phase;
    c.schedule[2] = f.probes;
    c.schedule[3] = f.seed;
    // The trace and the update must agree on these (which rays exist, which fixed rays were traced).
    c.blendRays = std::clamp((s.giRays + 15u) / 16u * 16u, 16u, DdgiVolume::kMaxBlendRays);
    c.fixedRayPeriod = std::clamp(s.giFixedRayPeriod, 1u, 64u);
    c.updateIndex = f.updateIndex;
    c.frameStamp = stamp;
    c.sleepPeriod = std::clamp(s.giSleepPeriod, 1u, 64u);
    c.traceFlags =(s.giSkyRay ? kGiTraceSkyRay : 0u) | (s.giLights ? kGiTraceLights : 0u) |
                   (s.giBounceVisibility ? kGiTraceBounceVisibility : 0u) | (s.giSkipInactive ? kGiTraceSkipInactive : 0u);
    return c;
}
} // namespace

void SceneRenderer::FillGiShaderParams(uint32_t cascade, int32_t outBase[4], Math::float4& outParams) const
{
    const DdgiVolume& volume = ddgi_[std::min(cascade, kGiCascades - 1u)];
    const int* base = volume.BaseCell();
    outBase[0] = base[0];
    outBase[1] = base[1];
    outBase[2] = base[2];
    outBase[3] = static_cast<int32_t>(volume.AppliedGeneration());
    const SceneRenderSettings& s = frame_->settings;
    const bool applied = cascade == 0u ? decisions_.giApplied : decisions_.giFarApplied;
    const float spacing = std::max(volume.Spacing(), 1.0e-3f);
    // The near cascade fades over kGiNearFadeMetres when the far one takes over beyond it, else over
    // its last cell (the volume's edge, as before the far cascade existed).
    const float fadeCells = (cascade == 0u && decisions_.giFarApplied) ? std::max(kGiNearFadeMetres / spacing, 1.0f) : 1.0f;
    outParams = Math::float4(applied ? volume.Spacing() : 0.0f, std::max(s.giIntensity, 0.0f),
                             static_cast<float>(s.giDebug), fadeCells);
}

void SceneRenderer::BuildGi(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    giTraced_.store(false);
    if (!decisions_.gi || !ddgi_[0].Ready() || gb.pBuildAS == static_cast<size_t>(-1) || !frame_->camera)
    {
        return; // the atlases keep the last generation traced; lighting reads it while giApplied says so
    }
    const SceneRenderSettings& s = frame_->settings;
    GiChain chain{};
    chain.cascades = decisions_.giFar ? 2u : 1u;
    const Math::float3 cameraPos = frame_->camera->GetPosition();
    chain.frame[0] = ddgi_[0].BeginFrame(cameraPos, s.giSpacing, s.giUpdateDivisor);
    if (chain.cascades > 1u)
    {
        // At least twice the near spacing, or the far cascade is the near one again.
        chain.frame[1] = ddgi_[1].BeginFrame(cameraPos, std::max(s.giFarSpacing, 2.0f * s.giSpacing), s.giFarDivisor);
    }
    // The usage stamps' clock (ddgi_usage_cs.hlsl), one for both cascades.
    chain.stamp = static_cast<uint32_t>(renderer->GetTotalFrameNumber());

    // The trace: on the DIRECT queue, after Pass_BuildAS -- the TLAS and the bindless table are
    // undeclared reads, and the body decides from FrameReady, which the BuildAS recording sets (the
    // mtDep, as for RTTrace and SkyVis). It needs no G-buffer, but it WAITS for one: BuildAS is on the
    // async queue, so a graphics pass with nothing else before it is scheduled right after the prologue
    // and parks the whole graphics queue on that cross-queue wait -- 518 us idle every frame on
    // wind_test (the compute queue starts BuildAS ~350 us after the prologue's signal, the graphics
    // queue resumes ~160 us after BuildAS's). Behind the G-buffer the wait is long satisfied: GPU.Frame
    // 4.019 -> 3.521 ms, CPU.Frame 4.242 -> 3.628 (interleaved x3, every run apart). The rule of
    // Main_OceanReadback's hole (docs/async_compute_plan.md, "the GI trace parked the graphics queue").
    // Both cascades in one pass each: two dispatches in one list, their rays in their own buffers.
    RenderGraph<kMainRenderGraphPassCount>::DependencyList tracePrereqs{};
    RenderGraph<kMainRenderGraphPassCount>::PushDependency(tracePrereqs, gb.pBuildAS);
    RenderGraph<kMainRenderGraphPassCount>::PushDependency(tracePrereqs, gb.pGbufDone);
    const size_t pTrace = rg.AddPass2(RenderPass::Main_GiTrace, tracePrereqs, { gb.pBuildAS }, {},
        [this, renderer, chain](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            GiChain c = chain;
            const auto& D = renderer->GetDeferredForFrame();
            // The usage stamps first (ddgi_usage_cs.hlsl): the screen's depth and normals, NON_PIXEL as GTAO and the RT
            // passes leave them (D7). Without them the stamps are not written and every placed probe reads idle.
            // Only while probes may sleep: at gi.sleepPeriod 1 nothing reads the stamps (the trace's idle needs > 1).
            c.stampUsage = frame_->settings.giSleepPeriod > 1u && ddgi_[0].UsageMaterial() && D.depthSRV.ptr != 0 &&
                           D.gbSRV[1].ptr != 0 && D.depth.Get() && D.gb1.Get();
            ctx.NextPoint();
            c.point = ctx.usePoint ? *ctx.usePoint : 0u;
            if (c.stampUsage)
            {
                ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            for (uint32_t k = 0u; k < c.cascades; ++k)
            {
                ctx.Use(ddgi_[k].Rays(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(ddgi_[k].Irradiance(), DdgiVolume::kRestState); // the infinite bounce reads last frame's
                ctx.Use(ddgi_[k].Depth(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].State(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].Usage(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            DeclareWorldLightGridCounters(ctx, WorldLightGrid::kConsumerGi); // L8, lights.gridVerify
            ctx.NextPoint();
            c.pointStamped = ctx.usePoint ? *ctx.usePoint : 0u;
            for (uint32_t k = 0u; k < c.cascades; ++k)
            {
                ctx.Use(ddgi_[k].Usage(), DdgiVolume::kRestState); // the trace and the update read the stamps
            }
            ctx.NextPoint();
            c.pointRestore = ctx.usePoint ? *ctx.usePoint : 0u;
            for (uint32_t k = 0u; k < c.cascades; ++k)
            {
                ctx.Use(ddgi_[k].Rays(), DdgiVolume::kRestState); // the update reads them; the transition is the sync
            }
            return [this, renderer, c](RenderGraphPassContext pc) {
                CPU_SCOPE(ProfilerScopes::kPassGiTrace);
                Pass_GiTrace(renderer, pc, c);
            };
        });
    gb.pGiTrace = pTrace; // L8: its world-grid counters are copied after it
    // The update blends what the trace wrote; its mtDep on the trace is what lets it read giTraced_.
    gb.pGiUpdate = rg.AddPass2(RenderPass::Main_GiUpdate, { pTrace }, { pTrace }, {},
        [this, renderer, chain](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            GiChain c = chain;
            ctx.NextPoint();
            c.point = ctx.usePoint ? *ctx.usePoint : 0u;
            for (uint32_t k = 0u; k < c.cascades; ++k)
            {
                ctx.Use(ddgi_[k].Rays(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].Usage(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].Irradiance(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(ddgi_[k].Depth(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(ddgi_[k].State(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            ctx.NextPoint();
            c.pointRestore = ctx.usePoint ? *ctx.usePoint : 0u;
            for (uint32_t k = 0u; k < c.cascades; ++k)
            {
                ctx.Use(ddgi_[k].Irradiance(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].Depth(), DdgiVolume::kRestState);
                ctx.Use(ddgi_[k].State(), DdgiVolume::kRestState);
            }
            return [this, renderer, c](RenderGraphPassContext pc) {
                CPU_SCOPE(ProfilerScopes::kPassGiUpdate);
                Pass_GiUpdate(renderer, pc, c);
            };
        });
}

void SceneRenderer::Pass_GiTrace(Renderer* renderer, RenderGraphPassContext ctx, const GiChain& chain)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    renderer->EmitPoint(t.cl, chain.point); // rays, usage -> UAV; depth, GB1 readable

    // Which probes the screen reads this frame (ddgi_usage_cs.hlsl): a quarter-resolution sample of the depth, both
    // cascades at once. The trace and the update below read the stamps (gi.sleepPeriod).
    if (chain.stampUsage && frame_->camera)
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGiUsage);
        renderer->BindDescriptorHeaps(t.cl);
        const auto& D = renderer->GetDeferredForFrame();
        const Camera& camera = *frame_->camera;
        DdgiUsageConstants u{};
        u.invView = camera.GetInvViewMatrix();
        u.invProj = camera.GetInvProjMatrix(); // jittered, as the depth it reads
        const Math::float3 eye = camera.GetPosition();
        u.cameraPos = Math::float4(eye.x, eye.y, eye.z, 0.0f);
        for (int a = 0; a < 3; ++a)
        {
            u.nearBase[a] = chain.frame[0].baseCell[a];
            u.farBase[a] = chain.frame[chain.cascades > 1u ? 1 : 0].baseCell[a];
        }
        u.nearParams = Math::float4(chain.frame[0].spacing, 1.0f, 0.0f, 0.0f);
        u.farParams = Math::float4(chain.frame[chain.cascades > 1u ? 1 : 0].spacing, chain.cascades > 1u ? 1.0f : 0.0f,
                                   0.0f, 0.0f);
        const uint32_t w = std::max(1u, renderer->GetRenderWidth());
        const uint32_t h = std::max(1u, renderer->GetRenderHeight());
        u.grid[0] = (w + 3u) / 4u;
        u.grid[1] = (h + 3u) / 4u;
        u.grid[2] = chain.stamp & 3u;        // this frame's pixel of each 4x4 block: all 16 in 16 frames
        u.grid[3] = (chain.stamp >> 2) & 3u;
        u.stamp[0] = chain.stamp;
        const D3D12_CPU_DESCRIPTOR_HANDLE farUav = ddgi_[chain.cascades > 1u ? 1 : 0].UsageUav();
        RecordComputeDispatch(renderer, t.cl, ddgi_[0].UsageMaterial(), static_cast<UINT>(sizeof(u)),
                              [&u](std::uint8_t* dest) { std::memcpy(dest, &u, sizeof(u)); },
                              { D.depthSRV, D.gbSRV[1] }, { ddgi_[0].UsageUav(), farUav }, {}, u.grid[0], u.grid[1]);
    }
    renderer->EmitPoint(t.cl, chain.pointStamped); // usage -> readable

    Material* material = ddgi_[0].TraceMaterial();
    const UINT frameIndex = renderer->GetCurrentFrameIndex();
    const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
    const bool traceable = material && frame_->dirLight && rtAs_.Bindless().FrameReady(frameIndex) &&
                           tlasSrv.ptr != 0 && rtAs_.Manager().TlasInstanceCount(frameIndex) != 0;
    giTraced_.store(traceable);
    if (traceable)
    {
        auto& bindless = rtAs_.Bindless();
        bindless.WriteSceneDescriptor(frameIndex, kGiSlotTlas, tlasSrv);
        for (uint32_t k = 0u; k < chain.cascades; ++k)
        {
            bindless.WriteSceneDescriptor(frameIndex, kGiSlotRays[k], ddgi_[k].RaysUav());
            bindless.WriteSceneDescriptor(frameIndex, kGiSlotIrradiance[k], ddgi_[k].IrradianceSrv());
            bindless.WriteSceneDescriptor(frameIndex, kGiSlotDepth[k], ddgi_[k].DepthSrv());
            bindless.WriteSceneDescriptor(frameIndex, kGiSlotState[k], ddgi_[k].StateSrv());
            bindless.WriteSceneDescriptor(frameIndex, kGiSlotUsage[k], ddgi_[k].UsageSrv());
        }
        Skybox* skybox = frame_->skybox;
        const bool haveSkyIrradiance = skybox && skybox->HasIbl();
        if (haveSkyIrradiance) { bindless.WriteSceneDescriptor(frameIndex, kGiSlotSkyIrradiance, skybox->IrradianceSrv()); }
        // The spot/point buffers, CPU-filled in EnsureFrameResources (as Pass_RTTrace reads them).
        LightManager* lm = frame_->lightManager;
        const UINT spotCount = lm ? static_cast<UINT>(lm->GetSpotLightCount()) : 0u;
        const UINT pointCount = lm ? static_cast<UINT>(lm->PointLights().size()) : 0u;
        const D3D12_CPU_DESCRIPTOR_HANDLE spotSrv = lm ? lm->GetSpotLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const D3D12_CPU_DESCRIPTOR_HANDLE pointSrv = lm ? lm->GetPointLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const bool haveSpots = spotCount > 0u && spotSrv.ptr != 0;
        const bool havePoints = pointCount > 0u && pointSrv.ptr != 0;
        if (haveSpots) { bindless.WriteSceneDescriptor(frameIndex, kGiSlotSpots, spotSrv); }
        if (havePoints) { bindless.WriteSceneDescriptor(frameIndex, kGiSlotPoints, pointSrv); }

        // Bespoke bindless dispatch, as Pass_RTTrace: the persistent heap, then the frame heap back.
        ID3D12DescriptorHeap* heaps[] = { bindless.Heap() };
        t.cl->SetDescriptorHeaps(1, heaps);
        t.cl->SetComputeRootSignature(material->GetRootSignature());
        t.cl->SetPipelineState(material->GetPipelineState());
        const SceneRenderSettings& s = frame_->settings;
        const DirectionalLight& dl = *frame_->dirLight;
        for (uint32_t k = 0u; k < chain.cascades; ++k)
        {
            GPU_SCOPE(t.cl, k == 0u ? ProfilerScopes::kPassGiTrace : ProfilerScopes::kPassGiTraceFar);
            DdgiConstants c = MakeVolumeConstants(chain.frame[k], s, chain.stamp);
            c.usageIndex = bindless.SceneIndex(frameIndex, kGiSlotUsage[k]);
            c.sunDirWS = dl.GetDirection();
            c.ambientIntensity = dl.GetAmbient();
            c.lightRgb = dl.GetEffectiveColor(); // lighting_cs's lightRgb: the sun (or the moon) with its intensity
            c.skyIrradianceScale = skybox ? skybox->GetExposure() * dl.GetSkyFillIntensity() : 0.0f;
            c.tlasIndex = bindless.SceneIndex(frameIndex, kGiSlotTlas);
            c.geomInfoIndex = bindless.GeomInfoIndex(frameIndex);
            c.rayUavIndex = bindless.SceneIndex(frameIndex, kGiSlotRays[k]);
            c.irradianceIndex = bindless.SceneIndex(frameIndex, kGiSlotIrradiance[k]);
            c.depthIndex = bindless.SceneIndex(frameIndex, kGiSlotDepth[k]);
            c.stateIndex = bindless.SceneIndex(frameIndex, kGiSlotState[k]);
            c.skyIrradianceIndex = haveSkyIrradiance ? bindless.SceneIndex(frameIndex, kGiSlotSkyIrradiance) : 0u;
            c.spotLightIndex = bindless.SceneIndex(frameIndex, kGiSlotSpots);
            c.spotCount = haveSpots ? spotCount : 0u;
            c.pointLightIndex = bindless.SceneIndex(frameIndex, kGiSlotPoints);
            c.pointCount = havePoints ? pointCount : 0u;
            // L8: a probe ray's hit walks the lamps of its world grid cell (or every lamp: lights.worldGrid 0).
            WriteWorldLightGrid(reinterpret_cast<std::uint8_t*>(&c.wlgBoxMin), WorldLightGrid::kConsumerGi, frameIndex,
                                c.pointCount, c.spotCount, 0u);
            // Each cascade feeds back into its own hits once a generation of it exists to read.
            c.bounceOn = (s.giInfiniteBounce && ddgi_[k].AppliedGeneration() == chain.frame[k].generation) ? 1u : 0u;
            c.twoSidedSheets = s.giTwoSidedSheets ? 1u : 0u;
            c.meshOpacity = s.rtMeshOpacity;
            c.skyRayDistance = std::max(s.skyVisMaxDistance, 0.5f); // plan S's reach for the sky at a hit

            auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(DdgiConstants), render::kConstantBufferAlignment);
            std::memcpy(cb.cpu, &c, sizeof(c));
            t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
            t.cl->Dispatch(chain.frame[k].probes, 1, 1);
        }
        renderer->BindDescriptorHeaps(t.cl);
    }
    renderer->EmitPoint(t.cl, chain.pointRestore); // rays -> rest
    ctx.EndCL(t);
}

void SceneRenderer::Pass_GiUpdate(Renderer* renderer, RenderGraphPassContext ctx, const GiChain& chain)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    renderer->EmitPoint(t.cl, chain.point); // atlases + state -> UAV
    Material* material = ddgi_[0].UpdateMaterial();
    if (material && giTraced_.load())
    {
        renderer->BindDescriptorHeaps(t.cl);
        for (uint32_t k = 0u; k < chain.cascades; ++k)
        {
            GPU_SCOPE(t.cl, k == 0u ? ProfilerScopes::kPassGiUpdate : ProfilerScopes::kPassGiUpdateFar);
            DdgiVolume& volume = ddgi_[k];
            const DdgiConstants c = MakeVolumeConstants(chain.frame[k], frame_->settings, chain.stamp);
            auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(DdgiConstants), render::kConstantBufferAlignment);
            std::memcpy(cb.cpu, &c, sizeof(c));
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ volume.RaysSrv(), volume.UsageSrv() }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ volume.IrradianceUav(), volume.DepthUav(), volume.StateUav() }).gpu;
            if (material->Bind(t.cl, rc))
            {
                t.cl->Dispatch(chain.frame[k].probes, 1, 1); // one group per probe
                volume.MarkTraced(chain.frame[k].generation);
            }
        }
    }
    renderer->EmitPoint(t.cl, chain.pointRestore); // back to rest for lighting (and next frame's trace)
    ctx.EndCL(t);
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// gi's Reconcile, at the frame's GPU-idle point (R8.2: RenderScene::Render -> SceneRenderer::Reconcile): the GI probe
// volumes a graphics level (or a knob) turned off give their memory back.
void SceneRenderer::ReconcileGi(Renderer* renderer, GpuIdlePoint&, const SceneFrameData& frame)
{
    ReleaseUnwantedGi(renderer, frame.settings.giEnabled && renderer->IsRaytracingSupported(), frame.settings.giFarCascade);
    // Plan D: the GI probe volumes' fixed resources, once GI (and its far cascade) is wanted on RT hardware.
    // R8.2d: made here, where they are freed (was EnsureFrameResources).
    if (frame.settings.giEnabled && renderer->IsRaytracingSupported())
    {
        ddgi_[0].Prepare(renderer);
        if (frame.settings.giFarCascade) { ddgi_[1].Prepare(renderer); }
    }
}

bool SceneRenderer::ReleaseUnwantedGi(Renderer* renderer, bool giWanted, bool farWanted)
{
    const bool freeNear = ddgi_[0].Held() && !giWanted;
    const bool freeFar = ddgi_[1].Held() && (!giWanted || !farWanted);
    if (!renderer || (!freeNear && !freeFar)) { return false; }
    // R16.10: to render::deferred, not a GPU idle -- the frames in flight still trace and read the probes.
    if (freeFar) { ddgi_[1].Retire(); }
    if (freeNear) { ddgi_[0].Retire(); }
    LOG_INFO(logging::LogCategory::Render, "GI probe volumes: {} freed (the knob turned {} off)",
             freeNear && freeFar ? "both cascades" : freeNear ? "the near cascade" : "the far cascade",
             freeNear ? "gi.enabled" : "gi.far");
    return true;
}
