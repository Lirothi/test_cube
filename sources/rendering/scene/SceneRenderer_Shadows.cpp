// R2 (docs/scene_renderer_refactor_plan.md): everything that renders depth from a light (or from above): shadows, VSM, the shore map.
//
// Moved out of SceneRenderer.cpp VERBATIM — same class, same methods, one subject per
// file. The include block is the one the original file carries; trimming it per TU is
// deliberately NOT part of this step, because an unused include is not a defect and a
// trimmed one is a second thing to review.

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
#include "rendering/meshes/LodSelect.h" // S3.6: render::EffectiveDrawLod (receiver LOD for casters)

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
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/VirtualShadowMap.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/core/RenderTargetKnobs.h" // R24: kCascadeAtlasBorder
#include "rendering/shadows/SdsmShadows.h" // S15: the partition buffer + the analyze record
#include "ocean/OceanRenderable.h" // caustics: flipbook SRV + water level + shared clock
#include "rendering/wind/WindState.h" // W3: fold WindState into the gbuffer per-view CB
#include "core/task/TaskSystem.h"
#include "text/TextManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/containers/inl_vector.h"

// R1 (docs/scene_renderer_refactor_plan.md): the helpers every pass body uses moved to an
// INTERNAL header, verbatim, so the bodies can be split across translation units. The
// using-directive keeps every call site spelled exactly as it was.
#include "rendering/scene/SceneRenderInternal.h"
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <string>
#include <string_view>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <initializer_list>
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include "core/logging/Log.h"
#include <optional>
using namespace scene_internal;

// ---- Pass_ShadowCull + the two VSM passes ----
namespace
{
// Local-light plan S10b: VSM's view list, by the layout's slot for each light (vsm::SpotView / PointFaceView /
// ClipmapView = the cull slot minus the cascades) -- the request and the render pass must agree, so both build it here.
// Every slot of the prefix (spots, faces, clipmap) is written, valid or not; past it, up to the last shadowed light's
// view. Returns the count: the request shader and the setup walk exactly these. Plan S9e: `views` holds
// the VSM's ViewCount (the capacity it was made for); a light past it -- the capacity grew this frame, VSM is re-created
// at the next ReconcileShadowMode -- has no view yet. `active` (when given): the views in use, the two runs of them
// (vsm::ActiveViews) -- what the scatter, the page bounds and the debug sample walk.
std::uint32_t BuildVsmViews(const SceneFrameData& frame, std::vector<vsm::ViewProjEntry>& views,
                            vsm::ActiveViews* active = nullptr)
{
    std::uint32_t count = vsm::kClipmapFirstView + vsm::kNumClipmapLevels;
    views.assign(frame.vsm ? frame.vsm->ViewCount() : 0u, vsm::ViewProjEntry{});
    const std::uint32_t viewSlots = static_cast<std::uint32_t>(views.size());
    // `face` = a point face's cube face (0..5), -1 for a spot or a clipmap level.
    const auto put = [&](std::uint32_t slot, const SceneView& v, bool active, float face)
    {
        if (slot >= viewSlots) { return; }
        views[slot].viewProj = (v.view * v.proj).m;
        const float valid = (active && v.frustum.IsValid()) ? 1.0f : 0.0f;
        // .w = the projection's x scale (plan S10e: the request's pixel-footprint mip; a spot's 1 / tan(outer), a face's 1).
        views[slot].params = DirectX::XMFLOAT4(valid, face, v.zFar, v.proj.m._11);
        // Plan S10e: the light's reach (SceneView::lightSphere, S9e) -- the request marks nothing for receivers past it
        // (when localMip.w says so: vsm.requestLightCull); plan S10d classifies distant lights by it.
        views[slot].cull = v.lightSphere.xf();
        // S10e: UE's moving bias, this light's; y = render::g_localShadowWindRange's verdict (Scene::PrepareViews, both modes).
        views[slot].mip = DirectX::XMFLOAT4(v.vsmMipBias, v.windRigid ? 1.0f : 0.0f, 0.0f, 0.0f);
        if (active) { count = std::max(count, slot + 1u); }
    };
    const size_t spotCount = std::min(frame.lightManager->GetShadowedSpotCount(), frame.spotShadowViews->size());
    for (size_t i = 0; i < std::max<size_t>(spotCount, LightManager::kVsmShadowedSpotLights) &&
                       i < frame.spotShadowViews->size(); ++i)
    {
        put(vsm::SpotView(static_cast<std::uint32_t>(i)), (*frame.spotShadowViews)[i], i < spotCount, -1.0f);
    }
    const size_t pointFaces = std::min(frame.lightManager->GetShadowedPointCount() * 6, frame.pointShadowViews->size());
    for (size_t i = 0; i < std::max<size_t>(pointFaces, 6u * LightManager::kVsmShadowedPointLights) &&
                       i < frame.pointShadowViews->size(); ++i)
    {
        put(vsm::PointFaceView(static_cast<std::uint32_t>(i)), (*frame.pointShadowViews)[i], i < pointFaces,
            static_cast<float>(i % 6u));
    }
    // Step 24d/24e: the directional clipmap levels -- the request shader picks the finest level containing each
    // receiver; the setup renders their pages through the cull's clipmap slots (rung0View = view + kNumCascades).
    if (frame.clipmapViews)
    {
        std::uint32_t level = 0;
        for (const SceneView& v : *frame.clipmapViews)
        {
            if (level < vsm::kNumClipmapLevels) { put(vsm::ClipmapView(level), v, true, -1.0f); }
            ++level;
        }
    }
    if (active)
    {
        // shadow.slotGap 0 (the A/B): one run up to the last view in use, the scatter's targets in order.
        const render::ActiveShadowSlots slots =
            render::ActiveShadowSlotsFor(static_cast<unsigned>(spotCount), static_cast<unsigned>(pointFaces));
        *active = vsm::ActiveViewsOf((render::g_shadowSlotGap ? slots : render::ActiveShadowSlots::UpTo(slots.End()))
                                         .ClampedTo(viewSlots + vsm::kNumCascades));
    }
    return count;
}
} // namespace

void SceneRenderer::Pass_ShadowCull(Renderer* renderer, RenderGraphPassContext ctx,
    const GpuScene::CullDecisions& dec)
{
    // Rung 0 / Step 4: GPU cull of shadow casters -> indirect draw args, consumed by the shadow
    // passes' ExecuteIndirect. pass-flow S7a: no gates — the builder decided this pass runs, and
    // `dec` carries both the decisions and the points GpuScene declared them under.
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassShadowCull);
        frame_->gpuScene->Cull().RecordCull(*frame_->gpuScene, renderer, t.cl, dec);
    }
    ctx.EndCL(t);
}

DirectX::XMFLOAT4 SceneRenderer::VsmWaterPlane(const SceneFrameData& frame)
{
    const bool water = frame.ocean && frame.mainView && !frame.mainView->transparentWater.empty();
    const bool sun = water && ocean::g_sunShadow;
    // L7: the lamps' shadows on the water read their VSM pages there too (ocean_lamps.hlsli).
    const bool lamps = water && ocean::g_lamps && ocean::g_lampShadows;
    return (sun || lamps) ? DirectX::XMFLOAT4(sun ? 1.0f : 0.0f, frame.ocean->GetRenderWaterLevel(), lamps ? 1.0f : 0.0f, 0.0f)
                          : DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 0.0f);
}

void SceneRenderer::Pass_VsmPageRequest(Renderer* renderer, RenderGraphPassContext ctx,
    const VirtualShadowMap::PageRequestPoints& pts)
{
    // Rung 2 / Step 19b: mark the virtual shadow pages the visible frame needs. Runs after the
    // GBuffer (needs camera depth); output is the request bitfield, consumed by Step 20 (unused
    // yet — so the pass is gated OFF by default, Ctrl+V to exercise/measure). LOCAL lights only:
    // the view slots are [spots | point-faces] (NO CSM cascades — directional stays on Pass_CSM
    // until Step 24). Per-view viewProj + a mip/refDist LOD param drive the request shader.
    // pass-flow S3c: no gates here — the AddPass2 builder decided this pass runs and declared.

    const auto& D = renderer->GetDeferredForFrame();
    const UINT rw = renderer->GetRenderWidth();
    const UINT rh = renderer->GetRenderHeight();

    vsm::PageRequestConstants cb{};
    const SceneView& mv = *frame_->mainView;
    cb.invView = mv.invView.m;
    cb.invProj = mv.invProj.m;
    cb.camPosWS = DirectX::XMFLOAT4(mv.position.x, mv.position.y, mv.position.z, 0.0f);
    cb.screen = DirectX::XMFLOAT4(static_cast<float>(rw), static_cast<float>(rh),
                                  rw ? 1.0f / rw : 0.0f, rh ? 1.0f / rh : 0.0f);
    cb.lodParams = DirectX::XMFLOAT4(vsm::LocalRefDist(), static_cast<float>(vsm::kMaxMipLevel), // S10e: dynamic res
                                     static_cast<float>(vsm::g_requestDownscale), 0.0f);
    // The sun's clipmap, UE's marking (vsm_page_request_cs.hlsl).
    cb.clipLod = DirectX::XMFLOAT4(vsm::g_clipmapFrameBias + vsm::g_dynamicLodBias, static_cast<float>(vsm::g_clipmapFirstLevel),
                                   vsm::g_pageDilation, vsm::g_pageDilation);
    if (frame_->dirLight)
    {
        const float3 sun = frame_->dirLight->GetDirection();
        cb.lightToward = DirectX::XMFLOAT4(-sun.x, -sun.y, -sun.z, std::sin(0.5f * vsm::g_smrtSourceAngleDeg * 3.14159265f / 180.0f));
    }
    cb.markFlags = DirectX::XMUINT4(vsm::g_cullBackfacingPixels ? 1u : 0u, static_cast<std::uint32_t>(vsm::g_markCoarsePages),
                                    static_cast<std::uint32_t>(std::max(vsm::kFirstCoarseLevel - vsm::g_clipmapFirstLevel, 0)),
                                    static_cast<std::uint32_t>(std::max(vsm::kLastCoarseLevel - vsm::g_clipmapFirstLevel, 0)));
    cb.localMip = vsm::LocalMipParams(mv.invProj.m, static_cast<float>(rw), static_cast<float>(rh)); // S10e: UE's mip
    cb.localMip.w = vsm::g_requestLightCull ? 1.0f : 0.0f; // S10e: test the receiver against the light's sphere

    // The page-table view indexing (plan S10b: vsm::SpotView / PointFaceView / ClipmapView, the cull layout minus its
    // cascades). Cascades are intentionally excluded (Step 19b local scope).
    std::vector<vsm::ViewProjEntry> views;
    vsm::ActiveViews active;
    cb.numViews = BuildVsmViews(*frame_, views, &active);
    // Plan S9e: the request walks the shadowed lights (BuildVsmViews made their views valid), as many as have a view.
    cb.spotLights = static_cast<std::uint32_t>(std::min(frame_->lightManager->GetShadowedSpotCount(),
                                                        frame_->spotShadowViews->size()));
    cb.pointLights = static_cast<std::uint32_t>(std::min(frame_->lightManager->GetShadowedPointCount(),
                                                         frame_->pointShadowViews->size() / 6u));
    cb.pointExtraView = vsm::PointFaceView(6u * render::kShadowViewVsmPoints);
    cb.waterPlane = VsmWaterPlane(*frame_); // the water samples the clipmap on its surface (OceanSunShadow)

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassVsmPageRequest);
        // The base point moves camera depth to SRV (the G-buffer leaves it in DEPTH_WRITE) and
        // the request buffer to UAV, in one marker.
        renderer->EmitPoint(t.cl, pts.base);
        frame_->vsm->RecordPageRequest(renderer, t.cl, cb, views.data(), cb.numViews, pts, D.depthSRV, D.gbSRV[1], D.gbAuxSRV, rw, rh, frame_->gpuScene);
        // Step 20: allocate physical pages for the just-marked requests (same CL — request buffer
        // stays UAV between them). Add-dormant: nothing samples/renders the pages yet.
        // The page bounds and the debug sample over the views in use (shadow.slotGap 0, the A/B: every view, as before).
        frame_->vsm->RecordPageAllocate(renderer, t.cl, pts, frame_->clipmapSquares,
                                        render::g_shadowSlotGap ? active : vsm::ActiveViews{});
    }
    ctx.EndCL(t);
}

// Plan S10d: which lights are distant this frame and which of them the round robin redraws -- from the view list both
// VSM passes walk, once a frame, in the page-render pass's builder before PrepareRenderPass.
void SceneRenderer::PlanVsmDistantLights(Renderer* renderer)
{
    if (!frame_ || !frame_->vsm || !frame_->mainView || !renderer) { return; }
    std::vector<vsm::ViewProjEntry> views;
    const std::uint32_t count = BuildVsmViews(*frame_, views);
    const SceneView& mv = *frame_->mainView;
    const DirectX::XMFLOAT3 camPos(mv.position.x, mv.position.y, mv.position.z);
    const DirectX::XMFLOAT3 camForward(mv.invView.m._31, mv.invView.m._32, mv.invView.m._33); // the request's depth axis
    const float pixelRadiusPerDepth = vsm::PixelRadiusPerDepth(mv.invProj.m, static_cast<float>(renderer->GetRenderWidth()),
                                                                static_cast<float>(renderer->GetRenderHeight()));
    frame_->vsm->PlanDistantLights(views.data(), count, camPos, camForward, pixelRadiusPerDepth,
                                   renderer->GetTotalFrameNumber());
}

void SceneRenderer::Pass_VsmPageRender(Renderer* renderer, RenderGraphPassContext ctx,
    const VirtualShadowMap::PageRenderDecisions& dec)
{
    // Rung 2 / Step 22: render casters into the resident VSM pages. Builds the LOCAL shadow views
    // (spots then point faces — same slot layout as Pass_VsmPageRequest), then RecordPageRender
    // does the GPU per-page setup + per-page ExecuteIndirect into the pool (DEPTH_WRITE via graph).
    // pass-flow S3: no gates here — the AddPass2 builder decided this pass runs, made the
    // declarations, and captured `dec`; a second decision here could only disagree.

    // Step 24e: clipmap views sit at vsm::ClipmapView(level) so the setup builds their per-page projection from
    // gViewProj[view]; every view renders its casters via its Rung-0 cull slot (rung0View = view + kNumCascades).
    // Plan S10b: the same list the request pass built (BuildVsmViews).
    std::vector<vsm::ViewProjEntry> views;
    vsm::ActiveViews active;
    const std::uint32_t slot = BuildVsmViews(*frame_, views, &active);

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassVsmPageRender);
        frame_->vsm->RecordPageRender(renderer, t.cl, frame_->gpuScene, views.data(), slot,
            frame_->wind, dec, active);
    }
    ctx.EndCL(t);
}

// ---- IndirectShadowDrawsActive ----
bool SceneRenderer::IndirectShadowDrawsActive() const
{
    return render::g_indirectShadowsEnabled && frame_ && frame_->gpuScene &&
           frame_->gpuScene->Draws().IndirectDrawReady(*frame_->gpuScene);
}

ID3D12Resource* SceneRenderer::LocalShadowPoolResource() const
{
    return (frame_ && frame_->localShadowCache) ? frame_->localShadowCache->Pool() : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE SceneRenderer::LocalShadowPoolSrv(D3D12_CPU_DESCRIPTOR_HANDLE fallback) const
{
    if (!LocalShadowPoolResource()) { return fallback; }
    const D3D12_CPU_DESCRIPTOR_HANDLE srv = frame_->localShadowCache->PoolSrv();
    return srv.ptr != 0 ? srv : fallback;
}

// ---- Pass_ShoreDepth ----
void SceneRenderer::Pass_ShoreDepth(Renderer* renderer, RenderGraphPassContext ctx,
    const SceneView* view, const ShoreDepthPoints& pts)
{
    // pass-flow S6: no gates and no flag reads here. The builder decided drawDepth/buildSdf from
    // the SAME OceanSimulation flags this body used to re-read, validated every target and DSV it
    // declared for, and already committed MarkShoreSdfBuilt.
    OceanSimulation* oceanSimulation = frame_->oceanSimulation;

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassShoreDepth);

        auto renderCascade = [&](const SceneView& cascadeView,
                                 ID3D12Resource* target,
                                 D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                 std::uint32_t pointWrite,
                                 std::uint32_t pointRead)
        {
            renderer->EmitPoint(t.cl, pointWrite);
            t.cl->OMSetRenderTargets(0, nullptr, FALSE, &dsv);

            const auto desc = target->GetDesc();
            const float width = static_cast<float>(desc.Width);
            const float height = static_cast<float>(desc.Height);
            D3D12_VIEWPORT vp{ 0.0f, 0.0f, width, height, 0.0f, 1.0f };
            D3D12_RECT sc{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
            t.cl->RSSetViewports(1, &vp);
            t.cl->RSSetScissorRects(1, &sc);

            t.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

            const D3D12_GPU_VIRTUAL_ADDRESS viewCB =
                BuildShadowViewCB(renderer, cascadeView.view, cascadeView.proj, frame_->wind);

            const auto& visibleBuckets = cascadeView.queue.VisibleBuckets();
            for (auto bucket : { SceneRenderQueue::BucketType::OpaqueSimple,
                                 SceneRenderQueue::BucketType::OpaqueComplex })
            {
                for (auto* obj : visibleBuckets[BucketIndex(bucket)])
                {
                    if (obj)
                    {
                        obj->RenderShadow(renderer, t.cl, cascadeView.view, cascadeView.proj, viewCB);
                    }
                }
            }

            renderer->EmitPoint(t.cl, pointRead);
        };

        if (pts.drawDepth)
        {
            renderCascade(*view, oceanSimulation->GetShoreDepthResource(),
                oceanSimulation->GetShoreDepthDsv(), pts.depthWrite, pts.depthRead);
        }

        // The SDF's source is the same top-down terrain render, just covering the whole level.
        // Once per load: rasterize it, then jump-flood it into a distance field.
        if (pts.buildSdf)
        {
            renderCascade(oceanSimulation->GetShoreSdfView(),
                oceanSimulation->GetShoreSdfSourceResource(),
                oceanSimulation->GetShoreSdfSourceDsv(), pts.sdfWrite, pts.sdfRead);
            // The flood's own transitions stay named (a legal mixed pass): its two UAV requests
            // were already covered by the point the marker above emitted, and its closing
            // `sdf -> shader-readable` matches the point the builder declared after them.
            oceanSimulation->BuildShoreSdf(renderer, t.cl);
        }
    }

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// ---- Pass_CSM + Pass_SpotShadows + Pass_PointShadows ----
namespace
{
    // S3.6: UE's rule for the CPU shadow paths. A caster draws at the LOD its RECEIVER draws -- the
    // one the CAMERA picked (UE: FProjectedShadowInfo::CalcAndUpdateLODToRender starts from
    // CurrentView.PrimitivesLODMask, and CurrentView is a camera view). These loops used to pass the
    // CASCADE INDEX as the LOD, which is the mismatch the whole contract exists to remove: a caster
    // FINER than its receiver puts the coarse receiver inside the finer caster's hull and it fails
    // its own depth test (the "black squares" family).
    //
    // Recomputed from the camera rather than read off the object, exactly like
    // GpuScene::RefreshCasterLods: a stored per-object LOD is stale for anything the camera did
    // not select this frame, and these loops iterate the SHADOW view's visible set, not the camera's.
    UINT ReceiverCasterLod(const RenderableObjectBase* obj, const Math::float3& cameraPos)
    {
        const RenderableObject* ro = obj ? obj->As<RenderableObject>() : nullptr;
        const Mesh* mesh = ro ? ro->GetMesh() : nullptr;
        if (!mesh) { return 0u; }
        return mesh->ClampExplicitLod(
            static_cast<UINT>(render::EffectiveDrawLod(ro->ComputeReceiverLodTier(cameraPos))));
    }
} // namespace

namespace
{
// S6: the four numbers a cascade's depth pass needs. Mirrors UE's UpdateShaderDepthBias:
//   ShaderDepthBias      = max(DepthBias, 0)                       (DepthBias itself already clamped)
//   ShaderSlopeDepthBias = max(DepthBias * SlopeScaleDepthBias, 0)
//   ShaderMaxSlopeDepthBias = r.Shadow.ShadowMaxSlopeScaleDepthBias
// including their `DepthBias = min(DepthBias, .1f)` clamp, whose comment reads: prevent a large
// depth bias due to low resolution from causing near plane clipping (ShadowRendering.cpp:1905).
struct CascadeDepthBias { float constBias, slopeBias, maxSlope, clampNear; };

// UpdateShaderDepthBias, transcribed. `depthBiasNDC` already carries UE's whole expression
// (CSMDepthBias / zRange * worldTexel -- see depthBiasInTexels), so it is fed RAW: no compatibility
// factor, because there is no longer a second arrangement to stay compatible with.
//   ShaderDepthBias      = max(DepthBias, 0)
//   ShaderSlopeDepthBias = max(DepthBias * SlopeScaleDepthBias, 0)
//   ShaderMaxSlopeDepthBias = r.Shadow.ShadowMaxSlopeScaleDepthBias
// plus their clamp (ShadowRendering.cpp:1905, "prevent a large depth bias due to low resolution
// from causing near plane clipping").
CascadeDepthBias ComputeCascadeDepthBias(const CascadeShadowConfig& cfg, float depthBiasNDC)
{
    const float b = std::max(0.0f, std::min(depthBiasNDC, 0.1f));
    return CascadeDepthBias{ b, std::max(0.0f, b * cfg.slopeScale), cfg.maxSlope,
                             cfg.pancakeCasters ? 1.0f : 0.0f };
}
} // namespace

void SceneRenderer::Pass_CSM(Renderer* renderer, RenderGraphPassContext ctx,
    const std::array<SceneView, kCascades>& cascadeViews,
    std::uint32_t atlasPoint, bool indirect)
{
    // Step 24f-2: only reached in Legacy mode — the graph omits the Main_CSM pass in VSM mode
    // (directional then comes from the clipmap), so no VSM gate is needed here.
    auto d = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(d.cl, ctx.pass);
    {
        GPU_SCOPE(d.cl, ProfilerScopes::kPassCSM);
        renderer->EmitPoint(d.cl, atlasPoint);
        renderer->BindShadowTarget(d.cl, 0, /*clear=*/true);
    }
    renderer->EndThreadCommandList(d, ctx.batchIndex);

#if TASKSYSTEM_ENABLE_PARALLEL_EXECUTION
    const RenderPass passName = ctx.pass;
    // Step 6: GPU-driven indirect shadow submission (toggle, default off). The cull already ran
    // in Pass_ShadowCull; here each cascade issues ExecuteIndirect instead of the CPU loop.
    GpuScene* gpuScene = frame_->gpuScene;
    // pass-flow S7c: `indirect` is the BUILDER's decision, passed in — the registration walk and
    // this draw walk have to agree about which objects go through the indirect path.
    const vfx::WindState* wind = frame_->wind; // W5: shadow casters sway with the gbuffer's params
    // Barrier plan step 5: carry the pass's transition log onto the fan-out workers, so the
    // comparator observes what they record. Captured HERE, on the pass thread, where the log is
    // installed; without it these passes look silent because they are unobserved, not correct.
    Renderer::TransitionLog* const cmpLog = Renderer::CurrentThreadTransitionLog();
    // Step 7: the compiled barriers travel with the log — a fan-out worker must emit its
    // pass's barriers too, or the flip loses exactly the passes that record in parallel.
    Renderer::CompiledBarriers* const cmpBarriers = Renderer::CurrentThreadCompiledBarriers();
    // S3.6: captured by value — the lambda has no `this`, and every caster in it needs the camera
    // position to resolve its RECEIVER's LOD.
    const Math::float3 csmCamPos = frame_->camera ? frame_->camera->GetPosition()
                                                  : Math::float3(0.0f, 0.0f, 0.0f);
    // S6: same reason -- copies, because the workers have no `this`. The per-cascade NDC bias is
    // the cascade's NDC bias, the only place a directional shadow is biased at all now.
    const CascadeShadowConfig csmCfg = frame_->cascadeConfig ? *frame_->cascadeConfig
                                                             : CascadeShadowConfig{};
    std::array<float, kCascades> csmDepthBiasNDC{};
    std::copy(std::begin(frame_->cascades.depthBiasNDC), std::end(frame_->cascades.depthBiasNDC),
              csmDepthBiasNDC.begin());
    // S11: the per-cascade view-cone scissor, copied for the workers like the biases. Passed as
    // null while the optimisation is off, so BindShadowTarget keeps its full-tile rect and the A/B
    // is one flag inside one binary.
    const bool csmUseScissor = csmCfg.scissorOptim;
    std::array<D3D12_RECT, kCascades> csmScissor{};
    for (std::size_t c = 0; c < kCascades; ++c)
    {
        const auto& r = frame_->cascades.scissor[c];
        csmScissor[c] = D3D12_RECT{ r.x0, r.y0, r.x1, r.y1 };
    }
    auto renderCascade = [renderer, &cascadeViews, batchIndex = ctx.batchIndex, passName, gpuScene, indirect, wind, cmpLog, cmpBarriers, csmCamPos, &csmCfg, &csmDepthBiasNDC, csmUseScissor, &csmScissor](std::size_t cascadeIndex)
    {
        Renderer::TransitionLogScope cmpScope(cmpLog);
        Renderer::CompiledBarrierScope cmpBarrierScope(cmpBarriers);
        if (cascadeIndex >= cascadeViews.size())
        {
            return;
        }

        CPU_SCOPE(ProfilerScopes::kCSMPerCascade);
        const SceneView& view = cascadeViews[cascadeIndex];
        const auto& visibleBuckets = view.queue.VisibleBuckets();
        const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
        const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];
        if (opaqueSimple.empty() && opaqueComplex.empty())
        {
            return;
        }

        const CascadeDepthBias cb = ComputeCascadeDepthBias(csmCfg, csmDepthBiasNDC[cascadeIndex]);
        const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildShadowViewCB(renderer, view.view, view.proj, wind,
                                                                   cb.constBias, cb.slopeBias,
                                                                   cb.maxSlope, cb.clampNear);

        auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(t.cl, passName);
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kPassCSM);
            renderer->BindShadowTarget(t.cl, static_cast<int>(cascadeIndex), /*clear=*/false,
                                       csmUseScissor ? &csmScissor[cascadeIndex] : nullptr);

            if (indirect)
            {
                // Cascade i -> shadow-view slot i (the frustum/args layout). Uses base-LOD
                // geometry (the cull's args carry the base index count).
                gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, static_cast<std::uint32_t>(cascadeIndex), viewCB);
                // GPU-instanced casters: when the GI folding path is active (Ctrl+G, default on) they
                // cast via the indirect cull/scatter like everything else, so skip them here. Otherwise
                // (flag off, over the group cap, or scatter PSO failure) draw them through their own
                // instanced shadow path so they still cast — IsGiFoldedActive encodes exactly that.
                // GI casters register LOD0 geometry only (their mega rows past lod 0 are empty),
                // so LOD0 is both the receiver's and the only valid choice -- NOT the cascade index.
                const UINT giLod = 0u;
                for (auto* obj : opaqueSimple)  { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, giLod); }
                for (auto* obj : opaqueComplex) { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, giLod); }
            }
            else
            {
                // S3.6: per-object receiver LOD (see ReceiverCasterLod). Was the cascade index.
                // S1: the cascade's cull volume (S14 accurate frustum) rides along so a chunked
                // caster draws only the chunks that volume keeps -- the CPU twin of the GPU path's
                // per-chunk cull.
                const Math::float3& camPos = csmCamPos;
                for (auto* obj : opaqueSimple)
                {
                    if (obj)
                    {
                        obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                            ReceiverCasterLod(obj, camPos), /*chunkCameraLods=*/true, &view.frustum);
                    }
                }

                for (auto* obj : opaqueComplex)
                {
                    if (obj)
                    {
                        obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                            ReceiverCasterLod(obj, camPos), /*chunkCameraLods=*/true, &view.frustum);
                    }
                }
            }
        }

        // localOrder: the clear list (recorded above) is 0; cascades follow in
        // index order so the atlas clear always precedes every cascade's draws.
        renderer->EndThreadCommandList(t, batchIndex, static_cast<uint32_t>(cascadeIndex) + 1u);
    };

    // By reference: DispatchWait returns only when every job has, and the lambda's captures copied into a
    // std::function were a heap allocation per dispatch (past its 48 B small buffer).
    TaskSystem::Get().DispatchWait(cascadeViews.size(), [&renderCascade](std::size_t i) { renderCascade(i); }, 1);
#else
    for (size_t idx = 0; idx < cascadeViews.size(); ++idx)
    {
        CPU_SCOPE(ProfilerScopes::kCSMPerCascade);
        const SceneView& view = cascadeViews[idx];
        const auto& visibleBuckets = view.queue.VisibleBuckets();
        const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
        const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];
        if (opaqueSimple.empty() && opaqueComplex.empty())
        {
            continue;
        }

        const CascadeDepthBias cb = ComputeCascadeDepthBias(frame_->cascadeConfig
                                                               ? *frame_->cascadeConfig
                                                               : CascadeShadowConfig{},
                                                           frame_->cascades.depthBiasNDC[idx]);
        const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildShadowViewCB(renderer, view.view, view.proj, frame_->wind,
                                                                   cb.constBias, cb.slopeBias,
                                                                   cb.maxSlope, cb.clampNear);

        auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(t.cl, ctx.pass);
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kPassCSM);
            // S11: same view-cone scissor as the parallel path.
            const auto& sr = frame_->cascades.scissor[idx];
            const D3D12_RECT scRect{ sr.x0, sr.y0, sr.x1, sr.y1 };
            const bool useSc = frame_->cascadeConfig && frame_->cascadeConfig->scissorOptim;
            renderer->BindShadowTarget(t.cl, static_cast<int>(idx), /*clear=*/false,
                                       useSc ? &scRect : nullptr);

            // S3.6: per-object receiver LOD (see ReceiverCasterLod). Was the cascade index.
            const Math::float3 camPos = frame_->camera ? frame_->camera->GetPosition()
                                                       : Math::float3(0.0f, 0.0f, 0.0f);
            for (auto* obj : opaqueSimple)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                            ReceiverCasterLod(obj, camPos), /*chunkCameraLods=*/true, &view.frustum); // S1
                }
            }

            for (auto* obj : opaqueComplex)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                            ReceiverCasterLod(obj, camPos), /*chunkCameraLods=*/true, &view.frustum); // S1
                }
            }
        }

        // Matches the parallel path: clear list is 0, cascades follow in order.
        renderer->EndThreadCommandList(t, ctx.batchIndex, static_cast<uint32_t>(idx) + 1u);
    }
#endif
}

// ---- S15 (SDSM): analyze, cull, draw --------------------------------------------------------
void SceneRenderer::Pass_SdsmAnalyze(Renderer* renderer, RenderGraphPassContext ctx,
    const SdsmShadows::AnalyzeDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSdsmAnalyze);
        if (frame_->sdsm) { frame_->sdsm->RecordAnalyze(renderer, t.cl, dec); }
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SdsmCull(Renderer* renderer, RenderGraphPassContext ctx,
    const GpuScene::DirectionalCullDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassShadowCull);
        if (frame_->gpuScene) { frame_->gpuScene->Cull().RecordDirectionalCull(*frame_->gpuScene, renderer, t.cl, dec); }
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SdsmMoments(Renderer* renderer, RenderGraphPassContext ctx,
    const SdsmShadows::MomentsDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSdsmMoments);
        if (frame_->sdsm) { frame_->sdsm->RecordMoments(renderer, t.cl, dec); }
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SdsmCullPost(Renderer* renderer, RenderGraphPassContext ctx,
    const GpuScene::CullPostDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassShadowCullPost);
        if (frame_->gpuScene && frame_->sdsm)
        {
            frame_->gpuScene->Cull().RecordSdsmCullPost(*frame_->gpuScene, renderer, t.cl, dec, frame_->sdsm->CullCbAddress());
        }
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SdsmShadow(Renderer* renderer, RenderGraphPassContext ctx,
    std::uint32_t atlasPoint, bool passB)
{
    GpuScene* gpuScene = frame_->gpuScene;
    SdsmShadows* sdsm = frame_->sdsm;
    // NO EARLY RETURN before the point below: this pass declared the atlas DEPTH_WRITE, and a
    // body that skips its own marker leaves that transition unrecorded while the compile believes
    // it happened. The builder already gated on both pointers, so this is belt and braces -- but
    // it is the belt the comparator checks.

    // ONE list for all four partitions, unlike Pass_CSM's fan-out. The per-cascade workers exist
    // there because the CPU tail (RenderShadow per object) is the expensive half; here every draw
    // is an ExecuteIndirect whose instance count the GPU decided, so the recording is four binds
    // and a handful of indirect calls -- nothing to spread over threads.
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSdsmShadow);
        renderer->EmitPoint(t.cl, atlasPoint);
        // S20: only the partitions that RENDER this frame; a cached one keeps its tile as it is,
        // and the analyze already gave its cull rows nothing to draw. ~0 with the cache off.
        const std::uint32_t renderMask = sdsm ? sdsm->FrameParams().updateMask : ~0u;
        // Pass A clears what it renders, exactly as Pass_CSM clears the whole atlas: the S5 gutter
        // has to keep the clear value (1.0 = lit) or a filter tap that lands in it reads a stale
        // shadow. Every tile re-rendered = the whole-atlas clear, as before. Pass B draws into the
        // SAME tiles and must not clear them.
        if (!passB) { renderer->ClearShadowTiles(t.cl, renderMask); }

        const std::uint32_t partitions = (gpuScene && sdsm)
            ? std::min<std::uint32_t>(sdsm->FrameParams().partitions, render::sdsm::kMaxPartitions)
            : 0u;
        for (std::uint32_t p = 0; p < partitions; ++p)
        {
            if (((renderMask >> p) & 1u) == 0u) { continue; }
            // Partition p -> atlas tile p -> args row p: the same identity a cascade index carries,
            // which is what lets the whole indirect path stay unchanged.
            renderer->BindShadowTarget(t.cl, static_cast<int>(p), /*clear=*/false);
            // No scissor (S11): the partition box IS the tight rect, so there is nothing left for a
            // view-cone scissor to cut -- and a rect computed from a CPU cascade would be wrong here.
            //
            // The projection and the bias come from the block the ANALYSIS wrote, bound by address
            // as an ordinary root CBV. Pass B uses the same block: a different bias between the two
            // halves of one tile would seam the shadow down the middle.
            gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, p, sdsm->ViewCbAddress(p), passB);
            // tessy.sdsm: the records Main_SdsmCull's cluster cull took out of row p, as the partition's meshlets (pass A
            // only: pass B's rows are the post cull's, classic).
            if (!passB) { gpuScene->Atlas().RecordTessySunDraw(*gpuScene, renderer, t.cl, p, sdsm->ViewCbAddress(p)); }
        }
    }
    ctx.EndCL(t);
}

const Profiler::ScopeNameKey kShadows1 = Profiler::RegisterTraceLiteral(L"SpotShadows1");
const Profiler::ScopeNameKey kShadows2 = Profiler::RegisterTraceLiteral(L"SpotShadows2");
// ---- Occlusion plan S5b: the cascades' light-space two-pass HZB cull ----
// Pass A is Pass_CSM as before. Then: the tile pyramids from the atlas (this), the deferred
// casters retested against them (Pass_ShadowCullPost), and pass B into the same tiles
// (Pass_CSMPost). Every point the builder declared is emitted whatever the data says.
void SceneRenderer::Pass_CsmHzb(Renderer* renderer, RenderGraphPassContext ctx, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassCsmHzb);
        const auto& D = renderer->GetDeferredForFrame();
        // The atlas readable, the pyramids writable.
        renderer->EmitPoint(t.cl, point);
        if (frame_->gpuScene)
        {
            const UINT tile = D.shadowRes / 2u;
            frame_->gpuScene->Cull().CascadeHzbRef().RecordBuild(renderer, t.cl, D.shadowSRV, tile, render::kCascadeAtlasBorder);
        }
        // ...and the pyramids readable for the post cull and next frame's main cull.
        renderer->EmitPoint(t.cl, point + 1u);
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_ShadowCullPost(Renderer* renderer, RenderGraphPassContext ctx,
    const GpuScene::CullPostDecisions& dec)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassShadowCullPost);
        if (frame_->gpuScene) { frame_->gpuScene->Cull().RecordCullPost(*frame_->gpuScene, renderer, t.cl, dec); }
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_CSMPost(Renderer* renderer, RenderGraphPassContext ctx,
    const std::array<SceneView, kCascades>& cascadeViews, std::uint32_t atlasPoint)
{
    // One list for all four cascades: pass B is the bad guesses of the main cull, a handful of
    // casters on a settled frame, so there is nothing to fan out.
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassCSMPost);
        renderer->EmitPoint(t.cl, atlasPoint);
        GpuScene* gpuScene = frame_->gpuScene;
        const CascadeShadowConfig csmCfg = frame_->cascadeConfig ? *frame_->cascadeConfig : CascadeShadowConfig{};
        for (std::size_t c = 0; c < cascadeViews.size(); ++c)
        {
            const SceneView& view = cascadeViews[c];
            if (!view.frustum.IsValid()) { continue; }
            // The same bias and scissor as pass A: pass B draws into the same tile with the
            // same projection, and a different bias would seam the two halves of one shadow.
            const CascadeDepthBias cb = ComputeCascadeDepthBias(csmCfg, frame_->cascades.depthBiasNDC[c]);
            const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildShadowViewCB(renderer, view.view, view.proj, frame_->wind,
                                                                       cb.constBias, cb.slopeBias, cb.maxSlope, cb.clampNear);
            const auto& sr = frame_->cascades.scissor[c];
            const D3D12_RECT scRect{ sr.x0, sr.y0, sr.x1, sr.y1 };
            renderer->BindShadowTarget(t.cl, static_cast<int>(c), /*clear=*/false,
                                       csmCfg.scissorOptim ? &scRect : nullptr);
            if (gpuScene)
            {
                gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, static_cast<std::uint32_t>(c), viewCB, /*passB=*/true);
            }
        }
    }
    ctx.EndCL(t);
}

namespace
{
// Local-light plan S7: a view copies its statics from the cache pool when the pass was told the cache is usable this
// frame and the view hit, or missed and the cache pass filled it.
bool LocalViewCached(const SceneView& view, const render::LocalShadowCache* cache, bool cached)
{
    return cached && cache && view.cachePage >= 0 &&
           (view.cacheMode == 1 || (view.cacheMode == 2 && cache->FillsRan()));
}

// The cache pool's table, read by every view's copy of its statics: the same for every view, so a pass stages it ONCE
// at its head, before the fan-out (staged per view, 1024 spots + 512 points in shadow.mode 0 filled the 4096-a-frame
// ring: an overflow in 'PointShadows', 2026-12-02). Null without a usable cache -- no view copies then.
D3D12_GPU_DESCRIPTOR_HANDLE StageLocalCachePoolTable(Renderer* renderer, const render::LocalShadowCache* cache, bool cached)
{
    if (!cached || !cache || !cache->Pool() || cache->PoolSrv().ptr == 0) { return D3D12_GPU_DESCRIPTOR_HANDLE{}; }
    return renderer->StageSrvUavTable({ cache->PoolSrv() }).gpu;
}

// S7: the view's rectangle as the target, then its depth before the movable casters -- the cached statics copied in
// (UE CopyCachedShadowMap) or a clear to far. `poolTable`: the pass's StageLocalCachePoolTable.
void PrepareLocalShadowTarget(Renderer* renderer, ID3D12GraphicsCommandList* cl, render::LocalShadowCache* cache,
                              D3D12_GPU_DESCRIPTOR_HANDLE poolTable, const SceneView& view, bool pointPool, UINT res,
                              bool copyStatics)
{
    renderer->BindLocalShadowTarget(cl, pointPool, view.shadowPage, view.shadowX, view.shadowY, res,
                                    /*clearDepth=*/!copyStatics);
    if (!copyStatics) { return; }
    Material* mat = cache->CopyMaterial(nullptr); // built by the pass's builder (main thread); never created here
    if (!mat || poolTable.ptr == 0) { return; }
    struct CopyCB { std::int32_t dx, dy; std::uint32_t page, pad; };
    const CopyCB c{ static_cast<std::int32_t>(view.cacheX) - static_cast<std::int32_t>(view.shadowX),
                    static_cast<std::int32_t>(view.cacheY) - static_cast<std::int32_t>(view.shadowY),
                    static_cast<std::uint32_t>(view.cachePage), 0u };
    auto cb = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CopyCB)), render::kConstantBufferAlignment);
    if (!cb.cpu) { return; }
    std::memcpy(cb.cpu, &c, sizeof(c));
    auto h = renderer->GetRenderContextPool()->Acquire();
    RenderContext& rc = h.ref();
    rc.cbv[0] = cb.gpu;
    rc.srvTable[0] = poolTable;
    mat->Bind(cl, rc, false);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3u, 1u, 0u, 0u);
}
} // namespace

void SceneRenderer::Pass_LocalShadowCache(Renderer* renderer, RenderGraphPassContext ctx, size_t spotCount,
    size_t faceCount, std::uint32_t fillPoint, std::uint32_t readPoint)
{
    // Local-light plan S7: every miss's STATIC casters (the cull's split rows) into its square of the pool, cleared
    // first -- UE SDCM_StaticPrimitivesOnly. One list: the pool is one resource, and the spot / point lists that copy
    // from it record in parallel after this one is submitted.
    render::LocalShadowCache* cache = frame_->localShadowCache;
    GpuScene* gpuScene = frame_->gpuScene;
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassLocalShadowCache);
        renderer->EmitPoint(t.cl, fillPoint);
        if (cache && gpuScene)
        {
            const auto& D = renderer->GetDeferredForFrame();
            const auto fill = [&](const SceneView& view, std::uint32_t slot, D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool linear)
            {
                render::LocalShadowCache::Rect r{};
                r.page = view.cachePage;
                r.x = view.cacheX;
                r.y = view.cacheY;
                r.size = view.shadowRes;
                cache->BindTarget(t.cl, r, /*clear=*/true);
                gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, slot, viewCB, /*passB=*/false, /*staticRows=*/true,
                                                     linear);
            };
            const bool spotLinear = render::SpotShadowLinearDepth();   // plan S4: the spot pass's own encoding
            const bool pointLinear = render::PointShadowLinearDepth(); // ...and the point pass's
            // render::g_localShadowWindRange: a light past it caches its swaying casters too -- rigid (no wind state).
            const auto viewWind = [this](const SceneView& view) { return view.windRigid ? nullptr : frame_->wind; };
            for (size_t i = 0; i < spotCount; ++i)
            {
                const SceneView& view = (*frame_->spotShadowViews)[i];
                if (view.cacheMode != 2 || view.cachePage < 0) { continue; }
                const UINT res = ShadowViewRes(view, D.spotShadowRes);
                fill(view, render::ShadowViewSpotSlot(static_cast<unsigned>(i)),
                     BuildSpotShadowViewCB(renderer, view, viewWind(view), res, spotLinear), spotLinear); // the spot pass's bias
            }
            for (size_t i = 0; i < faceCount; ++i)
            {
                const SceneView& view = (*frame_->pointShadowViews)[i];
                if (view.cacheMode != 2 || view.cachePage < 0) { continue; }
                fill(view, render::ShadowViewPointFaceSlot(static_cast<unsigned>(i)),
                     BuildPointShadowViewCB(renderer, view, viewWind(view), pointLinear), pointLinear);
            }
        }
        renderer->EmitPoint(t.cl, readPoint);
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_SpotShadows(Renderer* renderer, RenderGraphPassContext ctx,
    const std::vector<SceneView>& spotViews,
    size_t viewCount, std::uint32_t atlasPoint, bool indirect, bool cached)
{
    // pass-flow S6: the VSM-mode skip (Step 24c: in VSM mode the spot atlas is a 1x1 placeholder
    // and local shadows come from the VSM pool) and the light-count clamp are the BUILDER's — it
    // declares nothing on the frames this pass has no work, instead of the two sides agreeing by
    // discipline.
    const auto& D = renderer->GetDeferredForFrame();
    // Plan S8: the CPU path's casters at their RECEIVER's LOD, chunks at their camera tier and culled by the view --
    // Pass_CSM's rule (ReceiverCasterLod); they drew LOD 0 here. By value: the workers have no `this`.
    const Math::float3 localCamPos = frame_->camera ? frame_->camera->GetPosition() : Math::float3(0.0f, 0.0f, 0.0f);

#if TASKSYSTEM_ENABLE_PARALLEL_EXECUTION
    GpuScene* gpuScene = frame_->gpuScene;
    // pass-flow S7c: `indirect` is the BUILDER's decision, passed in — the registration walk and
    // this draw walk have to agree about which objects go through the indirect path.
    const vfx::WindState* wind = frame_->wind; // W5
    // Barrier plan step 5: carry the pass's transition log onto the fan-out workers, so the
    // comparator observes what they record. Captured HERE, on the pass thread, where the log is
    // installed; without it these passes look silent because they are unobserved, not correct.
    Renderer::TransitionLog* const cmpLog = Renderer::CurrentThreadTransitionLog();
    // Step 7: the compiled barriers travel with the log — a fan-out worker must emit its
    // pass's barriers too, or the flip loses exactly the passes that record in parallel.
    Renderer::CompiledBarriers* const cmpBarriers = Renderer::CurrentThreadCompiledBarriers();
    render::LocalShadowCache* const cache = frame_->localShadowCache; // S7
    const bool split = indirect && gpuScene && gpuScene->Draws().LocalSplitFrame();
    // Local-light plan S6b: several views per command list (render::g_localShadowViewsPerList). A list of one tiny view
    // cost the GPU ~8 us on its own -- its boundary, its heaps, its profiler timestamps -- which on demo (39 views) was
    // most of what local shadows cost; UE renders a whole atlas in one pass.
    const size_t perList = std::max<size_t>(render::g_localShadowViewsPerList, 1u);
    const size_t lists = (viewCount + perList - 1) / perList;
    // Plan S4: read ONCE -- the view CBs and the PSOs of every list must agree (and the light buffer's flag with them).
    const bool linear = render::SpotShadowLinearDepth();
    const D3D12_GPU_DESCRIPTOR_HANDLE poolTable = StageLocalCachePoolTable(renderer, cache, cached); // once, every view's
    auto renderSpotShadow = [renderer, &D, &spotViews, batchIndex = ctx.batchIndex, gpuScene, indirect, wind, cmpLog, cmpBarriers, atlasPoint,
                             cache, poolTable, cached, split, perList, viewCount, localCamPos, linear](std::size_t listIndex)
    {
        Renderer::TransitionLogScope cmpScope(cmpLog);
        Renderer::CompiledBarrierScope cmpBarrierScope(cmpBarriers);
        const size_t first = listIndex * perList;
        const size_t last = std::min(std::min(first + perList, viewCount), spotViews.size());
        if (first >= last)
        {
            return;
        }

        CPU_SCOPE(ProfilerScopes::kSpotShadowPerLight);
        auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(t.cl, RenderPass::Main_SpotShadows);
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kPassSpotShadow);
            // Only the FIRST list moves the atlas. Recording order across the fan-out is
            // nondeterministic; SUBMISSION order is localOrder = listIndex. Letting every list
            // transition meant the barrier the flip actually emitted landed in whichever list
            // recorded first, i.e. possibly AFTER another list's ClearDepthStencilView had already
            // run on the queue — D3D12 errors 527/538 on the atlas. The tracker hid this by
            // stitching acquire barriers at submit time, where the real order is known.
            if (listIndex == 0)
            {
                renderer->EmitPoint(t.cl, atlasPoint);
            }
            for (size_t lightIndex = first; lightIndex < last; ++lightIndex)
            {
                const SceneView& view = spotViews[lightIndex];
                if (view.directRead) { continue; } // S7: its receivers read the cache pool; nothing to draw here
                // Plan S4: the view's own square of the slice, and the S1 bias for that resolution.
                const UINT res = ShadowViewRes(view, D.spotShadowRes);
                // Plan S9: the view's square of its atlas page. S7: its cached statics copied in, or a clear.
                const bool copyStatics = LocalViewCached(view, cache, cached);
                PrepareLocalShadowTarget(renderer, t.cl, cache, poolTable, view, /*pointPool=*/false, res, copyStatics);
                // S1, S4; render::g_localShadowWindRange: a light past it draws its casters rigid.
                const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildSpotShadowViewCB(renderer, view, view.windRigid ? nullptr : wind,
                                                                               res, linear);
                const auto& visibleBuckets = view.queue.VisibleBuckets();
                const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
                const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];

                if (indirect)
                {
                    // Spot slot i -> its cull-view slot (plan S9: VSM's prefix, then the atlas modes' extra spots).
                    const std::uint32_t viewSlot = render::ShadowViewSpotSlot(static_cast<unsigned>(lightIndex));
                    // S7: on a split frame the main rows hold the movables only; an uncached view draws its statics too.
                    if (split && !copyStatics) { gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, viewSlot, viewCB, false, true, linear); }
                    gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, viewSlot, viewCB, false, false, linear);
                    // GPU-instanced casters: skip when the GI folding path is active (Ctrl+G) — the
                    // indirect cull draws them; otherwise (flag off / over-cap / PSO failure) draw here.
                    for (auto* obj : opaqueSimple)  { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, 0, false, nullptr, linear); }
                    for (auto* obj : opaqueComplex) { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, 0, false, nullptr, linear); }
                }
                else
                {
                    for (auto* obj : opaqueSimple)
                    {
                        if (obj)
                        {
                            obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                                ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                        }
                    }
                    for (auto* obj : opaqueComplex)
                    {
                        if (obj)
                        {
                            obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                                ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                        }
                    }
                }
            }
        }
        // The list index is the deterministic submit order within the batch.
        renderer->EndThreadCommandList(t, batchIndex, static_cast<uint32_t>(listIndex));
    };

    // By reference, as the cascades' (DispatchWait outlives no job; a copy was a heap allocation per frame).
    TaskSystem::Get().DispatchWait(lists, [&renderSpotShadow](std::size_t i) { renderSpotShadow(i); }, 1);
#else
    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSpotShadow);
        renderer->EmitPoint(t.cl, atlasPoint);
        const bool linear = render::SpotShadowLinearDepth(); // plan S4

        for (size_t lightIndex = 0; lightIndex < viewCount; ++lightIndex)
        {
            const SceneView& view = spotViews[lightIndex];
            if (view.directRead) { continue; } // S7: read from the cache pool
            const UINT res = ShadowViewRes(view, D.spotShadowRes); // S4
            renderer->BindLocalShadowTarget(t.cl, /*pointPool=*/false, view.shadowPage, view.shadowX, view.shadowY, res,
                                            /*clearDepth=*/true); // S9
            const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildSpotShadowViewCB(renderer, view,
                view.windRigid ? nullptr : frame_->wind, res, linear); // S1; the wind range
            const auto& visibleBuckets = view.queue.VisibleBuckets();
            const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
            const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];

            for (auto* obj : opaqueSimple)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                        ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                }
            }
            for (auto* obj : opaqueComplex)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                        ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                }
            }
        }
    }
    renderer->EndThreadCommandList(t, ctx.batchIndex);
#endif
}

void SceneRenderer::Pass_PointShadows(Renderer* renderer, RenderGraphPassContext ctx,
    const std::vector<SceneView>& pointViews,
    size_t viewCount, std::uint32_t atlasPoint, bool indirect, bool cached)
{
    // pass-flow S6: same as Pass_SpotShadows — the VSM-mode skip (Step 24c: VSM renders point
    // shadows into the pool, the cube atlas is a 1x1 placeholder) and the 6-faces-per-light
    // clamp are the builder's single decision. 6 cube faces per shadowed point light; each face
    // is its own depth-array slice (its own DSV), so faces render independently, with the
    // flattened face index as the "slice" (cubeSlot = idx/6, face = idx%6).
    const auto& D = renderer->GetDeferredForFrame();
    // Plan S8: the CPU path's casters at their receiver's LOD, as Pass_SpotShadows.
    const Math::float3 localCamPos = frame_->camera ? frame_->camera->GetPosition() : Math::float3(0.0f, 0.0f, 0.0f);

#if TASKSYSTEM_ENABLE_PARALLEL_EXECUTION
    GpuScene* gpuScene = frame_->gpuScene;
    // pass-flow S7c: `indirect` is the BUILDER's decision, passed in — the registration walk and
    // this draw walk have to agree about which objects go through the indirect path.
    const vfx::WindState* wind = frame_->wind; // W5
    // Barrier plan step 5: carry the pass's transition log onto the fan-out workers, so the
    // comparator observes what they record. Captured HERE, on the pass thread, where the log is
    // installed; without it these passes look silent because they are unobserved, not correct.
    Renderer::TransitionLog* const cmpLog = Renderer::CurrentThreadTransitionLog();
    // Step 7: the compiled barriers travel with the log — a fan-out worker must emit its
    // pass's barriers too, or the flip loses exactly the passes that record in parallel.
    Renderer::CompiledBarriers* const cmpBarriers = Renderer::CurrentThreadCompiledBarriers();
    render::LocalShadowCache* const cache = frame_->localShadowCache; // S7
    const bool split = indirect && gpuScene && gpuScene->Draws().LocalSplitFrame();
    // Plan S6b: several faces per command list, as the spot pass.
    const size_t perList = std::max<size_t>(render::g_localShadowViewsPerList, 1u);
    const size_t lists = (viewCount + perList - 1) / perList;
    // Plan S4: read ONCE, as the spot pass -- the face CBs, the PSOs and the light buffer's flag agree.
    const bool linear = render::PointShadowLinearDepth();
    const D3D12_GPU_DESCRIPTOR_HANDLE poolTable = StageLocalCachePoolTable(renderer, cache, cached); // once, every face's
    auto renderPointShadow = [renderer, &D, &pointViews, batchIndex = ctx.batchIndex, gpuScene, indirect, wind, cmpLog, cmpBarriers, atlasPoint,
                              cache, poolTable, cached, split, perList, viewCount, localCamPos, linear](std::size_t listIndex)
    {
        Renderer::TransitionLogScope cmpScope(cmpLog);
        Renderer::CompiledBarrierScope cmpBarrierScope(cmpBarriers);
        const size_t first = listIndex * perList;
        const size_t last = std::min(std::min(first + perList, viewCount), pointViews.size());
        if (first >= last)
        {
            return;
        }

        CPU_SCOPE(ProfilerScopes::kSpotShadowPerLight);
        auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
        SetCommandListName(t.cl, RenderPass::Main_PointShadows);
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kPassPointShadow);
            // See Pass_SpotShadows: the atlas barrier must be recorded into the list submitted
            // first (localOrder = listIndex), not into whichever list records first.
            if (listIndex == 0)
            {
                renderer->EmitPoint(t.cl, atlasPoint);
            }
            for (size_t faceIndex = first; faceIndex < last; ++faceIndex)
            {
                const SceneView& view = pointViews[faceIndex];
                if (view.directRead) { continue; } // S7: its receivers read the cache pool; nothing to draw here
                // Plan S9: the face's square inside its light's 3f x 2f block of an atlas page. S7: its cached statics
                // copied in, or a clear.
                const bool copyStatics = LocalViewCached(view, cache, cached);
                PrepareLocalShadowTarget(renderer, t.cl, cache, poolTable, view, /*pointPool=*/true,
                                         ShadowViewRes(view, D.pointShadowRes), copyStatics);
                // S4; render::g_localShadowWindRange: a light past it draws its casters rigid.
                const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildPointShadowViewCB(renderer, view, view.windRigid ? nullptr : wind,
                                                                                linear);
                const auto& visibleBuckets = view.queue.VisibleBuckets();
                const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
                const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];

                if (indirect)
                {
                    // Point cube face k -> its cull-view slot (plan S9: VSM's prefix, then the extra faces).
                    const std::uint32_t viewSlot = render::ShadowViewPointFaceSlot(static_cast<unsigned>(faceIndex));
                    // S7: on a split frame the main rows hold the movables only; an uncached face draws its statics too.
                    if (split && !copyStatics) { gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, viewSlot, viewCB, false, true, linear); }
                    gpuScene->Draws().RecordIndirectShadowDraws(*gpuScene, renderer, t.cl, viewSlot, viewCB, false, false, linear);
                    // GPU-instanced casters: skip when the GI folding path is active (Ctrl+G) — the
                    // indirect cull draws them; otherwise (flag off / over-cap / PSO failure) draw here.
                    for (auto* obj : opaqueSimple)  { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, 0, false, nullptr, linear); }
                    for (auto* obj : opaqueComplex) { if (obj && obj->IsGpuInstancedCaster() && !gpuScene->IsGiFoldedActive(obj)) obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB, 0, false, nullptr, linear); }
                }
                else
                {
                    for (auto* obj : opaqueSimple)
                    {
                        if (obj)
                        {
                            obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                                ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                        }
                    }
                    for (auto* obj : opaqueComplex)
                    {
                        if (obj)
                        {
                            obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                                ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                        }
                    }
                }
            }
        }
        renderer->EndThreadCommandList(t, batchIndex, static_cast<uint32_t>(listIndex));
    };

    // By reference, as the cascades' (DispatchWait outlives no job; a copy was a heap allocation per frame).
    TaskSystem::Get().DispatchWait(lists, [&renderPointShadow](std::size_t i) { renderPointShadow(i); }, 1);
#else
    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSpotShadow);
        renderer->EmitPoint(t.cl, atlasPoint);
        const bool linear = render::PointShadowLinearDepth(); // plan S4

        for (size_t faceIndex = 0; faceIndex < viewCount; ++faceIndex)
        {
            const SceneView& view = pointViews[faceIndex];
            if (view.directRead) { continue; } // S7: read from the cache pool
            renderer->BindLocalShadowTarget(t.cl, /*pointPool=*/true, view.shadowPage, view.shadowX, view.shadowY,
                                            ShadowViewRes(view, D.pointShadowRes), /*clearDepth=*/true); // S9
            const D3D12_GPU_VIRTUAL_ADDRESS viewCB = BuildPointShadowViewCB(renderer, view,
                view.windRigid ? nullptr : frame_->wind, linear); // S4; the wind range
            const auto& visibleBuckets = view.queue.VisibleBuckets();
            const auto& opaqueSimple = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)];
            const auto& opaqueComplex = visibleBuckets[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)];

            for (auto* obj : opaqueSimple)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                        ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                }
            }
            for (auto* obj : opaqueComplex)
            {
                if (obj)
                {
                    obj->RenderShadow(renderer, t.cl, view.view, view.proj, viewCB,
                        ReceiverCasterLod(obj, localCamPos), /*chunkCameraLods=*/true, &view.frustum, linear); // S8
                }
            }
        }
    }
    renderer->EndThreadCommandList(t, ctx.batchIndex);
#endif
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// shadows.sun: the GPU cull, the cascades and their light-space HZB cull.
void SceneRenderer::BuildSunShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Rung 0 / Step 4: GPU cull -> indirect shadow args, before the shadow passes (its output
    // is not consumed yet). Manages its own UAV states (declares none). Placed in the chain so
    // Step 6's ExecuteIndirect can consume it.
    // pass-flow S7a: PrepareCullPass RETURNS this frame's decisions (and the points it declared
    // them under); RecordCull takes them as a parameter. The two `Will*` predicates that existed
    // only to keep a Prepare and a Record from drifting are deleted.
    auto pShadowCull = rg.AddPass2(RenderPass::Main_ShadowCull, { gb.pShoreDepth },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->gpuScene) { return {}; }
            GpuScene::CullDecisions& dec = graphPass_.shadowCull; // read by the body (too big for its closure)
            dec = frame_->gpuScene->Cull().PrepareCullPass(*frame_->gpuScene, ctx);
            if (!dec.active) { return {}; }
            // Tessy: the clusters' sway pad takes the wind the views' PerView carry -- the atlas views', the camera's (N5).
            if ((dec.tessyAtlas || dec.tessyGBuffer || dec.tessyView) && frame_->wind)
            {
                const vfx::WindState& w = *frame_->wind;
                const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
            }
            return [this, renderer](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassShadowCull);
                Pass_ShadowCull(renderer, c, graphPass_.shadowCull);
            };
        });

    // Step 24f-2 (decided in DecideFrame): in VSM mode the CSM pass is omitted entirely and
    // downstream passes chain off the cull instead.
    // S15: SDSM omits it for a DIFFERENT reason -- the atlas is still the target, but its four
    // tiles are drawn by Main_SdsmShadow after the G-buffer, from partitions this frame's depth
    // produced. Leaving Main_CSM in would draw the Legacy cascades into the same tiles first, and
    // every texel of it would then be cleared and overwritten.
    if (decisions_.vsmActive || decisions_.sdsmActive)
    {
        gb.pShadow = pShadowCull;
    }
    else
    {
        // pass-flow S7c: the builder decides `indirect` ONCE and both the registration walk and
        // the per-cascade draw workers get that same value. It selects which objects draw at all
        // (GPU-instanced casters go through the cull when GI folding is active), so the two sides
        // disagreeing means a caster transitioning its instance buffer with nothing declared.
        gb.pShadow = rg.AddPass2(RenderPass::Main_CSM, { pShadowCull }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                // The sun under a closed deck casts nothing (FrameDecisions::sunShadowsOff): every
                // pass of the sun's chain registers EMPTY rather than leaving the graph -- the same
                // early-out a frame without cascades takes, so the barrier program keeps its shape.
                if (!frame_->cascadeViews || decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                const bool indirect = IndirectShadowDrawsActive();
                ctx.NextPoint();
                PrepareOpaqueDrawStates(ctx, frame_->cascadeViews->data(),
                                        frame_->cascadeViews->size(), indirect);
                return [this, renderer, atlasPoint, indirect](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCSM);
                    Pass_CSM(renderer, c, *frame_->cascadeViews, atlasPoint, indirect);
                };
            });

        // Occlusion plan S5b: the cascades' light-space two-pass HZB cull, three passes chained
        // off Main_CSM (pass A). Every one of them is empty on a frame the main cull did not test
        // (PrepareCullPass's decision, read here), and gb.pShadow moves to the last one so the
        // local-light passes and the lighting (which samples the atlas) order after pass B.
        //   Main_CsmHzb        the four tile pyramids from the atlas after pass A (atlas readable,
        //                      pyramids UAV -> readable);
        //   Main_ShadowCullPost the deferred casters against them -> pass-B args + list;
        //   Main_CSMPost       ExecuteIndirect of pass B into the same tiles, no clear.
        auto pCsmHzb = rg.AddPass2(RenderPass::Main_CsmHzb, { gb.pShadow },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                GpuScene* sg = frame_->gpuScene;
                if (!sg || !sg->Cull().CascadeHzbCullThisFrame() || decisions_.sunShadowsOff) { return {}; }
                render::CascadeHzb& hzb = sg->Cull().CascadeHzbRef();
                const auto& DF = ctx.renderer->GetDeferredForFrame();
                if (!hzb.Ready() || DF.shadow == nullptr || DF.shadowSRV.ptr == 0) { return {}; }
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DF.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                {
                    ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                ctx.NextPoint();
                for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                {
                    ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                // Cross-frame state, committed with the decision: after this frame the pyramids
                // hold this frame's tiles, which is what next frame's main cull tests against.
                hzb.MarkBuilt(ctx.renderer->GetTotalFrameNumber());
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCsmHzb);
                    Pass_CsmHzb(renderer, c, point);
                };
            });
        auto pCullPost = rg.AddPass2(RenderPass::Main_ShadowCullPost, { pCsmHzb },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->gpuScene || decisions_.sunShadowsOff) { return {}; }
                const GpuScene::CullPostDecisions dec = frame_->gpuScene->Cull().PrepareCullPostPass(ctx);
                if (!dec.active) { return {}; }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassShadowCullPost);
                    Pass_ShadowCullPost(renderer, c, dec);
                };
            });
        gb.pShadow = rg.AddPass2(RenderPass::Main_CSMPost, { pCullPost }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->cascadeViews || !frame_->gpuScene || !frame_->gpuScene->Cull().CascadeHzbCullThisFrame() ||
                    decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE, back from the pyramid build's read
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.NextPoint();
                return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCSMPost);
                    Pass_CSMPost(renderer, c, *frame_->cascadeViews, atlasPoint);
                };
            });
    }
}

// shadows.local: the local lights' cache, spot and point shadows.
void SceneRenderer::BuildLocalShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // No declarations: the per-light command lists are recorded in parallel with
    // no deterministic submit order inside the batch, so each list must register
    // the atlas state itself (first-use in whichever list lands first).
    // pass-flow S6: the VSM skip and the "only the ACTIVE views" clamp were computed here AND
    // recomputed by the body; now the builder decides `n` once and it rides into the record as a
    // capture. The clamp itself still matters for the same reason it always did: the view arrays
    // are fixed-size and their tail entries keep queues from earlier frames, whose object
    // pointers a level switch has already freed — reading past it crashed the stress harness
    // inside the very first SwitchLevel.
    // Local-light plan S7: the views whose cached static depth is missing render it into the cache pool (UE
    // SDCM_StaticPrimitivesOnly), in ONE list before the spot / point lists copy it in. Only on a frame the cull split
    // the static rows (LocalSplitFrame) with indirect shadow draws; any other frame commits no fill, so its misses stay
    // misses and the lists draw every caster themselves. The decision is this builder's, read by the two below.
    const size_t pLocalShadowCache = rg.AddPass2(RenderPass::Main_LocalShadowCache, { gb.pShadow },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            render::LocalShadowCache* cache = frame_->localShadowCache;
            if (!cache) { return {}; }
            const size_t nSpot = frame_->spotShadowViews
                ? std::min(frame_->spotShadowViews->size(), frame_->lightManager->GetShadowedSpotCount()) : 0u;
            const size_t nFace = frame_->pointShadowViews
                ? std::min(frame_->pointShadowViews->size(), frame_->lightManager->GetShadowedPointCount() * 6) : 0u;
            const bool split = !render::VsmActive() && frame_->gpuScene && frame_->gpuScene->Draws().LocalSplitFrame() &&
                               IndirectShadowDrawsActive() && cache->Pool() && cache->CopyMaterial(renderer);
            size_t misses = 0;
            for (size_t i = 0; i < nSpot; ++i) { misses += (*frame_->spotShadowViews)[i].cacheMode == 2 ? 1u : 0u; }
            for (size_t i = 0; i < nFace; ++i) { misses += (*frame_->pointShadowViews)[i].cacheMode == 2 ? 1u : 0u; }
            cache->CommitFills(split);
            if (!split || misses == 0) { return {}; }
            const std::uint32_t fillPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(cache->Pool(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.NextPoint();
            const std::uint32_t readPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(cache->Pool(), render::LocalShadowCache::kRestState);
            return [this, renderer, nSpot, nFace, fillPoint, readPoint](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassLocalShadowCache);
                Pass_LocalShadowCache(renderer, c, nSpot, nFace, fillPoint, readPoint);
            };
        });

    // S7: a pass copies cached statics in when the frame split the rows and the copy PSO is there; the pool rests in
    // LocalShadowCache::kRestState (the cache pass hands it back there), declared at the atlas point as a no-op transition.
    const auto localCacheUse = [this, renderer](RenderGraphPassContext& ctx, bool indirect) -> bool
    {
        render::LocalShadowCache* cache = frame_->localShadowCache;
        const bool use = indirect && cache && cache->Pool() && frame_->gpuScene && frame_->gpuScene->Draws().LocalSplitFrame() &&
                         cache->CopyMaterial(renderer);
        if (use) { ctx.Use(cache->Pool(), render::LocalShadowCache::kRestState); }
        return use;
    };

    gb.pSpotShadow = rg.AddPass2(RenderPass::Main_SpotShadows, { pLocalShadowCache },
        [this, renderer, localCacheUse](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (render::VsmActive()) { return {}; } // the spot atlas is a 1x1 placeholder there
            if (!frame_->spotShadowViews) { return {}; }
            const size_t n = std::min(frame_->spotShadowViews->size(),
                                      frame_->lightManager->GetShadowedSpotCount());
            if (n == 0) { return {}; }
            // One registration of the atlas state covers every per-light list: they all ask for
            // the same state, and only the first light's list actually transitions it.
            const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            const bool indirect = IndirectShadowDrawsActive(); // S7c: one decision for both sides
            ctx.Use(ctx.renderer->GetDeferredForFrame().spotShadow,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const bool cached = localCacheUse(ctx, indirect); // S7
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, frame_->spotShadowViews->data(), n, indirect);
            return [this, renderer, n, atlasPoint, indirect, cached](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSpotShadow);
                Pass_SpotShadows(renderer, c, *frame_->spotShadowViews, n, atlasPoint, indirect, cached);
            };
        });

    // B2b: point cube shadows. Same per-CL atlas-state registration story as spot
    // shadows (parallel per-face lists, no declared states). Runs before Pass_PointLights
    // (which samples the cube atlas in B3).
    gb.pPointShadow = rg.AddPass2(RenderPass::Main_PointShadows, { gb.pSpotShadow },
        [this, renderer, localCacheUse](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (render::VsmActive()) { return {}; } // same skip as the spot pass
            if (!frame_->pointShadowViews) { return {}; }
            const size_t n = std::min(frame_->pointShadowViews->size(),
                                      frame_->lightManager->GetShadowedPointCount() * 6);
            if (n == 0) { return {}; }
            const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            const bool indirect = IndirectShadowDrawsActive(); // S7c: one decision for both sides
            ctx.Use(ctx.renderer->GetDeferredForFrame().pointShadow,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const bool cached = localCacheUse(ctx, indirect); // S7
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, frame_->pointShadowViews->data(), n, indirect);
            return [this, renderer, n, atlasPoint, indirect, cached](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassPointShadow);
                Pass_PointShadows(renderer, c, *frame_->pointShadowViews, n, atlasPoint, indirect, cached);
            };
        });
}

// shadows.vsmPages: the virtual shadow map's page request and page render.
void SceneRenderer::BuildVsmPages(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Rung 2 / Step 19: VSM page-request pass — reads the camera depth (after GBuffer), marks the
    // virtual pages the frame needs. Independent consumer of depth (its output is unused for now),
    // so it doesn't gate lighting. Manages the request-buffer UAV state itself.
    // pass-flow S3c: authored with AddPass2 — one gate decides declarations and record, and the
    // barrier-point indices travel as a by-value capture. The depth read is registered by the
    // builder itself (NOT via the declare list): this pass runs right after the G-buffer, which
    // leaves depth in DEPTH_WRITE, and reading it without the graph transitioning it was GBV
    // id=1358 on all three Deferred[N].Depth.
    auto pVsmPageRequest = rg.AddPass2(RenderPass::Main_VsmPageRequest, { gb.pGbufDone },
        [this, renderer](RenderGraphPassContext& ctx)
            -> std::function<void(RenderGraphPassContext)> {
            // `decisions_.vsmSkipUpdate` is decided before the graph is built and does not change during
            // the frame, so this gate is exact.
            if (!render::VsmActive() || decisions_.vsmSkipUpdate) { return {}; }
            if (!frame_->vsm || !frame_->vsm->IsAllocated()) { return {}; }
            // Async-compute step 8 (D7): NON_PIXEL, not kSrvAll. This pass reads depth from a
            // COMPUTE shader, so the PIXEL bit was never anything but the "one combined state
            // instead of a flip" optimisation — and that bit is illegal on a compute queue, so
            // leaving it set here would hand Main_RTTrace a state it cannot legally take.
            // The hand-over is the producer's job (D7), and this is the producer.
            ctx.Use(ctx.renderer->GetDeferredForFrame().depth.Get(),
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // The pixel's normal and shading model: one turned away from a light asks for no page of it.
            ctx.Use(ctx.renderer->GetDeferredForFrame().gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(ctx.renderer->GetDeferredForFrame().gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // VSM owns the buffers its Record* functions barrier, so it declares them itself.
            // Plan S10c: first, which lights changed view since the pool's pages were made (their pages move along), and
            // which left or came back (their pages park, return, or go).
            frame_->vsm->PlanViewRemap(ctx.renderer->GetTotalFrameNumber());
            frame_->vsm->PlanClipmapPan(frame_->clipmapSquares);
            const VirtualShadowMap::PageRequestPoints pts =
                frame_->vsm->PrepareRequestPass(ctx);
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassVsmPageRequest);
                Pass_VsmPageRequest(renderer, c, pts);
            };
        });
    (void)pVsmPageRequest;

    // Rung 2 / Step 22: render shadow casters into the resident physical pages (depth-only into the
    // VSM pool). Only wired when the VSM path is on, so the default render is untouched. Consumes
    // Step 20's page table + Rung 0's per-view cull; the light passes (Step 21) read the pool.
    // The skip-when-still decision (and the cross-frame stillness counters behind it) is taken in
    // DecideFrame; here it only selects whether the pass exists.
    gb.pVsmPageRender = static_cast<size_t>(-1);
    if (decisions_.vsmActive)
    {
        // No declared pool state: RecordPageRender transitions the pool DEPTH_WRITE itself (the
        // light passes declare it back to SRV). Ordering to the light passes is via their prereq.
        // pass-flow S3: authored with AddPass2 — ONE gate decides both the declarations and the
        // record, and the PageRenderDecisions travel as a by-value lambda capture instead of a
        // class-member bridge Prepare and Record could disagree over.
        gb.pVsmPageRender = rg.AddPass2(RenderPass::Main_VsmPageRender, { pVsmPageRequest },
            [this, renderer](RenderGraphPassContext& ctx)
                -> std::function<void(RenderGraphPassContext)> {
                if (decisions_.vsmSkipUpdate || !frame_->gpuScene) { return {}; }
                PlanVsmDistantLights(ctx.renderer); // plan S10d: before the decisions that carry its masks
                const VirtualShadowMap::PageRenderDecisions dec =
                    frame_->vsm->PrepareRenderPass(ctx, frame_->gpuScene, frame_->wind);
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassVsmPageRender);
                    Pass_VsmPageRender(renderer, c, dec);
                };
            });
    }
}

// shadows.sdsm: the sun's SDSM chain after the G-buffer.
void SceneRenderer::BuildSdsmShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // ---- S15 (SDSM): analyze -> cull -> shadow, all AFTER the G-buffer -------------------------
    // This is the mode's defining structural change. Legacy renders the sun's cascades at the head
    // of the frame because their fit is CPU-side and depends on nothing this frame draws; SDSM
    // fits its partitions to THIS frame's depth buffer, so the whole directional chain moves here.
    // The cost of that is the same one VSM already pays -- the shadow work no longer overlaps the
    // G-buffer -- which is why the acceptance criterion is GPU.Frame, not the pass.
    //
    // `frame_->sdsm` is the single gate (Scene::UpdateSdsmFrameParams): mode is Sdsm AND the
    // resources built AND the atlas exists. A null there leaves all three passes unregistered, so
    // a failure degrades to Legacy's own chain rather than to an empty atlas.
    gb.pSdsmAnalyze = GraphBuild::kNone;
    gb.pSdsmCull = GraphBuild::kNone;
    gb.pSdsmShadow = GraphBuild::kNone;
    if (decisions_.sdsmActive)
    {
        gb.pSdsmAnalyze = rg.AddPass2(RenderPass::Main_SdsmAnalyze, { gb.pGbufDone },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                // The sun under a closed deck (FrameDecisions::sunShadowsOff): the whole SDSM chain
                // registers empty. The camera depth's hand-over to compute readers this pass would
                // have made is Main_Hzb's too (as in Legacy, which has no analyze).
                if (!frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                const SdsmShadows::AnalyzeDecisions dec = frame_->sdsm->PrepareAnalyzePass(ctx);
                if (!dec.active) { return {}; }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSdsmAnalyze);
                    Pass_SdsmAnalyze(renderer, c, dec);
                };
            });

        gb.pSdsmCull = rg.AddPass2(RenderPass::Main_SdsmCull, { gb.pSdsmAnalyze },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->sdsm || !frame_->gpuScene || decisions_.sunShadowsOff) { return {}; }
                GpuScene::DirectionalCullDecisions& dec = graphPass_.sdsmCull; // read by the body
                dec = frame_->gpuScene->Cull().PrepareDirectionalCullPass(*frame_->gpuScene, ctx, frame_->sdsm->FrustumSrv(),
                                                                    frame_->sdsm->FrameParams().partitions,
                                                                    frame_->sdsm->CullCbAddress(),
                                                                    decisions_.sdsmHzb);
                if (!dec.active) { return {}; }
                if (dec.tessySun && frame_->wind) // tessy.sdsm: the clusters' sway pad, as the main cull's
                {
                    const vfx::WindState& w = *frame_->wind;
                    const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                    const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                    for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
                }
                if (dec.tessySun) // tessy.clusterCull: the partitions' matrices and the viewport they are drawn into
                {
                    dec.partitionSrv = frame_->sdsm->PartitionSrv();
                    dec.tileTexels = renderer->ShadowTileContentTexels();
                }
                return [this, renderer](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassShadowCull);
                    Pass_SdsmCull(renderer, c, graphPass_.sdsmCull);
                };
            });

        gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_SdsmShadow, { gb.pSdsmCull }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->sdsm || !frame_->gpuScene || !frame_->gpuScene->Draws().SdsmDrawReady(*frame_->gpuScene) || decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.NextPoint();
                return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSdsmShadow);
                    Pass_SdsmShadow(renderer, c, atlasPoint, /*passB=*/false);
                };
            });

        // Occlusion S5b for SDSM -- the same three passes the Legacy chain has, and the same enum
        // values: they build the same pyramids from the same atlas and draw into the same tiles.
        // Only the MATRICES differ, and those the analyze wrote into a GPU constant block, so not
        // one of the three shaders knows which mode it is serving.
        if (decisions_.sdsmHzb)
        {
            auto pSdsmHzb = rg.AddPass2(RenderPass::Main_CsmHzb, { gb.pSdsmShadow },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    GpuScene* sg = frame_->gpuScene;
                    if (!sg || !sg->Cull().CascadeHzbCullThisFrame() || decisions_.sunShadowsOff) { return {}; }
                    render::CascadeHzb& hzb = sg->Cull().CascadeHzbRef();
                    const auto& DF = ctx.renderer->GetDeferredForFrame();
                    if (!hzb.Ready() || DF.shadow == nullptr || DF.shadowSRV.ptr == 0) { return {}; }
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.Use(DF.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                    {
                        ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    ctx.NextPoint();
                    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                    {
                        ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    hzb.MarkBuilt(ctx.renderer->GetTotalFrameNumber());
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassCsmHzb);
                        Pass_CsmHzb(renderer, c, point);
                    };
                });
            auto pSdsmCullPost = rg.AddPass2(RenderPass::Main_ShadowCullPost, { pSdsmHzb },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->gpuScene || !frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                    const GpuScene::CullPostDecisions dec =
                        frame_->gpuScene->Cull().PrepareSdsmCullPostPass(ctx, frame_->sdsm->CullCbAddress());
                    if (!dec.active) { return {}; }
                    return [this, renderer, dec](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassShadowCullPost);
                        Pass_SdsmCullPost(renderer, c, dec);
                    };
                });
            gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_CSMPost, { pSdsmCullPost }, /*mtDeps=*/{},
                { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->sdsm || !frame_->gpuScene || !frame_->gpuScene->Cull().CascadeHzbCullThisFrame() ||
                        decisions_.sunShadowsOff) { return {}; }
                    ctx.UseDeclared(); // the atlas -> DEPTH_WRITE, back from the pyramid build's read
                    const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.NextPoint();
                    return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassCSMPost);
                        Pass_SdsmShadow(renderer, c, atlasPoint, /*passB=*/true);
                    };
                });
        }
        // S16: the finished depth tiles -> EVSM4 moments. AFTER pass B, because it converts the
        // FINISHED tile: converting before it would bake the main cull's bad occlusion guesses in.
        if (decisions_.sdsmEvsm)
        {
            gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_SdsmMoments, { gb.pSdsmShadow },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                    const SdsmShadows::MomentsDecisions dec = frame_->sdsm->PrepareMomentsPass(ctx);
                    if (!dec.active) { return {}; }
                    return [this, renderer, dec](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassSdsmMoments);
                        Pass_SdsmMoments(renderer, c, dec);
                    };
                });
        }
        // The sun's consumers order after the LAST pass that writes the atlas, not after the (now
        // stale) Main_CSM slot.
        gb.pShadow = gb.pSdsmShadow;
    }
}

// shadows: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideShadows(Renderer* renderer, const SceneFrameData& frame)
{
    // Step 24f-2: in VSM mode directional shadows come from the clipmap and the CSM cascade atlas is
    // a 1x1 placeholder — the Main_CSM pass is OMITTED entirely. (Adding it but skipping its
    // per-cascade command lists breaks the parallel-execution CL timeline the graph expects → GPU
    // hang, and its declared D.shadow->DEPTH_WRITE transition would go unrecorded.) The light passes
    // still declare the 1x1 D.shadow NON_PIXEL for their (unused) bind.
    decisions_.vsmActive = render::VsmActive() && frame.vsm && frame.vsm->IsAllocated();

    // S15: the same shape for SDSM. `frame.sdsm` already carries the mode + residency gate
    // (Scene::UpdateSdsmFrameParams); what is added here is the DRAW readiness, which depends on
    // EnsureFrameResources having built the permutation's PSO -- and Render() calls that before
    // DecideFrame, which is the ordering this relies on. False means Main_CSM stays in the graph
    // and the frame renders Legacy cascades, which is the right fallback: shadows, just not SDSM's.
    decisions_.sdsmActive = render::SdsmActive() && frame.sdsm != nullptr &&
                            frame.gpuScene != nullptr && frame.gpuScene->Draws().SdsmDrawReady(*frame.gpuScene);
    // The mode's own occlusion cull. Gated on the SAME knob as Legacy's (CascadeShadowConfig::
    // hzbCull) plus the indirect path, because it IS the same machinery -- the pyramids, the
    // deferred list and the pass-B pair are one set of resources serving whichever mode runs.
    decisions_.sdsmHzb = decisions_.sdsmActive && render::g_indirectShadowsEnabled &&
                         frame.cascadeConfig != nullptr && frame.cascadeConfig->hzbCull &&
                         frame.gpuScene->Cull().CascadeHzbRef().Ready();
    // S16: EVSM4. Scene allocated the moments atlas (or failed to); this is the last gate, and
    // every consumer -- the conversion pass, the atlas SRV the light passes bind, the CB flag
    // that makes csm_sample take the Chebyshev arm -- asks THIS ONE, so they cannot disagree
    // about whether the slot holds depth or moments.
    decisions_.sdsmEvsm = decisions_.sdsmActive && render::sdsm::g_evsm && frame.sdsm->MomentsReady();

    // Rung 2 / Step 22 skip-when-still. Skip the VSM update (request + alloc + render) only when
    // NOTHING changed — the camera view is unchanged AND no shadow caster moved. Then the pool +
    // page table persist and last frame's content is still valid (saving the dominant cost, the
    // page-render draw loop). Gating on movers is essential: a rotating caster must re-render its
    // shadow every frame even with a still camera (otherwise its shadow freezes). The view matrix
    // carries the camera transform with NO jitter (jitter lives in proj), so it is bit-stable when
    // the camera is still.
    if (render::VsmActive() && frame.mainView)
    {
        // THE LIGHT IS PART OF THE VIEW (time-of-day plan T0): the clipmap's light-space frame is built
        // from the sun's direction, so a still camera under a moving sun is NOT still -- without this
        // the update was skipped after kFrameCount + 1 frames and the shadows froze while the sun went
        // on (any sun animation: the dev window, --scene-stress-sky, time of day).
        const std::uint32_t lightVersion = frame.dirLight ? frame.dirLight->GetTransformVersion() : 0u;
        const DirectX::XMFLOAT4 waterPlane = VsmWaterPlane(frame); // the water's pages are requested by its plane
        vsm::g_clipmapFrameBias = vsm::ClipmapLodBias(frame.mainView->invProj.m, static_cast<float>(renderer->GetRenderWidth()));
        const std::array<float, 16> requestKey = {
            vsm::g_localMipFromPixel ? 1.0f : 0.0f, vsm::LocalMipBias(), vsm::LocalRefDist(),
            static_cast<float>(vsm::g_requestDownscale), static_cast<float>(renderer->GetRenderWidth()),
            static_cast<float>(renderer->GetRenderHeight()), vsm::g_requestLightCull ? 1.0f : 0.0f,
            waterPlane.x, waterPlane.y, waterPlane.z, static_cast<float>(vsm::g_waterCasterMask),
            vsm::g_clipmapFrameBias, static_cast<float>(vsm::g_clipmapFirstLevel), vsm::g_pageDilation,
            vsm::g_cullBackfacingPixels ? 1.0f : 0.0f, static_cast<float>(vsm::g_markCoarsePages) + (vsm::g_coarseCacheDynamic ? 4.0f : 0.0f) };
        const bool viewStill = vsmHasRendered_ && lightVersion == vsmLastLightVersion_ &&
            std::memcmp(&frame.mainView->view, &vsmLastView_, sizeof(mat4)) == 0 &&
            requestKey == vsmLastRequestKey_;
        // W5: a wind-swayed caster animates in the VERTEX shader, so its transform never changes and
        // MoverCount() stays 0 — without this the pool freezes after a few still frames and the palm
        // shadow stops swaying while the tree keeps going (the shadow visibly detaches).
        const bool windAnimating = frame.wind && frame.wind->swayAmplitude > 0.0f &&
                                   frame.gpuScene && frame.gpuScene->HasWindCasters();
        // Local-light plan S10e: nor while the page pool is settling (refused requests, a moving dynamic-resolution
        // bias) -- frozen there, the pool keeps the pages the old bias asked for and the shadows stay missing.
        // Plan S10c: nor when the shadowed set changed (a light came, left or moved slot): its pages are requested,
        // allocated and moved only by an update.
        // Plan S10e: nor while a light's moving bias fades back (UE's mobility): the pages it asked coarser while it moved
        // must be asked again as it settles, or the stopped light keeps its coarse shadow.
        const bool lightsSettling = frame.lightManager && frame.lightManager->GetMobileLightCount() > 0;
        const bool poolSettling = frame.vsm && (frame.vsm->DynamicResSettling() || frame.vsm->ViewOwnersPending() ||
                                                lightsSettling);
        const bool contentStill = (!frame.gpuScene || frame.gpuScene->MoverCount() == 0) &&
                                  !windAnimating && !poolSettling;
        if (viewStill && contentStill)
        {
            // Keep rendering for a few frames after everything goes still so the resident set + the
            // physOwner readback snapshot (kFrameCount-latent) catch up before we freeze the pool —
            // otherwise a just-stopped camera freezes a still-incomplete render.
            if (vsmStillFrames_ < 0xFFFFu) { ++vsmStillFrames_; }
            decisions_.vsmSkipUpdate = vsmStillFrames_ > render::kFrameCount + 1u;
        }
        else
        {
            vsmStillFrames_ = 0;
            vsmLastView_ = frame.mainView->view;
            vsmLastLightVersion_ = lightVersion;
            vsmLastRequestKey_ = requestKey;
            vsmHasRendered_ = true;
        }
    }
    else
    {
        vsmHasRendered_ = false;
        vsmStillFrames_ = 0;
    }

    // THE LIGHT DOES NOT REACH THE GROUND (DirectionalLight::ReachesGround): the sun under a closed deck
    // (VolumetricCloudSettings.h CloudSunGroundVisibility is exactly 0 at coverage 1), or the time of
    // day's body wholly below the horizon at night -- nothing in the scene receives it, so its shadows
    // are not rendered at all (UDS: "Disable Directional Light Shadows when Fully Shadowed by Clouds").
    // Each sun-shadow builder returns empty on this flag; VSM goes through its own skip-when-still
    // path -- but only with no shadowed spot or point light, since their pages share the pool and
    // must keep updating. What is left in the atlas / pool is never read: the readers branch on
    // lightRgb == 0. Coming back, the VSM pool is stale (casters moved unrecorded), so every page is
    // dropped; the SDSM partition cache sees a frame it did not render and keeps nothing
    // (Scene::UpdateSdsmFrameParams); the cascade pyramids were not built last frame, so the
    // light-space cull tests nothing.
    decisions_.sunShadowsOff = frame.dirLight != nullptr && !frame.dirLight->ReachesGround();
    const bool localShadows = frame.lightManager != nullptr &&
        (frame.lightManager->GetShadowedSpotCount() > 0 || frame.lightManager->GetShadowedPointCount() > 0);
    const bool vsmSleeps = decisions_.sunShadowsOff && !localShadows;
    if (vsmSleeps)
    {
        decisions_.vsmSkipUpdate = true;
        vsmHasRendered_ = false;
        vsmStillFrames_ = 0;
    }
    else if (vsmSlept_ && render::VsmActive() && frame.vsm && frame.vsm->IsAllocated())
    {
        frame.vsm->InvalidateAllPages();
    }
    vsmSlept_ = vsmSleeps;
    if (decisions_.sunShadowsOff != sunShadowsWereOff_)
    {
        const Math::float3 t = frame.dirLight ? frame.dirLight->GetAtmosphereTransmittance() : Math::float3(1.0f, 1.0f, 1.0f);
        LOG_INFO(logging::LogCategory::RenderShadow,
                 "sun shadows: {} (cloud visibility {:.3f}, transmittance {:.4f} {:.4f} {:.4f}) (frame {})",
                 decisions_.sunShadowsOff ? "off" : "on", frame.dirLight ? frame.dirLight->GetCloudVisibility() : 1.0f,
                 t.x, t.y, t.z, renderer->GetTotalFrameNumber());
    }
    sunShadowsWereOff_ = decisions_.sunShadowsOff;
}
