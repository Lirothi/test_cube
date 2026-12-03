// Plan S's fallback WITHOUT ray tracing (`skyVis.fallback`): the world drawn from above, reduced, and traced into the
// sky visibility's target. The map's resources and placement are SkyOcclusionMap; the shader sky_occlusion_cs.hlsl
// says what it computes; the builders are at the end of this file (R8.2: BuildSkyOcclusionMap -- Main_SkyOcclusionMap,
// Main_SkyOcclusionReduce in the prologue; BuildSkyVisibility -- Main_SkyVisFallback where the RT trace would be).
#include "rendering/scene/SceneRenderer.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "rendering/view/Camera.h"
#include "rendering/scene/SkyOcclusionMap.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "materials/Material.h"
#include "rendering/core/ComputeDispatch.h"
#include "rendering/core/RenderGraph.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/lighting/DirectionalLight.h"
#include "rendering/lighting/Skybox.h"
#include "rendering/meshes/Mesh.h"
#include "rendering/renderables/RenderableObject.h"
#include "rendering/wind/WindState.h"

#include "rendering/scene/SceneRenderInternal.h"
#include "shaders/shared/shader_types.h"
#include "shaders/shared/sky_occlusion.h" // SkyOcclusionConstants's fields, once (R5.3)
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include <initializer_list>
#include "core/task/TaskSystem.h"
#include "ocean/OceanRenderable.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/RenderPass.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/VirtualShadowMap.h"
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/debug/DebugDraw.h"
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include "core/logging/Log.h"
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
using namespace scene_internal;

namespace
{
// Mirrors `cbuffer SkyOcclusionCB` in sky_occlusion_cs.hlsl (row-major; four matrices, then rows of 4). One block for the
// three entry points.
struct SkyOcclusionConstants
{
    // shaders/shared/sky_occlusion.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using uint4 = shader_shared::uint4;
    SKY_OCCLUSION_FIELDS
};
static_assert(sizeof(SkyOcclusionConstants) == 4 * 64 + 5 * 16, "SkyOcclusionConstants mirrors sky_occlusion_cs.hlsl");

// A caster draws into the map at a coarse LOD (its LOD 2, or its last): a 0.25 m texel seen from 100 m up has no use for
// a palm's LOD 0, and the map is redrawn as the camera crosses its snap steps. A GPU-instanced caster at LOD 0, the only
// LOD its shadow path draws (Pass_CSM's rule); the terrain at LOD 0, the ground every direction stops on.
UINT MapLod(const RenderableObjectBase* obj, bool terrain)
{
    if (terrain || !obj || obj->IsGpuInstancedCaster()) { return 0u; }
    const RenderableObject* ro = obj->As<RenderableObject>();
    const Mesh* mesh = ro ? ro->GetMesh() : nullptr;
    return mesh ? mesh->ClampExplicitLod(2u) : 0u;
}

// The receiver's lift off its surface along its normal before it marches.
constexpr float kNormalLift = 0.1f;
} // namespace

void SceneRenderer::Pass_SkyOcclusionMap(Renderer* renderer, RenderGraphPassContext ctx, SkyOcclusionMap& map,
                                         std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSkyOcclusionMap);
        renderer->EmitPoint(t.cl, point); // the three depths -> DEPTH_WRITE
        const SkyOcclusionMap::Placement& p = map.Current();
        const float size = static_cast<float>(map.DepthSize());
        const D3D12_VIEWPORT vp{ 0.0f, 0.0f, size, size, 0.0f, 1.0f };
        const D3D12_RECT sc{ 0, 0, static_cast<LONG>(size), static_cast<LONG>(size) };
        const auto draw = [&](D3D12_CPU_DESCRIPTOR_HANDLE dsv, const SceneView& view, const Math::mat4& viewMatrix,
                              bool terrain) {
            t.cl->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
            t.cl->RSSetViewports(1, &vp);
            t.cl->RSSetScissorRects(1, &sc);
            t.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildShadowViewCB(renderer, viewMatrix, p.proj, frame_->wind);
            const auto& visibleBuckets = view.queue.VisibleBuckets();
            for (auto bucket : { SceneRenderQueue::BucketType::OpaqueSimple, SceneRenderQueue::BucketType::OpaqueComplex })
            {
                for (auto* obj : visibleBuckets[BucketIndex(bucket)])
                {
                    if (obj)
                    {
                        obj->RenderShadow(renderer, t.cl, viewMatrix, p.proj, viewCB, MapLod(obj, terrain));
                    }
                }
            }
        };
        draw(map.TopDsv(), map.ObjectsView(), p.topView, false);
        draw(map.BottomDsv(), map.ObjectsView(), p.bottomView, false);
        draw(map.TerrainDsv(), map.TerrainView(), p.topView, true);
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SkyOcclusionReduce(Renderer* renderer, RenderGraphPassContext ctx, const SkyOcclusionMap& map,
                                            std::uint32_t point, std::uint32_t pointFar, std::uint32_t pointRest)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSkyOcclusionReduce);
        renderer->EmitPoint(t.cl, point); // the depths readable, the near level -> UAV
        renderer->BindDescriptorHeaps(t.cl);
        const SkyOcclusionMap::Placement& p = map.Current();
        SkyOcclusionConstants c{};
        c.topViewProj = p.topView * p.proj;
        c.bottomViewProj = p.bottomView * p.proj;
        c.mapParams = SkyOcclusionMap::MapParams(p);
        c.heightParams = SkyOcclusionMap::HeightParams(p);
        c.sizes[2] = map.DepthSize();
        const auto writeCb = [&c](std::uint8_t* dest) { std::memcpy(dest, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, t.cl, map.ReduceMaterial(), static_cast<UINT>(sizeof(c)), writeCb,
                              { map.TopSrv(), map.BottomSrv(), map.TerrainSrv() }, { map.NearUav() }, {},
                              map.NearSize(), map.NearSize());
        renderer->EmitPoint(t.cl, pointFar); // the near level readable, the far one -> UAV
        RecordComputeDispatch(renderer, t.cl, map.ReduceFarMaterial(), static_cast<UINT>(sizeof(c)), writeCb,
                              { map.NearSrv() }, { map.FarUav() }, {},
                              map.FarSize(), map.FarSize());
        renderer->EmitPoint(t.cl, pointRest); // the far level at rest
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SkyVisFallback(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
                                        const SkyOcclusionMap& map, std::uint32_t point, std::uint32_t pointRest)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSkyVisFallback);
        renderer->EmitPoint(t.cl, point); // depth / GB1 / the levels readable, the target -> UAV
        renderer->BindDescriptorHeaps(t.cl);
        const auto& D = renderer->GetDeferredForFrame();
        const SceneRenderSettings& s = frame_->settings;
        const SkyOcclusionMap::Placement& p = map.Drawn();
        SkyOcclusionConstants c{};
        c.invView = camera.GetInvViewMatrix();
        c.invProj = camera.GetInvProjMatrix(); // jittered, as the depth it reads
        c.mapParams = SkyOcclusionMap::MapParams(p);
        c.heightParams = SkyOcclusionMap::HeightParams(p);
        // The RT trace's half resolution (Pass_SkyVis): the target and its consumers' bilateral upsample.
        c.sizes[0] = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
        c.sizes[1] = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);
        c.sizes[2] = map.DepthSize();
        const float reach = std::max(s.skyVisMaxDistance, 0.5f);
        c.traceParams = Math::float4(reach, std::clamp(s.skyVisFallbackOpacity, 0.0f, 1.0f),
                                     std::max(s.skyVisFallbackStart, 0.0f), kNormalLift);
        c.fadeParams = SkyOcclusionMap::FadeParams(p, camera.GetPosition(), reach, s.skyVisFallbackFade);
        RecordComputeDispatch(renderer, t.cl, map.TraceMaterial(), static_cast<UINT>(sizeof(c)),
                              [&c](std::uint8_t* dest) { std::memcpy(dest, &c, sizeof(c)); },
                              { D.depthSRV, D.gbSRV[1], map.NearSrv(), map.FarSrv() }, { D.skyVisUAV }, {},
                              c.sizes[0], c.sizes[1]);
        renderer->EmitPoint(t.cl, pointRest); // the target back at rest for lighting and compose
    }
    ctx.EndCL(t);
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// skyOcclusion.map: the world from above, reduced (the sky visibility's fallback).
void SceneRenderer::BuildSkyOcclusionMap(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Plan S's fallback without RT (SkyOcclusionMap): the world drawn from above -- the casters top-down and bottom-up,
    // the terrain top-down -- on a frame the camera moved a snap step or the caster set changed, then reduced into the
    // two levels Main_SkyVisFallback marches. Pass_CSM's shape: the depths' point, then the casters' own (a GPU-instanced
    // caster's instance buffer, which its RecordShadow asks for by name). Empty on every other frame.
    const size_t pSkyOccDraw = rg.AddPass2(RenderPass::Main_SkyOcclusionMap, { gb.pGiCompute },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            SkyOcclusionMap* map = frame_->skyOcclusion;
            if (!map || !map->DrawThisFrame()) { return {}; }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->TopDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.Use(map->BottomDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.Use(map->TerrainDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, &map->ObjectsView(), 1, /*indirect=*/false);
            PrepareOpaqueDrawStates(ctx, &map->TerrainView(), 1, /*indirect=*/false);
            map->MarkDrawRegistered();
            return [this, renderer, map, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSkyOcclusionMap);
                Pass_SkyOcclusionMap(renderer, c, *map, point);
            };
        });
    gb.pSkyOcclusion = rg.AddPass2(RenderPass::Main_SkyOcclusionReduce, { pSkyOccDraw },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            SkyOcclusionMap* map = frame_->skyOcclusion;
            if (!map || !map->DrawRegistered()) { return {}; }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->TopDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->BottomDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->TerrainDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->NearLevel(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            const std::uint32_t pointFar = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->NearLevel(), SkyOcclusionMap::kLevelRest);
            ctx.Use(map->FarLevel(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->FarLevel(), SkyOcclusionMap::kLevelRest);
            // Cross-frame state, committed in the builder: from here the levels hold this placement.
            map->MarkReduced();
            return [this, renderer, map, point, pointFar, pointRest](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSkyOcclusionReduce);
                Pass_SkyOcclusionReduce(renderer, c, *map, point, pointFar, pointRest);
            };
        });
}

// skyVis.trace: the RT sky visibility, or its fallback.
void SceneRenderer::BuildSkyVisibility(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // Interior lighting plan S: the RT sky visibility (UE DFAO's bent normal, traced on the TLAS at
    // half resolution; a second dispatch filters each frame's rays in space and accumulates them). On the DIRECT queue: lighting
    // waits on it, and its cost is measured before it is moved anywhere. The mtDep on Pass_BuildAS is
    // load-bearing as for RTTrace: the TLAS and the bindless table are undeclared reads, and the body
    // decides from FrameReady, which the BuildAS recording sets.
    if (!decisions_.skyVis || gb.pBuildAS == static_cast<size_t>(-1))
    {
        skyVisHistoryFrames_ = 0u; // off this frame: whatever the history holds is stale when it returns
        // ...and WITHOUT the trace, its fallback (skyVis.fallback): the same bent normal into the same target, marched
        // through the world seen from above (SkyOcclusionMap). The RT frame never comes here, so it does not move.
        if (!decisions_.skyVis && frame_->skyOcclusion)
        {
            gb.pSkyVis = rg.AddPass2(RenderPass::Main_SkyVisFallback, { gb.pGbufDone, gb.pSkyOcclusion },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    const auto& D = renderer->GetDeferredForFrame();
                    SkyOcclusionMap* map = frame_->skyOcclusion;
                    if (!map || !map->Valid() || !map->TraceMaterial() || D.skyVisUAV.ptr == 0 ||
                        D.skyVisSRV.ptr == 0 || D.gbSRV[1].ptr == 0 || D.depthSRV.ptr == 0)
                    {
                        return {};
                    }
                    decisions_.skyVisFallback = true;
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    // NON_PIXEL for depth/gb1, as GTAO and the RT trace leave them (D7).
                    ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    ctx.Use(map->NearLevel(), SkyOcclusionMap::kLevelRest);
                    ctx.Use(map->FarLevel(), SkyOcclusionMap::kLevelRest);
                    ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    ctx.NextPoint();
                    const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    return [this, renderer, map, point, pointRest](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassSkyVisFallback);
                        Pass_SkyVisFallback(renderer, c, *frame_->camera, *map, point, pointRest);
                    };
                });
        }
    }
    else
    {
        gb.pSkyVis = rg.AddPass2(RenderPass::Main_SkyVis, { gb.pGbufDone, gb.pBuildAS, gb.pHzb }, { gb.pBuildAS }, {},
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& D = renderer->GetDeferredForFrame();
                const auto& P = renderer->GetDeferredForPrevFrame();
                if (!resources_.GetSkyVisMaterial() || !resources_.GetSkyVisAccumulateMaterial() ||
                    !resources_.GetSkyVisFilterHistoryMaterial() || D.skyVisUAV.ptr == 0 ||
                    D.skyVisSRV.ptr == 0 || D.skyVisAccumUAV.ptr == 0 || D.skyVisAccumSRV.ptr == 0 ||
                    D.skyVisRawUAV.ptr == 0 || D.skyVisRawSRV.ptr == 0 ||
                    P.skyVisAccumSRV.ptr == 0 || D.skyVisCountUAV.ptr == 0 || P.skyVisCountSRV.ptr == 0 ||
                    D.gbSRV[1].ptr == 0 || D.gbSRV[3].ptr == 0 || D.depthSRV.ptr == 0)
                {
                    skyVisHistoryFrames_ = 0u;
                    return {};
                }
                decisions_.skyVisTraced = true;
                SkyVisChain chain{};
                chain.frameIndex = skyVisFrameCounter_++;
                // Cross-frame state, committed here in the serial Prepare (GTAO's rule).
                const uint32_t w = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
                const uint32_t h = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);
                if (w != skyVisHistoryWidth_ || h != skyVisHistoryHeight_)
                {
                    skyVisHistoryWidth_ = w;
                    skyVisHistoryHeight_ = h;
                    skyVisHistoryFrames_ = 0u; // the Deferred sets were recreated
                }
                chain.historyValid = skyVisHistoryFrames_ > 0u;
                skyVisHistoryFrames_ = std::min(skyVisHistoryFrames_ + 1u, 4u);

                ctx.NextPoint();
                chain.point = ctx.usePoint ? *ctx.usePoint : 0u;
                // NON_PIXEL for depth/gb1, as GTAO and RTTrace leave them (D7); the velocity as GTAO reads it.
                ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.gbVelocity.Get(), kSrvAll);
                ctx.Use(P.skyVisAccum.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // last frame's, at rest
                ctx.Use(P.skyVisCount.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // the counts likewise
                // The trace writes this frame's rays; the accumulate dispatch writes the accumulation, its counts and
                // the target lighting and compose read.
                ctx.Use(D.skyVisRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVisAccum.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVisCount.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                // Between the two: this frame's rays become readable (the gather reads its neighbours')...
                ctx.NextPoint();
                chain.pointFilter = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVisRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // ...after the accumulate dispatch the accumulation (next frame's history) and its counts rest, and the
                // A/B's filter-after-the-history reads the accumulation from here (`skyVis.filterFirst:0`)...
                ctx.NextPoint();
                chain.pointAccum = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVisAccum.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.skyVisCount.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // ...and the target goes back to its resting state for lighting and compose.
                ctx.NextPoint();
                chain.pointRestore = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, chain](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSkyVis);
                    Pass_SkyVis(renderer, c, *frame_->camera, chain);
                };
            });
    }
}
