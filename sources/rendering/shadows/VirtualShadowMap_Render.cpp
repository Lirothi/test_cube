// VirtualShadowMap: the page render -- its per-frame decisions, the casters into the resident pages, the pages' HZB
// pass B and its stats.
// (Architecture plan R8.4: the class's definition split by responsibility, bodies unchanged; the pool and its resources
// are VirtualShadowMap.cpp.)
#include "rendering/shadows/VirtualShadowMap.h"

#include "rendering/core/RenderStats.h"
#include "core/logging/Log.h"
#include "rhi/TextureCreate.h"
#include "rhi/GpuAlloc.h"
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h" // GPU_SCOPE(kVsmPageSetup): per-page cull sub-scope
#include "rendering/core/Renderer.h"
#include "rendering/core/RenderGraph.h" // PrepareRequestPass takes a RenderGraphPassContext&
#include "rendering/core/ComputeDispatch.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::kMaxShadowLods (per-view shadow LOD table)
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N3: tessy::g_vsm
#include "core/diagnostics/ArtifactWriter.h" // logs/vsm_pages.log (g_logPageStats file mirror)
#include <chrono>
#include "rendering/wind/WindState.h" // W5: wind params copied into each page's shadow view CB
#include "shaders/shared/shader_types.h"
#include "shaders/shared/vsm_scatter.h" // ScatterCB's fields, once (R5.3)
#include "shaders/shared/vsm_water_mask.h" // WaterMaskCB's fields, once (R5.3)
#include "shaders/shared/vsm_propagate.h" // PropagateCB's fields, once (R5.3)
#include "materials/Texture2D.h"

VirtualShadowMap::PageRenderDecisions VirtualShadowMap::ComputePageRenderDecisions(
    GpuScene* gpuScene, const vfx::WindState* wind) const
{
    PageRenderDecisions d;
    if (!gpuScene) { return d; }

    d.caching = vsm::g_pageCaching && pageClearMat_ && pageClearMat_->GetPipelineState() && perPageDirtySrv_.ptr != 0;
    const bool windAnimating = wind && wind->swayAmplitude > 0.0f && gpuScene->HasWindCasters();
    // Wind is deliberately NOT part of forceAll any more: it dirties only the pages that
    // ANIMATE it (near clipmap levels + locals; gWindDirtyMaxLevel in the setup CB) — the far
    // levels render rigid casters and cache. A caster-LOD change DOES force everything:
    // cached pages hold geometry at the old receiver LOD, and RefreshCasterLods flags it.
    // MoverCount() is NOT here any more (Step 4, docs/vsm_page_caching_plan.md). One moving caster
    // used to dirty EVERY resident page -- traced at ~195 ms a frame against a 0.38 ms baseline
    // while a mesh was dragged in the editor. A mover now publishes its own dynamic bit in the
    // caster meta (GpuScene::UpdateForFrame), and the setup CS's existing `dynamicOverlap`
    // test dirties exactly the pages it touches.
    // The rest stay: no caching means everything is dirty by definition, warmup has nothing to
    // reuse, and a caster-LOD change invalidates cached GEOMETRY rather than a position.
    d.forceAll = (!d.caching || cacheWarmup_ ||
                  gpuScene->ConsumeCasterLodsChanged()) ? 1u : 0u;
    d.windDirtyMaxLevel = windAnimating
        ? vsm::ClipmapWindLevels() : 0u;

    d.useMega = gpuScene->MegaReady() &&
                gpuScene->MegaVertexBuffer() && gpuScene->MegaIndexBuffer();

    const std::uint32_t activeCasters = gpuScene->ActiveCasterCount();
    Material* pageMat = gpuScene->Draws().IndirectShadowPageMaterial();
    d.singleDraw = vsm::g_pageDrawSingle && d.useMega &&
                   activeCasters < (1u << vsm::kPageIdShift) && pageProjSrv_.ptr != 0 &&
                   pageMat && pageMat->GetPipelineState();

    d.compactArgs = d.singleDraw && vsm::g_pageDrawCompact &&
                    pageArgCount_ && pageArgCountUav_.ptr != 0;

    d.scatterActive = pageScatterMat_ && pageScatterMat_->GetPipelineState() &&
                      pageScatterClearMat_ && pageScatterClearMat_->GetPipelineState() &&
                      pageGroupCountUav_.ptr != 0 && pageScatterDynUav_.ptr != 0 &&
                      pageGroupCountSrv_.ptr != 0 && pageScatterDynSrv_.ptr != 0 &&
                      allocator_.BoundsKernelReady() && allocator_.LevelBoundsSrv().ptr != 0 &&
                      gpuScene->PerGroupSrv().ptr != 0;
    d.scatterLocals = d.scatterActive && vsm::g_scatterLocalViews;

    // S5b.2: the two-pass light occlusion needs the scatter (the test lives in it), the single
    // draw (pass B is one more ExecuteIndirect over the B args), both PSOs and the whole B set.
    d.hzb = vsm::g_hzbCull && d.scatterActive && d.singleDraw &&
            hzbBuildMat_ && hzbBuildMat_->GetPipelineState() && hzbPostMat_ && hzbPostMat_->GetPipelineState() &&
            vsmHzb_ && deferredPairs_ && hzbCounters_ && pageGroupCountB_ && pageDrawArgsB_ &&
            (!d.compactArgs || pageArgCountB_) && hzbSrv_.ptr != 0 && hzbMipUav_[kHzbMips - 1].ptr != 0 &&
            deferredPairsUav_.ptr != 0 && deferredPairsSrv_.ptr != 0 &&
            hzbCountersUav_.ptr != 0 && pageGroupCountBUav_.ptr != 0 && pageGroupCountBSrv_.ptr != 0 &&
            pageDrawArgsBUav_.ptr != 0 && (!d.compactArgs || pageArgCountBUav_.ptr != 0) &&
            groupsBSized_(gpuScene) && deferredCap_ > 0 && poolSrv_.ptr != 0 &&
            perPageDirtySrv_.ptr != 0 && physOwnerSrv_.ptr != 0;
    // The pyramid describes the pool iff the last render also built it (no render slipped
    // through without a build) and no level switch voided it. The prev matrices are the ones
    // that render used (prevViewVp_), and PhysOwnerPrev says which page was whose then (only the page cache refreshes it).
    d.hzbPrevValid = d.hzb && d.caching && !hzbInvalidate_ && prevViewVpValid_ && lastRenderFrame_ != 0 &&
                     hzbLastBuildFrame_ == lastRenderFrame_;
    d.hzbFull = d.hzb && (hzbInvalidate_ || hzbLastBuildFrame_ == 0);

    // Tessy N3. The counters run every frame they exist (N0's pair counter); the cluster path needs the scatter
    // (runs are made from its buckets), the single draw (the packed page id the VS reads), the tables and the mega
    // buffers they index (a 52-byte vertex: the VS fetches it by hand), the cull and both draw PSOs, the buffers.
    d.tessyStats = tessy_.tessyStats_ && tessy_.tessyStatsUav_.ptr != 0;
    Material* tessyMat = gpuScene->Draws().IndirectShadowTessyMaterial();
    d.tessyOffReason = !(tessy::g_enabled && tessy::g_vsm) ? ""
        : !d.scatterActive ? "the page scatter is off"
        : !d.singleDraw ? "the single-draw page render is off"
        : !gpuScene->TessyReady() ? "no caster mesh has clusters (or the mega buffer is off)"
        : gpuScene->MegaStride() != sizeof(VertexPNTUV) ? "the mega vertex buffer is not VertexPNTUV"
        : (!tessy_.tessyCullMat_ || !tessy_.tessyCullMat_->GetPipelineState()) ? "the cluster cull PSO failed"
        : (!tessyMat || !tessyMat->GetPipelineState()) ? "the VSM_TESSY PSO failed"
        : (!d.tessyStats || !tessy_.tessyRuns_ || !tessy_.tessyVisible_ || tessy_.tessyRunsUav_.ptr == 0) ? "the cluster buffers are missing"
        : "";
    d.tessy = tessy::g_enabled && tessy::g_vsm && d.tessyOffReason[0] == '\0';
    // N6: the mesh shader rasterizer, when asked for and everything it needs exists (the signature is PrepareRenderPass's).
    Material* tessyMeshMat = gpuScene->Draws().IndirectShadowTessyMeshMaterial();
    d.tessyMsOffReason = (!d.tessy || !tessy::g_vsmMeshShader) ? ""
        : !tessyMeshMat ? "no mesh shader PSO (no mesh shader tier, or it failed)"
        : !tessyMeshMat->GetPipelineState() ? "the mesh shader PSO failed"
        : (!tessy_.tessyMsArgsMat_ || !tessy_.tessyMsArgsMat_->GetPipelineState()) ? "the DispatchMesh args PSO failed"
        : "";
    d.tessyMs = d.tessy && tessy::g_vsmMeshShader && d.tessyMsOffReason[0] == '\0';
    d.tessyMsCull = d.tessyMs ? (tessy::g_vsmMsCull & 1u) : 0u;
    d.tessyLod = d.tessy && tessy::g_lod && gpuScene->Tables().DagGroups() > 0u; // N7c
    // The clipmap pages cut the DAG with the CAMERA's eye and threshold while the camera draws that cut (the SDSM
    // partitions' tessy.sunCut rule). Cut by its own texels, a coarser level drew a coarser surface than the receiver's
    // -- up to tessy.lodShadowTexels of ITS texels above it -- and SMRT's rays, which walk out of the receiver's level into
    // the coarser ones, met that surface: the sand at 17:00 dark and hatched, edged where the level changes (owner,
    // 2026-10-31, cam 45.20 4.51 42.03). Both off -- tessy.lod 0 or vsm.smrtRayCount 0 -- it was clean.
    // Decided by the settings alone, not by whether the camera's runs drew the cut this frame: a switch flushes the cache.
    d.tessyLodCamCut = d.tessyLod && tessy::g_vsmCameraCut && gpuScene->Camera().TessyDagCamThisFrame()[3] > 0.0f;
    if (d.tessyLodCamCut)
    {
        for (int i = 0; i < 4; ++i) { d.tessyDagCam[i] = gpuScene->Camera().TessyDagCamThisFrame()[i]; }
    }
    return d;
}

// S5b.2: the pass-B buffers are sized by the group count exactly like pageGroupCount_.
bool VirtualShadowMap::groupsBSized_(GpuScene* gpuScene) const
{
    return gpuScene && gpuScene->MeshGroupCount() > 0 && gpuScene->MeshGroupCount() <= scatterGroupsB_;
}

VirtualShadowMap::PageRenderDecisions VirtualShadowMap::PrepareRenderPass(
    RenderGraphPassContext& ctx, GpuScene* gpuScene, const vfx::WindState* wind)
{
    // D1.1 → pass-flow S3: the runtime predicates are decided HERE, once, registered exactly (no
    // union of reachable branches), and RETURNED — the AddPass2 builder captures them into the
    // record lambda, so the record reads the same values by construction.
    if (!IsAllocated() || !gpuScene) { return PageRenderDecisions{}; }
    PageRenderDecisions d = ComputePageRenderDecisions(gpuScene, wind);
    // Tessy N3: the cluster draw's command signature, made here on the builder's thread (the record may be a worker's).
    if (d.tessy && (!ctx.renderer || !ctx.renderer->RhiDevice().DrawCommandSignature()))
    {
        d.tessy = false;
        d.tessyMs = false;
        d.tessyOffReason = "the DRAW command signature failed";
    }
    if (d.tessyMs && !ctx.renderer->RhiDevice().DispatchMeshCommandSignature())
    {
        d.tessyMs = false;
        d.tessyMsOffReason = "the DISPATCH_MESH command signature failed";
    }
    tessy_.tessyOffReason_ = d.tessyOffReason; // the readout's (the builder's cross-frame state)
    tessy_.tessyMsOffReason_ = d.tessyMsOffReason;
    // N7c: the DAG's cut and the discrete LOD draw different geometry -- a page cached under one is stale under the other,
    // and so is one cached at another tessy.lodShadowTexels.
    const float lodKey = d.tessyLod ? std::max(tessy::g_lodShadowTexels, 0.01f) : 0.0f;
    if (lodKey != tessy_.tessyLodKeyLast_ || d.tessyLodCamCut != tessy_.tessyLodCamCutLast_)
    {
        const bool switched = (lodKey != 0.0f) != (tessy_.tessyLodKeyLast_ != 0.0f);
        if (d.tessyLodCamCut != tessy_.tessyLodCamCutLast_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the VSM clipmap pages cut the DAG {}; page cache flushed",
                     d.tessyLodCamCut ? "with the camera's eye (the receiver's clusters)" : "by their own texels");
        }
        tessy_.tessyLodKeyLast_ = lodKey;
        tessy_.tessyLodCamCutLast_ = d.tessyLodCamCut;
        InvalidateAllPages();
        if (switched)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: VSM pages (clipmap and local) draw {} ({} groups with a DAG); "
                     "page cache flushed", d.tessyLod ? "the cluster DAG's cut" : "the discrete LODs' clusters", gpuScene->Tables().DagGroups());
        }
    }
    d.distantMask = lightCache_.DistantMask();     // plan S10d (PlanDistantLights, this frame)
    d.distantUpdate = lightCache_.DistantUpdate();
    // S5b.2 cross-frame state, committed in the (serial) builder: this frame renders; if it also
    // builds the pyramid, next frame may test against it.
    hzbThisFrame_ = d.hzb;
    // Tessy N3 (plan 4.7): a switch of the path re-renders every page once. The depth must come out the same either
    // way, but a measurement right after a switch would otherwise read a pool half drawn by the other path.
    if (d.tessy != tessy_.tessyLast_ || d.tessyMs != tessy_.tessyMsLast_)
    {
        d.forceAll = 1u;
        tessy_.tessyLast_ = d.tessy;
        tessy_.tessyMsLast_ = d.tessyMs;
    }
    // vsm.windPageMarks: which of the wind's pages the wind redraws. The shadow VS sways a vertex by the camera's xz distance,
    // to 0 at the fade's end (writeSetupCB's windFade: g_windRange while some levels are rigid, no fade when none is), so a
    // swaying caster wholly past it this frame AND last draws one rigid pose in both: its pages keep. While nothing in the
    // sway moves (the wind's clock, direction, amplitude, frequency and gust, and the camera) no page needs the wind at all.
    {
        const DirectX::XMFLOAT3& cam = gpuScene->Cull().LastCameraPos();
        const bool fades = d.windDirtyMaxLevel > 0u && d.windDirtyMaxLevel < vsm::kNumClipmapLevels;
        const float reach = d.windDirtyMaxLevel == 0u ? 0.0f : (fades ? vsm::g_windRange : 1.0e30f);
        float state[6] = {};
        if (wind)
        {
            const float s[6] = { wind->time, wind->windDirXZ.x, wind->windDirXZ.y, wind->swayAmplitude, wind->swayFrequency,
                                 wind->gustMul };
            std::memcpy(state, s, sizeof(state));
        }
        if (!windPrevValid_) { windPrevCam_[0] = cam.x; windPrevCam_[1] = cam.z; }
        const float sliceTexels = std::max(vsm::g_windSliceTexels, 0.0f);
        // A page drawn swaying keeps that pose until something dirties it: when the levels that sway, the fade or the slices
        // change, every page once (the wind starting or stopping, a new resolution's bias, a vsm.windRange edit).
        const bool reset = !windPrevValid_ || d.windDirtyMaxLevel != windPrevLevels_ || reach != windPrevReach_ ||
                           sliceTexels != windPrevSlice_;
        if (windPrevValid_ && reset) { d.forceAll = 1u; }
        const bool still = windPrevValid_ && std::memcmp(state, windPrevState_, sizeof(state)) == 0 &&
                           cam.x == windPrevCam_[0] && cam.z == windPrevCam_[1];
        d.windPageMarks = vsm::g_windPageMarks ? 1u : 0u;
        d.windReach = (d.windPageMarks != 0u && still) ? 0.0f : reach;
        d.windCams[0] = cam.x;
        d.windCams[1] = cam.z;
        d.windCams[2] = windPrevCam_[0];
        d.windCams[3] = windPrevCam_[1];
        d.windFadeCam[0] = cam.x;
        d.windFadeCam[1] = cam.y;
        d.windFadeCam[2] = cam.z;

        // vsm.windSliceTexels: each wind level takes the wind's pose when its fastest vertex could have moved that many of the
        // level's texels since it last took it -- by the wind's own clock (so a held wind takes none) -- or when the camera
        // the sway fades round has moved the fade by as much (3 x the offset over the reach a metre: smoothstep's slope).
        // Where the step is shorter than a frame the slice changes every frame: such a level takes every pose.
        const DirectX::XMFLOAT4 live0(wind ? wind->time : 0.0f, wind ? wind->prevTime : 0.0f,
                                      wind ? wind->windDirXZ.x : 0.0f, wind ? wind->windDirXZ.y : 0.0f);
        const DirectX::XMFLOAT4 live1(wind ? wind->swayAmplitude : 0.0f, wind ? wind->swayFrequency : 0.0f,
                                      wind ? wind->gustMul : 1.0f, wind ? wind->prevGustMul : 1.0f);
        const DirectX::XMFLOAT4 liveFade(cam.x, cam.y, cam.z, fades ? vsm::g_windRange : 0.0f);
        float speed = 0.0f, offset = 0.0f;
        if (wind && d.windDirtyMaxLevel != 0u)
        {
            const float gustAmp = std::max(wind->gustAmplitude, 0.0f);
            // GustNoise's rate: smoothstep' 1.5 x 0.5 x 2 pi x the three layers' weighted frequencies (0.993 x gustFrequencyHz).
            const float gustRate = gustAmp * 0.75f * 6.2831853f * 0.993f * std::max(wind->gustFrequencyHz, 0.0f);
            speed = gpuScene->WindSpeedBound(wind->swayAmplitude, wind->swayFrequency, 1.0f + gustAmp, gustRate);
            offset = gpuScene->WindOffsetBound(wind->swayAmplitude, 1.0f + gustAmp);
        }
        d.windTickMask = 0u;
        for (std::uint32_t L = 0; L < vsm::kNumClipmapLevels; ++L)
        {
            bool take = reset || L >= d.windDirtyMaxLevel || sliceTexels <= 0.0f || speed <= 0.0f;
            std::int64_t slice = windLevelSlice_[L];
            if (!take)
            {
                // The level's texel: 4 radii of 2^(level + 1) cm over the clipmap's 16384 texels.
                const float texel = std::ldexp(1.0f, static_cast<int>(vsm::g_clipmapFirstLevel + L) + 3) /
                                    static_cast<float>(vsm::kClipmapVirtualRes) * 0.01f;
                const float budget = sliceTexels * texel;
                slice = static_cast<std::int64_t>(std::floor(static_cast<double>(live0.x) * speed / budget));
                const float camDx = cam.x - windLevelCam_[L][0], camDz = cam.z - windLevelCam_[L][1];
                const float camLimit = (fades && offset > 0.0f) ? budget * vsm::g_windRange / (3.0f * offset) : 1.0e30f;
                const DirectX::XMFLOAT4& held1 = windLevelPose_[L * 3 + 1];
                const DirectX::XMFLOAT4& held0 = windLevelPose_[L * 3];
                take = slice != windLevelSlice_[L] || camDx * camDx + camDz * camDz > camLimit * camLimit ||
                       held1.x != live1.x || held1.y != live1.y || held0.z != live0.z || held0.w != live0.w;
            }
            if (take)
            {
                d.windTickMask |= 1u << L;
                windLevelSlice_[L] = slice;
                windLevelCam_[L][2] = reset ? cam.x : windLevelCam_[L][0];
                windLevelCam_[L][3] = reset ? cam.z : windLevelCam_[L][1];
                windLevelCam_[L][0] = cam.x;
                windLevelCam_[L][1] = cam.z;
                windLevelPose_[L * 3] = live0;
                windLevelPose_[L * 3 + 1] = live1;
                windLevelPose_[L * 3 + 2] = liveFade;
            }
            d.windLevelPose[L * 3] = windLevelPose_[L * 3];
            d.windLevelPose[L * 3 + 1] = windLevelPose_[L * 3 + 1];
            d.windLevelPose[L * 3 + 2] = windLevelPose_[L * 3 + 2];
            d.windLevelCams[L] = DirectX::XMFLOAT4(windLevelCam_[L][0], windLevelCam_[L][1], windLevelCam_[L][2], windLevelCam_[L][3]);
        }

        windPrevValid_ = true;
        windPrevCam_[0] = cam.x;
        windPrevCam_[1] = cam.z;
        std::memcpy(windPrevState_, state, sizeof(state));
        windPrevLevels_ = d.windDirtyMaxLevel;
        windPrevReach_ = reach;
        windPrevSlice_ = sliceTexels;
    }
    // An event per change of the verdict: whether tessy.vsm draws clusters, and if not, why.
    {
        const char* verdict = d.tessy ? "on" : !tessy::g_enabled ? "off (tessy.enabled 0)"
                            : (tessy::g_vsm ? tessy_.tessyOffReason_ : "off (tessy.vsm 0)");
        if (verdict != tessy_.tessyLoggedReason_ && ctx.renderer)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.vsm: {}{} (frame {})", d.tessy ? "" : "classic path -- ",
                     verdict, ctx.renderer->GetTotalFrameNumber());
            tessy_.tessyLoggedReason_ = verdict;
        }
        // N6: and how they are rasterized.
        const char* raster = !d.tessy ? nullptr : d.tessyMs ? "mesh shader"
                           : (tessy::g_vsmMeshShader ? tessy_.tessyMsOffReason_ : "vertex shader (tessy.raster 0)");
        if (raster && raster != tessy_.tessyMsLoggedReason_ && ctx.renderer)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.raster: {}{} (frame {})",
                     (d.tessyMs || !tessy::g_vsmMeshShader) ? "" : "vertex shader -- ", raster,
                     ctx.renderer->GetTotalFrameNumber());
            tessy_.tessyMsLoggedReason_ = raster;
        }
    }
    // Plan S10c: nothing re-renders a parked view (its light has no cull view to draw from), so this render clears
    // whatever of it it calls dirty -- every page on forceAll, every local one under wind -- and a caster that moves
    // can leave its pages stale with no test noticing. Such a frame frees them all at the next plan.
    if (lightCache_.ParkedCount() > 0u && (d.forceAll != 0u || d.windDirtyMaxLevel != 0u || gpuScene->MoverCount() > 0u))
    {
        lightCache_.MarkParkedStale();
    }
    // Logged on change only: a headless run reads from the session log whether the stage ran,
    // and if not, which gate said no.
    {
        int reason = 0;
        if (vsm::g_hzbCull && !d.hzb)
        {
            reason = !d.scatterActive ? 1 : !d.singleDraw ? 2 : (!hzbBuildMat_ || !hzbPostMat_) ? 3
                   : !vsmHzb_ ? 4 : (!deferredPairs_ || !hzbCounters_) ? 5
                   : (!pageGroupCountB_ || !pageDrawArgsB_) ? 6 : !groupsBSized_(gpuScene) ? 7
                   : (hzbSrv_.ptr == 0 || deferredPairsUav_.ptr == 0 || pageGroupCountBUav_.ptr == 0) ? 8 : 9;
        }
        const int state = d.hzb ? (1 + (d.hzbPrevValid ? 1 : 0)) : -reason;
        if (state != hzbLogged_ && ctx.renderer)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "vsm hzb cull: on={} prev-valid={} full={} off-reason={} (frame {})",
                     d.hzb ? 1 : 0, d.hzbPrevValid ? 1 : 0, d.hzbFull ? 1 : 0, reason, ctx.renderer->GetTotalFrameNumber());
            hzbLogged_ = state;
        }
    }
    if (ctx.renderer)
    {
        lastRenderFrame_ = ctx.renderer->GetTotalFrameNumber();
        // Tessy: the counters' readback stamp, as the HZB counters' below.
        const UINT tf = ctx.renderer->GetCurrentFrameIndex();
        if (d.tessyStats && tf < render::kFrameCount && tessy_.tessyReadback_[tf])
        {
            tessy_.tessyReadbackFrame_[tf] = lastRenderFrame_;
            tessy_.tessyReadbackOn_[tf] = d.tessy;
            tessy_.tessyReadbackMs_[tf] = d.tessyMs;
        }
        if (d.hzb)
        {
            hzbLastBuildFrame_ = lastRenderFrame_;
            hzbInvalidate_ = false;
            // The counters' readback stamp (cross-frame state, the builder's): PollHzbStats reads
            // this slot kFrameCount frames from now.
            const UINT f = ctx.renderer->GetCurrentFrameIndex();
            if (f < render::kFrameCount && hzbReadback_[f]) { hzbReadbackFrame_[f] = lastRenderFrame_; }
        }
    }

    d.pointBase = ctx.usePoint ? *ctx.usePoint : 0u;
    if (d.hzb)
    {
        // The scatter reads last frame's pyramid + mapping and writes the deferred list, the
        // counters and (via the clear) pass B's counts; the pyramid's canonical is NPS already.
        ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(deferredPairs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    ctx.Use(gpuScene->Cull().IndirectArgsBuffer(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(allocator_.PhysOwner(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.Use(physOwnerPrev_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(allocator_.LevelBounds(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(requests_.Buffer(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // the scatter and the setup ask which pages a pixel marked
    ctx.Use(allocator_.PageDetail(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageDrawArgs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageProj_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageVisibleList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(perPageDirty_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (pageArgCount_) { ctx.Use(pageArgCount_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    // Tessy N3: the counters (cleared + counted by the setup, the cull) and the cull's runs and survivors -- all
    // written as UAVs between this point and the consume point; the cull reads the page outputs through theirs.
    if (d.tessyStats) { ctx.Use(tessy_.tessyStats_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    if (d.tessy)
    {
        ctx.Use(tessy_.tessyRuns_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessy_.tessyVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Spatial scatter cull (directional clipmap views only).
    if (d.scatterActive)
    {
        ctx.NextPoint();
        d.pointScatterWrite = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(pageGroupCount_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(pageScatterDyn_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(pageTable_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.NextPoint();
        d.pointScatterRead = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(pageGroupCount_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(pageScatterDyn_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Page cache snapshot: only when caching actually runs. TWO points, split around the copy:
    // a point is emitted WHOLESALE at its marker, so putting COPY_DEST and the post-copy NPS
    // restore in one point would slam physOwnerPrev to NPS before the copy records (a latent bug
    // of the single-point declaration this replaced — dormant only because g_pageCaching
    // defaults off).
    if (d.caching)
    {
        ctx.NextPoint();
        d.pointCacheCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(allocator_.PhysOwner(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
        ctx.Use(physOwnerPrev_.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        ctx.NextPoint();
        d.pointCacheRead = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(physOwnerPrev_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(perPageDirty_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Consume: args + per-instance stream + projection, then the pool as the depth target.
    ctx.NextPoint();
    d.pointConsume = ctx.usePoint ? *ctx.usePoint : 0u;
    // P12.1: hand the Rung 0 args BACK. This pass borrows them as an SRV at its first point above,
    // and it is the only pass that reads them in any state other than their resting one. Returning
    // them here is what makes the resting state deterministic: without it the buffer ended the
    // frame in whichever state the last-scheduled toucher happened to leave, which differed by
    // level and by whether this pass was built at all. It is also the state the spot/point shadow
    // passes -- scheduled AFTER this one -- ExecuteIndirect from.
    ctx.Use(gpuScene->Cull().IndirectArgsBuffer(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(pageDrawArgs_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    if (d.compactArgs) { ctx.Use(pageArgCount_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); }
    // pageProj goes to an SRV on the single-draw path and to a per-page root CBV on the loop.
    // One COMBINED read state now, not one per page-draw path — the record side transitions to
    // the union so both paths agree with the canonical table (see RecordPageRender).
    ctx.Use(pageProj_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                             D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    ctx.Use(pageVisibleList_.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    ctx.Use(pagePool_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
    // Tessy N3: the counters are the cluster draw's args and the readback's source; the survivors its VS input.
    if (d.tessyStats) { ctx.Use(tessy_.tessyStats_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE); }
    if (d.tessy) { ctx.Use(tessy_.tessyVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
    if (!d.hzb) { return d; }

    // ---- S5b.2, after pass A's draw: the pyramid of the pages pass A rendered ----
    ctx.NextPoint();
    d.pointHzbBuild = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(pagePool_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(perPageDirty_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // ---- the deferred pairs against it, survivors appended after pass A's list entries ----
    ctx.NextPoint();
    d.pointHzbPost = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(deferredPairs_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(pageVisibleList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ---- pass B's args from its counts (the setup CS in pass-B mode) ----
    ctx.NextPoint();
    d.pointSetupB = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(pageDrawArgsB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (d.compactArgs) { ctx.Use(pageArgCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    ctx.Use(perPageDirty_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // read through its UAV
    // ---- pass B into the same pages; the counters out to the readout ----
    ctx.NextPoint();
    d.pointDrawB = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(pagePool_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ctx.Use(pageDrawArgsB_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    if (d.compactArgs) { ctx.Use(pageArgCountB_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); }
    ctx.Use(pageVisibleList_.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.NextPoint();
    d.pointHzbRestore = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return d;
}

void VirtualShadowMap::PollHzbStats(Renderer* renderer)
{
    // The slot of frame N - kFrameCount: its fence passed in this frame's BeginFrame.
    if (!renderer) { return; }
    const std::uint64_t now = renderer->GetTotalFrameNumber();
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (hzbReadbackFrame_[s] != want || want == 0 || !hzbReadbackPtr_[s]) { continue; }
        std::memcpy(hzbStats_.data(), hzbReadbackPtr_[s], 4u * sizeof(std::uint32_t));
        hzbReadbackFrame_[s] = 0;
        break;
    }
    // Tessy N0/N3: the same slot rule for the cluster counters (byte layout: tessy_vsm_cull_cs.hlsl).
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (tessy_.tessyReadbackFrame_[s] != want || want == 0 || !tessy_.tessyReadbackPtr_[s]) { continue; }
        const std::uint32_t* c = tessy_.tessyReadbackPtr_[s];
        TessyStats t{};
        t.records = c[1];
        t.clusters = c[24];
        t.runs = c[4];
        t.wholePairs = c[5];
        t.wholeTris = c[6];
        t.tessyPairs = c[7];
        t.tessyWholeTris = c[8];
        t.clustersTested = c[9];
        t.clusterTris = c[10];
        t.clustersLost = c[11];
        t.runsLost = c[12];
        t.padMisses = c[13];
        t.padMissMaxUm = c[14];
        t.padNeedCm = c[15];
        t.padGotCm = c[16];
        t.padMaxOffCm = c[17];
        t.padDCm = c[18];
        t.padFCm = c[19];
        t.rectCulled = c[25];
        t.tessyOn = tessy_.tessyReadbackOn_[s];
        t.tessyMs = tessy_.tessyReadbackMs_[s];
        t.valid = true;
        tessy_.tessyStatsLast_ = t;
        tessy_.tessyReadbackFrame_[s] = 0;
        if (t.clustersLost > 0u)
        {
            LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                "tessy: {} surviving clusters did not fit the {}-cluster list this frame -- their shadow is missing",
                t.clustersLost, VsmPageTessy::kTessyVisibleCap);
        }
        break;
    }
}

void VirtualShadowMap::RecordPageRender(Renderer* renderer, ID3D12GraphicsCommandList* cl,
    GpuScene* gpuScene, const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const vfx::WindState* wind, const PageRenderDecisions& dec)
{
    if (!renderer || !cl || !IsAllocated() || !gpuScene || !views) { return; }
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!pageSetupMat_) { return; }
    if (!gpuScene->Draws().IndirectDrawReady(*gpuScene)) { return; } // needs this frame's Rung 0 cull output
    if (!pageDrawArgs_ || !pageProj_ || !renderHeap_ || !pageVisibleList_) { return; }

    // The LOOP fallback draws into the pool, whose DSV is D32 — it needs the pool-format twin of
    // the Legacy PSO (one PSO cannot serve two depth formats).
    Material* indirectMat = gpuScene->Draws().IndirectShadowPoolMaterial();
    ID3D12CommandSignature* sig = renderer->RhiDevice().DrawIndexedCommandSignature();
    if (!indirectMat || !indirectMat->GetPipelineState() || !sig) { return; }

    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    const std::uint32_t groups = gpuScene->MeshGroupCount();
    if (groups == 0 || groups > renderGroups_) { return; }
    // Per-page cull inputs: the unified world-AABB bounds (region f), the per-caster group ids, and
    // the per-page-list UAV. All present whenever count_>0 (guaranteed by Rebuild); bail otherwise
    // (OOM edge) rather than binding a null descriptor.
    const D3D12_CPU_DESCRIPTOR_HANDLE boundsSrv = gpuScene->UnifiedBoundsSrv(f);
    const D3D12_CPU_DESCRIPTOR_HANDLE casterGroupSrv = gpuScene->CasterGroupSrv();
    // The setup shader always reads physOwnerPrev (t4) + casterMeta (t5) + writes perPageDirty (u3),
    // so those must be non-null whenever it dispatches (bail otherwise, like the other inputs).
    const D3D12_CPU_DESCRIPTOR_HANDLE casterMetaSrv = gpuScene->CasterMetaSrv(renderer->GetCurrentFrameIndex());
    if (boundsSrv.ptr == 0 || casterGroupSrv.ptr == 0 || pageVisibleListUav_.ptr == 0 ||
        physOwnerPrevSrv_.ptr == 0 || casterMetaSrv.ptr == 0 || perPageDirtyUav_.ptr == 0) { return; }
    const std::uint32_t activeCasters = gpuScene->ActiveCasterCount();

    // Per-view "matrix changed" bits for the page cache (gViewDirtyMask; see the setup CB
    // comment). A local view's page id carries no scroll offset, so any view movement makes its
    // content stand for the wrong world rect with the owner id unchanged: the whole view redraws. A clipmap level's pages
    // scroll (PlanClipmapPan), so a matrix that moved only by its pan is no change. Bit-exact compare on purpose:
    // a static camera rebuilds bit-identical matrices, so a parked frame caches fully.
    // Plan S9e: the per-view flags land in the render slot's bits.x (VSM_VIEW_*), one record per view.
    viewCount = std::min(viewCount, views_);
    std::vector<std::uint8_t> viewDirty(viewCount, 0u);
    // S5b.2: last frame's matrices, kept for the scatter's prev-pyramid test before the compare
    // below replaces them with this frame's.
    // Plan S10c: views whose light moved this frame carry that light's last matrix (its pages came along).
    if (lightCache_.PrevVpRemapPending())
    {
        const std::vector<DirectX::XMFLOAT4X4> before = prevViewVp_;
        const std::vector<std::uint8_t> rigidBefore = prevWindRigid_;
        for (std::uint32_t u = 0; u < views_ && u < lightCache_.ViewRemap().size(); ++u)
        {
            if (lightCache_.ViewRemap()[u] < views_) { prevViewVp_[lightCache_.ViewRemap()[u]] = before[u]; }
            if (lightCache_.ViewRemap()[u] < views_ && u < rigidBefore.size() && lightCache_.ViewRemap()[u] < prevWindRigid_.size())
            {
                prevWindRigid_[lightCache_.ViewRemap()[u]] = rigidBefore[u];
            }
        }
        lightCache_.PrevVpRemapApplied();
    }
    std::vector<DirectX::XMFLOAT4X4> prevVp = prevViewVp_;
    {
        for (std::uint32_t v = 0; v < viewCount; ++v)
        {
            // Plan S10c: a parked view keeps its light's matrix -- the compare against the empty slot's zero would dirty
            // (clear) its pages, and the matrix is what its light is checked against when it comes back.
            if (IsViewParked(v)) { continue; }
            bool changed = !prevViewVpValid_ ||
                std::memcmp(&prevViewVp_[v], &views[v].viewProj, sizeof(DirectX::XMFLOAT4X4)) != 0;
            if (changed && prevViewVpValid_ && vsm::IsClipmapView(v) && lightCache_.ClipmapPan()[v - vsm::kClipmapFirstView] != 0u)
            {
                DirectX::XMFLOAT4X4 before = prevViewVp_[v];
                before._41 = views[v].viewProj._41;
                before._42 = views[v].viewProj._42;
                if (std::memcmp(&before, &views[v].viewProj, sizeof(DirectX::XMFLOAT4X4)) == 0)
                {
                    changed = false;
                    prevVp[v] = views[v].viewProj; // the page's content did not move, its address did: the prev-pyramid test takes the new one
                }
            }
            if (changed) { viewDirty[v] = 1u; }
            prevViewVp_[v] = views[v].viewProj;
            // render::g_localShadowWindRange: a light that crossed the range redraws its pages once in the new mode.
            const std::uint8_t rigid = views[v].mip.y != 0.0f ? 1u : 0u;
            if (v < prevWindRigid_.size())
            {
                if (prevWindRigid_[v] != rigid) { viewDirty[v] = 1u; }
                prevWindRigid_[v] = rigid;
            }
        }
        prevViewVpValid_ = true;
    }
    // The render slot: this frame's matrix, last frame's (prevVp: the scatter's prev-pyramid test), the flags and the
    // view's shadow LOD -- its cull view's (view + the cascades), which the scatter takes as a target's lower bound, the
    // setup as its brute-force LOD and the HZB post as the scatter's. Records past viewCount stay zero, as the CB arrays
    // had them: an inactive view's matrix, which the scatter's perspective path rejects and a stale page of it draws
    // nothing with (distant lights are planned within viewCount, the prev matrix is read for clipmap views only).
    const D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv = WriteViewData(f * 2u + 1u, viewCount,
        [&](std::uint32_t v, vsm::ViewGpuData& r)
        {
            const auto maskBit = [v](const std::vector<std::uint32_t>& m)
            {
                return (v >> 5u) < m.size() && ((m[v >> 5u] >> (v & 31u)) & 1u) != 0u;
            };
            r.viewProj = views[v].viewProj;
            r.prevViewProj = prevVp[v];
            r.params = views[v].params; // the scatter sizes a caster in the view's texels by the projection's scale
            r.cull = views[v].cull;
            r.bits.x =(viewDirty[v] ? vsm::kViewDirty : 0u) |
                       (maskBit(dec.distantMask) ? vsm::kViewDistant : 0u) |
                       (maskBit(dec.distantUpdate) ? vsm::kViewDistantUpdate : 0u) |
                       (views[v].mip.y != 0.0f ? vsm::kViewWindRigid : 0u);
            r.bits.y = gpuScene->ViewLodAt(v + vsm::kNumCascades);
        });
    if (viewsSrv.ptr == 0) { return; }

    // Page cache: active only when the clear PSO + dirty SRV are ready (the inputs above are already
    // guaranteed here). When off, force every page dirty (gForceAll=1) so the whole-pool-clear +
    // draw-all fallback stays correct. When on, force all only when a static caster moved this frame
    // (MoverCount>0) or a rebuild happened — not covered by the per-page dynamic-overlap test.
    // D1.1 → pass-flow S3: `dec` arrives as a parameter, captured by the AddPass2 builder from
    // the very PrepareRenderPass call that made this frame's declarations — the record cannot
    // read anything else.
    const bool caching = dec.caching;
    // Force a full render when caching is off, on the warmup frame (physOwnerPrev_ still garbage), or
    // when a static caster moved / a rebuild happened (not covered by the per-page dynamic test).
    // W5: a wind caster sways in the VERTEX shader, so it is neither a "mover" nor a dynamic caster —
    // the per-page dirty test would call its page clean and cache a stale, frozen shadow pose.
    const bool windAnimating = wind && wind->swayAmplitude > 0.0f && gpuScene->HasWindCasters();
    const std::uint32_t forceAll = dec.forceAll;

    // Consolidated caster VB/IB (built once at level load, GpuScene::EnsureMegaBuffer): when
    // ready, the draw loop below binds geometry ONCE + issues one ExecuteIndirect(maxCount=groups)
    // per page instead of a bind + draw per (page, mesh-group).
    const bool useMega = dec.useMega;

    // Single-draw page render: ONE ExecuteIndirect over every (page, group) arg instead of the
    // kPoolPageCount-iteration loop below. Decided HERE, above the scatter dispatch, because it
    // drives gPageIdShift in BOTH the scatter CB and the setup CB — the two writers of
    // PageVisibleList must agree on the packing within a frame.
    //   - useMega: without the consolidated VB/IB the loop must re-bind geometry per mesh-group, so
    //     it cannot collapse to one draw at all.
    //   - activeCasters bound: the caster slot id has to survive in the low kPageIdShift bits.
    //   - pageProjSrv_/pageMat: the VS reads the projection from the SRV and needs its own PSO.
    Material* pageMat = gpuScene->Draws().IndirectShadowPageMaterial();
    const bool singleDraw = dec.singleDraw;
    if (vsm::g_pageDrawSingle && !singleDraw)
    {
        // Log the reason ONCE per distinct cause — silently falling back to the loop is exactly the
        // failure mode that makes a "why is this still slow / still blinking" hunt expensive.
        const int reason = !useMega                                 ? 1
                         : (activeCasters >= (1u << vsm::kPageIdShift)) ? 2
                         : (pageProjSrv_.ptr == 0)                  ? 3 : 4;
        if (reason != singleDrawFallbackLogged_)
        {
            singleDrawFallbackLogged_ = reason;
            static const char* const kReason[5] = { "",
                "mega buffer unavailable (heterogeneous caster meshes)",
                "caster count exceeds the packed-id budget",
                "pageProj SRV missing",
                "VSM_PAGE PSO unavailable" };
            char msg[192];
            std::snprintf(msg, sizeof(msg),
                          "[VSM] single-draw page render OFF: %s -- using the per-page loop.\n",
                          kReason[reason]);
            // A Warning in the session log, readable from any run: the per-page loop is the slow
            // path, and "why is dragging this mesh 150x slower than flying the camera" cost a
            // long hunt precisely because the engine knew the answer and whispered it somewhere
            // unreadable (DBWIN, then a side file — both gone).
            logging::WriteRaw(logging::LogLevel::Warning, logging::LogCategory::RenderShadow, msg);
        }
    }
    else if (singleDraw) { singleDrawFallbackLogged_ = 0; }

    // Compacted draw args: only meaningful on the single-draw path — the loop derives each page's
    // argOffset from (page, group), so a compacted buffer would feed it other pages' records.
    const bool compactArgs = dec.compactArgs;

    // --- Setup compute: per physical page, build the off-center projection AND cull the caster set
    // to the page's frustum, writing a per-page compacted visible list + per-page draw args. Reads
    // Rung0 args (per-group index count) + physOwner + the unified world AABBs + per-caster group. ---
    // pass-flow S3b: EmitPoint markers — the compiled point carries whatever barriers this frame
    // needs for the entry uses (args, physOwner ping-pong, the page UAV set).
    renderer->EmitPoint(cl, dec.pointBase);
    if (compactArgs)
    {
        // Zero the append counter before the setup bumps it. ClearUnorderedAccessViewUint needs the
        // view BOTH in a non-shader-visible heap (renderHeap_) and in the currently bound
        // shader-visible one, hence the stage — cheaper than a dispatch for four bytes.
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ pageArgCountUav_ }).gpu,
                                         pageArgCountUav_, pageArgCount_.Get(), zero, 0, nullptr);
        renderer->UAVBarrier(cl, pageArgCount_.Get());
    }
    // Tessy N3: the counters (and the cluster draw's args) start every frame at zero, the same way.
    if (dec.tessyStats)
    {
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ tessy_.tessyStatsUav_ }).gpu,
                                         tessy_.tessyStatsUav_, tessy_.tessyStats_.Get(), zero, 0, nullptr);
        renderer->UAVBarrier(cl, tessy_.tessyStats_.Get());
    }

    // --- Spatial scatter cull (directional clipmap): clear the per (page, group) counters, then let
    // every caster append itself into the few pages its AABB covers. This replaces the O(pages x
    // casters) brute force for clipmap pages; local (perspective) views still cull in the setup. ---
    const D3D12_CPU_DESCRIPTOR_HANDLE perGroupSrv = gpuScene->PerGroupSrv();
    const bool scatterActive = dec.scatterActive;
    const bool scatterLocals = dec.scatterLocals;
    // Plan S10b: the local views this frame's view list reaches -- the prefix before the clipmap and, past it, up to the
    // last active one (the scatter's local targets are LocalView(0..this)).
    const std::uint32_t clipEndView = vsm::kClipmapFirstView + vsm::kNumClipmapLevels;
    const std::uint32_t scatterLocalViews = (viewCount <= vsm::kClipmapFirstView) ? viewCount
        : ((viewCount > clipEndView) ? viewCount - vsm::kNumClipmapLevels : vsm::kClipmapFirstView);
    if (scatterActive)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmPageScatter);
        renderer->EmitPoint(cl, dec.pointScatterWrite);

        const std::uint32_t countElems = vsm::kPoolPageCount * groups * render::kMaxShadowLods;
        // S5b.2: pass B's counts + the counters are zeroed by the same clear (placeholders bound
        // and `clearB = 0` when the two-pass occlusion is off this frame).
        const bool hzb = dec.hzb;
        // 64 elements per 8x8 group, the groups in a 2-D grid at most kClearRowGroups wide. A 1-D
        // (countElems, 1) dispatch is ceil(countElems / 8) groups in X -- 72192 on wind_test's 141
        // mesh groups, past the 65535-per-dimension limit (debug layer 1296), and an invalid
        // dispatch left the high pages' counters un-zeroed. The clear covers the page flags (and
        // the 4 HZB counters) too, so it is sized by the largest of the three.
        constexpr std::uint32_t kClearRowGroups = 4096u;
        const std::uint32_t clearElems = std::max(countElems, vsm::kPoolPageCount);
        const std::uint32_t clearGroups = (clearElems + 63u) / 64u;
        const std::uint32_t clearGroupsX = std::min(clearGroups, kClearRowGroups);
        const std::uint32_t clearGroupsY = (clearGroups + clearGroupsX - 1u) / clearGroupsX;
        struct ClearCB { std::uint32_t countElems, numPages, clearB, groupsX; };
        RecordComputeDispatch(renderer, cl, pageScatterClearMat_.get(), sizeof(ClearCB),
            [&](std::uint8_t* dst) { ClearCB c{ countElems, vsm::kPoolPageCount, hzb ? 1u : 0u, clearGroupsX }; std::memcpy(dst, &c, sizeof(c)); },
            {}, { pageGroupCountUav_, pageScatterDynUav_,
                  hzb ? pageGroupCountBUav_ : pageGroupCountUav_, hzb ? hzbCountersUav_ : pageScatterDynUav_ },
            D3D12_GPU_DESCRIPTOR_HANDLE{},
            clearGroupsX * kComputeDispatchGroupSize, clearGroupsY * kComputeDispatchGroupSize,
            pageGroupCount_.Get());
        renderer->UAVBarrier(cl, pageScatterDyn_.Get());
        if (hzb)
        {
            renderer->UAVBarrier(cl, pageGroupCountB_.Get());
            renderer->UAVBarrier(cl, hzbCounters_.Get());
        }

        struct ScatterCB
        {
            // shaders/shared/vsm_scatter.h (architecture plan R5.3): the fields, once for HLSL and C++.
            using float4 = shader_shared::float4;
            using uint = shader_shared::uint;
            using uint2 = shader_shared::uint2;
            using uint4 = shader_shared::uint4;
            VSM_SCATTER_FIELDS(vsm::kNumClipmapLevels)
        };
        static_assert(sizeof(ScatterCB) == 80 + 16 * vsm::kNumClipmapLevels, "ScatterCB mirrors vsm_page_scatter_cs.hlsl's cbuffer");
        RecordComputeDispatch(renderer, cl, pageScatterMat_.get(), static_cast<UINT>(sizeof(ScatterCB)),
            [&](std::uint8_t* dst)
            {
                ScatterCB c{};
                c.gNumCasters = activeCasters;
                c.gNumGroups = groups;
                c.gNumLevels = vsm::kNumClipmapLevels;
                // Single-draw page render: pack the physical page index into the high bits of every
                // visible-list entry so ONE draw can serve all pages. MUST match the setup CB below —
                // both write the same list and the VS decodes it with one rule.
                c.gPageIdShift = singleDraw ? vsm::kPageIdShift : 0u;
                c.gNumLocalViews = scatterLocals ? scatterLocalViews : 0u;
                c.gPerInstanceLod = vsm::g_perInstanceCasterLod ? 1u : 0u;
                c.gHzbParams = { dec.hzb ? 1u : 0u, dec.hzbPrevValid ? 1u : 0u, deferredCap_, 0u };
                c.gCoarseBase = vsm::g_coarseCacheDynamic ? CoarseRequestBase() : 0u;
                c.gCoarsePixelsStatic = vsm::g_coarsePagePixelsStatic;
                c.gCoarsePixelsDynamic = vsm::g_coarsePagePixelsDynamic;
                c.gWindReach = dec.windReach;
                c.gWindCams = Math::float4(dec.windCams[0], dec.windCams[1], dec.windCams[2], dec.windCams[3]);
                std::memcpy(c.gWindLevelCams, dec.windLevelCams, sizeof(c.gWindLevelCams));
                std::memcpy(dst, &c, sizeof(c));
            },
            { boundsSrv, casterGroupSrv, casterMetaSrv, pageTableSrv_, perGroupSrv,
              gpuScene->CasterLodSrv(f),
              dec.hzb ? physOwnerPrevSrv_ : pageTableSrv_, dec.hzb ? hzbSrv_ : poolSrv_, viewsSrv, allocator_.LevelBoundsSrv() },
            { pageGroupCountUav_, pageVisibleListUav_, pageScatterDynUav_,
              dec.hzb ? deferredPairsUav_ : pageScatterDynUav_, dec.hzb ? hzbCountersUav_ : pageScatterDynUav_, requests_.Uav() },
            D3D12_GPU_DESCRIPTOR_HANDLE{},
            // y now spans clipmap levels AND local views: RecordComputeDispatch rounds up to its
            // 8-thread groups, so 10 + 32 = 42 becomes 6 groups. Plan S10b: only the local views up to the last
            // active one (scatterLocalViews), not all 128 the layout holds.
            activeCasters,
            vsm::kNumClipmapLevels + (scatterLocals ? scatterLocalViews : 0u),
            pageGroupCount_.Get());
        renderer->UAVBarrier(cl, pageVisibleList_.Get());
        renderer->UAVBarrier(cl, pageScatterDyn_.Get());
        // The setup pass reads the counts + dyn flags as SRVs.
        renderer->EmitPoint(cl, dec.pointScatterRead);
    }

    constexpr std::uint32_t kLods = render::kMaxShadowLods;                    // KMAX_SHADOW_LODS
    struct SetupCB
    {
        std::uint32_t numGroups, argBaseElems, numPages, numCasters;
        std::uint32_t forceAll, megaActive, flatLod, numLods; // per-view LOD: mega on/off + fallback LOD
        std::uint32_t scatterActive, pageIdShift, compactArgs; // 1 = the scatter pass produced clipmap lists
        std::uint32_t scatterLocals; // S5: 1 = LOCAL views were scattered too (was _pad5)
        std::uint32_t windDirtyMaxLevel = 0; // mirrors gWindDirtyMaxLevel (wind page-cache range)
        std::uint32_t passB{};               // S5b.2: mirrors gPassB
        std::uint32_t tessy{};               // Tessy N3: mirrors gTessy (bit 0 divert, bit 1 count); was padding
        std::uint32_t tessyRunCap{};         // mirrors gTessyRunCap
        // W5: the wind tail of the shadow PerView CB, verbatim. The setup shader stores these two
        // float4s at byte 192 of each page's 256-byte PageProj slot, which the page draw binds as
        // b1 — so the per-page shadow VS reads the same wind the gbuffer does. Field order matches
        // `cbuffer PerView` in gbuffer_common.hlsli / shadow_indirect_csm.hlsl.
        DirectX::XMFLOAT4 wind0{ 0.0f, 0.0f, 1.0f, 0.0f }; // time, prevTime, dirX, dirZ
        DirectX::XMFLOAT4 wind1{ 0.0f, 0.0f, 1.0f, 1.0f }; // swayAmp, swayFreq, gustMul, prevGustMul
        DirectX::XMFLOAT4 windFade{ 0.0f, 0.0f, 0.0f, 0.0f }; // camPos.xyz + fade end (0 = off); mirrors gWindFade
        std::uint32_t coarseBase = 0; // mirrors gCoarseBase
        std::uint32_t windPageMarks = 0; // mirrors gWindPageMarks
        std::uint32_t windTickMask = ~0u; // mirrors gWindTickMask
        std::uint32_t padCoarse = 0;
        DirectX::XMFLOAT4 windLevelPose[vsm::kNumClipmapLevels * 3]{}; // mirrors gWindLevelPose
        // The per-(group,lod) mega ranges and the per-group LOD override used to sit here as arrays
        // sized kMaxMegaGroups -- the thing that capped the shadow path at 64 groups. They are SRVs
        // now (t9/t10), sized by the real group count; plan S9e moved the per-view matrices, LODs and bits
        // the same way (t12, the render slot).
    };
    // Region base in 5-uint arg units. MUST come from the ring's PHYSICAL region stride: the args
    // ring is grow-only (EnsureUavRing reuses a larger prior-level allocation), so after a level
    // switch regionBytes can exceed kMaxShadowViews*groups*20 — recomputing the base from the live
    // counts made frame regions 1..kFrameCount-1 read misaligned args (VSM shadow flicker on every
    // level switch that shrank the mesh-group count).
    const std::uint32_t argBaseElems = f * static_cast<std::uint32_t>(
        gpuScene->Cull().IndirectArgsRegionBytes() / sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    // Sub-scope: this dispatch is the per-page instance cull (O(pages x casters)), which scales with the
    // CASTER COUNT, while the draws below scale with triangles/fill. Split so a regression is attributable.
    // S5b.2: the same constants serve the pass-B invocation of the setup (only `passB` differs),
    // so the filler is a lambda both dispatches share.
    const auto writeSetupCB = [&](std::uint8_t* dst, std::uint32_t passB)
        {
            SetupCB cb{};
            cb.passB = passB;
            cb.numGroups = groups; cb.argBaseElems = argBaseElems; cb.numPages = vsm::kPoolPageCount;
            cb.numCasters = activeCasters; // static + GI when GI folding is active, else static only
            cb.forceAll = forceAll;        // page cache: 1 = mark every resident page dirty this frame
            cb.windDirtyMaxLevel = dec.windDirtyMaxLevel;
            cb.windPageMarks = dec.windPageMarks;
            cb.windTickMask = dec.windTickMask;
            std::memcpy(cb.windLevelPose, dec.windLevelPose, sizeof(cb.windLevelPose));
            cb.coarseBase = vsm::g_coarseCacheDynamic ? CoarseRequestBase() : 0u;
            // World-distance sway falloff (see gWindFade in the setup shader): reaches zero at
            // the wind's range, so the rigid levels beyond pick up exactly where the falloff ends.
            // Off (w=0) when calm, when everything is rigid, or when everything sways (old mode).
            if (dec.windDirtyMaxLevel > 0 && dec.windDirtyMaxLevel < vsm::kNumClipmapLevels)
            {
                // The camera the scatter's wind marks were made for (PrepareRenderPass), so the two cannot disagree.
                cb.windFade = DirectX::XMFLOAT4(dec.windFadeCam[0], dec.windFadeCam[1], dec.windFadeCam[2], vsm::g_windRange);
            }
            cb.megaActive = useMega ? 1u : 0u; // per-view LOD: mega on = absolute mega start, off = lod-relative
            cb.numLods = kLods;
            cb.scatterActive = scatterActive ? 1u : 0u;
            cb.scatterLocals = scatterLocals ? 1u : 0u;
            cb.pageIdShift = singleDraw ? vsm::kPageIdShift : 0u; // must match the scatter CB's value
            cb.compactArgs = compactArgs ? 1u : 0u;
            // Tessy N3, pass A only: divert the buckets of groups with clusters (bit 0), count (bit 1).
            if (passB == 0u)
            {
                cb.tessy = (dec.tessy ? 1u : 0u) | (dec.tessyStats ? 2u : 0u);
                cb.tessyRunCap = VsmPageTessy::kTessyRunCap;
            }
            // Fallback flat LOD (mega off): the per-page bind can't know each page's view, so all pages
            // use one LOD = the near directional (clipmap level 0) view's LOD.
            cb.flatLod = gpuScene->ViewLodAt(render::ShadowViewClipmapSlot(0u));
            if (wind) // W5: null / swayAmp 0 leaves WindOffset returning exactly 0 (rigid casters)
            {
                cb.wind0 = DirectX::XMFLOAT4(wind->time, wind->prevTime,
                                             wind->windDirXZ.x, wind->windDirXZ.y);
                cb.wind1 = DirectX::XMFLOAT4(wind->swayAmplitude, wind->swayFrequency,
                                             wind->gustMul, wind->prevGustMul);
            }
            std::memcpy(dst, &cb, sizeof(cb));
        };
    { GPU_SCOPE(cl, ProfilerScopes::kVsmPageSetup);
    RecordComputeDispatch(renderer, cl, pageSetupMat_.get(), static_cast<UINT>(sizeof(SetupCB)),
        [&](std::uint8_t* dst) { writeSetupCB(dst, 0u); },
        // POSITIONAL: this list IS t0..t12 in order. groupLodMega (t9) is static region 0;
        // groupLodOverride (t10) is per-frame -- it is rewritten every frame by RefreshChunkGroupLods.
        // t11 (S5b.2, pass B's counts) is a placeholder in pass A: the shader reads it only under gPassB.
        // t12 (plan S9e) = the render slot's per-view records. t13 (Tessy N3) = the clusters per virtual group,
        // a placeholder unless the buckets are diverted this frame (the shader reads it only then).
        { physOwnerSrv_, rung0ArgsSrv_, boundsSrv, casterGroupSrv, physOwnerPrevSrv_, casterMetaSrv,
          pageGroupCountSrv_, perGroupSrv, pageScatterDynSrv_,
          gpuScene->GroupLodMegaSrv(), gpuScene->GroupLodOverrideSrv(f), pageGroupCountSrv_, viewsSrv,
          dec.tessy ? gpuScene->TessyVgSrv() : physOwnerSrv_ },
        // u4 = the compacted-args counter. Its descriptor must be valid even when compaction is off
        // (the root signature declares the range); the shader only touches it when gCompactArgs != 0,
        // so a stand-in on the OOM path is never read. u5/u6 (Tessy N3): the runs and the counters, stand-ins
        // under the same rule (gTessy's bits say which the shader touches).
        { pageDrawArgsUav_, pageProjUav_, pageVisibleListUav_, perPageDirtyUav_,
          pageArgCountUav_.ptr != 0 ? pageArgCountUav_ : perPageDirtyUav_,
          dec.tessy ? tessy_.tessyRunsUav_ : perPageDirtyUav_, dec.tessyStats ? tessy_.tessyStatsUav_ : perPageDirtyUav_, requests_.Uav(), allocator_.PageDetailUav() },
        D3D12_GPU_DESCRIPTOR_HANDLE{},
        vsm::kPoolPageCount, 1,
        pageDrawArgs_.Get());
    renderer->UAVBarrier(cl, pageProj_.Get());
    renderer->UAVBarrier(cl, pageVisibleList_.Get());
    } // end VsmPageRender.Setup scope

    // Tessy N3: the cluster cull of the runs the setup just appended -- before the consume point, so it reads the
    // runs, the list and the projections through the UAVs they were written with (tessy_vsm_cull_cs.hlsl).
    if (dec.tessy)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmTessyCull);
        renderer->UAVBarrier(cl, tessy_.tessyRuns_.Get());
        renderer->UAVBarrier(cl, tessy_.tessyStats_.Get());
        struct CullCB
        {
            std::uint32_t runCap, groups, windPad, validate, msCull, msMeshlets;
            std::uint32_t dagOn;  // N7c: the cluster DAG's cut on clipmap pages
            float dagTexels;      // ...the shadow texels a cluster's error may span (x the page's texel size in metres)
            std::uint32_t rectCull; // tessy.clusterCull: a cluster that holds no texel centre of its page goes
            std::uint32_t dagCamCut; // tessy.vsmCameraCut: a clipmap page cuts the DAG with the camera's eye ...
            float dagNear;           // ... floored at this distance (the camera row's, GpuScene)
            std::uint32_t padDag;
            float dagCam[4];         // ... and threshold (GpuScene::TessyDagCamThisFrame), a 16-byte row of its own
        };
        static_assert(offsetof(CullCB, dagCam) == 48, "tessy_vsm_cull_cs.hlsl CullCB: gDagCam starts a 16-byte row");
        RecordComputeDispatch(renderer, cl, tessy_.tessyCullMat_.get(), static_cast<UINT>(sizeof(CullCB)),
            [&](std::uint8_t* dst)
            {
                const CullCB c{ VsmPageTessy::kTessyRunCap, VsmPageTessy::kTessyCullGroups, std::min(tessy::g_vsmWindPad, 2u),
                                tessy::g_vsmValidate ? 1u : 0u, dec.tessyMsCull, dec.tessyMs ? 1u : 0u,
                                dec.tessyLod ? 1u : 0u, tessy::g_lodShadowTexels, tessy::g_clusterCull ? 1u : 0u,
                                dec.tessyLodCamCut ? 1u : 0u, 0.01f, 0u,
                                { dec.tessyDagCam[0], dec.tessyDagCam[1], dec.tessyDagCam[2], dec.tessyDagCam[3] } };
                std::memcpy(dst, &c, sizeof(c));
            },
            // t4/t5: the mega buffers, read only by the pad's validator (tessy.validate); t6-t8 the DAG (N7c).
            { gpuScene->InstanceReadSrv(f), gpuScene->TessyClusterSrv(), gpuScene->TessyVgSrv(),
              gpuScene->GroupLodMegaSrv(), gpuScene->MegaVertexRawSrv(), gpuScene->MegaIndexSrv(),
              gpuScene->TessyClusterLodSrv(), gpuScene->TessyDagGroupSrv(), gpuScene->TessyDagLevelSrv(),
              gpuScene->TessyDagSphereSrv() },
            { tessy_.tessyRunsUav_, pageVisibleListUav_, pageProjUav_, tessy_.tessyVisibleUav_, tessy_.tessyStatsUav_ },
            D3D12_GPU_DESCRIPTOR_HANDLE{},
            VsmPageTessy::kTessyCullGroups * kComputeDispatchGroupSize, kComputeDispatchGroupSize, // numthreads(8, 8): one group per slot
            tessy_.tessyVisible_.Get());
        renderer->UAVBarrier(cl, tessy_.tessyStats_.Get());
        // N6: the count -> DispatchMesh's (x, y, 1) at TessyStats bytes 80..91, and the last row's tail marked dead.
        if (dec.tessyMs)
        {
            RecordComputeDispatch(renderer, cl, tessy_.tessyMsArgsMat_.get(), {}, { tessy_.tessyStatsUav_, tessy_.tessyVisibleUav_ },
                                  D3D12_GPU_DESCRIPTOR_HANDLE{}, 1u, 1u, tessy_.tessyStats_.Get());
            renderer->UAVBarrier(cl, tessy_.tessyVisible_.Get());
        }
    }

    // Page cache: after the setup has READ physOwnerPrev, snapshot this frame's physOwner into it for
    // next frame's new-page detection, and make the dirty bits readable by the gated clear (VS SRV).
    if (caching)
    {
        renderer->UAVBarrier(cl, perPageDirty_.Get());
        // Two markers around the copy — the split-point declaration guarantees physOwnerPrev is
        // still COPY_DEST while the copy records (see PrepareRenderPass).
        renderer->EmitPoint(cl, dec.pointCacheCopy);
        cl->CopyBufferRegion(physOwnerPrev_.Get(), 0, allocator_.PhysOwner(), 0,
                             static_cast<UINT64>(vsm::kPoolPageCount) * sizeof(std::uint32_t));
        renderer->EmitPoint(cl, dec.pointCacheRead);
        cacheWarmup_ = false; // physOwnerPrev_ now holds this frame's owners -> new-page detect valid next frame
    }

    // Resident-set for the draw LOOP (opt-in, g_residentIterOnly): read this ring slot's
    // kFrameCount-old physOwner snapshot (owner != INVALID was resident; skip the rest — the ~free
    // pages are what make the full-pool loop expensive). Then snapshot THIS frame's physOwner for
    // kFrameCount frames later. ON by default (the CPU saving is worth the artifact); OFF →
    // residentSet null → iterate the whole pool (no snapshot latency, no motion flicker).
    // The single-draw path skips this entirely: it issues no per-page CPU work to skip, so there is
    // nothing for a stale snapshot to get wrong — that is the artifact this whole path buys back.
    const std::uint32_t* residentSet = nullptr;
    if (!singleDraw && vsm::g_residentIterOnly && residentReadback_[f])
    {
        residentSet = residentReadbackValid_[f] ? residentReadbackPtr_[f] : nullptr;
        // physOwner is already in its combined NPS|COPY_SOURCE read state from the base point —
        // the old named Transition here was an idempotent re-assert the compile never barriers.
        cl->CopyBufferRegion(residentReadback_[f].Get(), 0, allocator_.PhysOwner(), 0,
                             static_cast<UINT64>(vsm::kPoolPageCount) * sizeof(std::uint32_t));
        residentReadbackValid_[f] = true;
    }

    // Consume: args -> INDIRECT_ARGUMENT, per-page list -> per-instance stream, and the projection
    // -> a VS SRV on the single-draw path (the VSM_PAGE shader reads it as StructuredBuffer<float4>)
    // or a per-page root CBV on the loop path.
    // One marker for the whole consume point: args -> INDIRECT_ARGUMENT, the projection/list to
    // their COMBINED read states (union keeps g_pageDrawSingle runtime-flippable against the
    // canonical table), and the pool back to DEPTH_WRITE (the light passes' declared reads leave
    // it in SRV). With the page cache the later clear is GATED to dirty pages; without it the
    // whole pool is cleared.
    renderer->EmitPoint(cl, dec.pointConsume);
    // Tessy N0/N3: the counters are final here (setup and cull are behind the point) -- out to this slot's readback.
    if (dec.tessyStats && tessy_.tessyReadback_[f])
    {
        cl->CopyBufferRegion(tessy_.tessyReadback_[f].Get(), 0, tessy_.tessyStats_.Get(), 0, VsmPageTessy::kTessyStatsUints * sizeof(std::uint32_t));
    }
    cl->OMSetRenderTargets(0, nullptr, FALSE, &poolDsv_);
    if (caching)
    {
        // One instance per pool page under a full-pool viewport; the VS emits a z=1.0 cell quad for a
        // dirty page (PerPageDirty) and a clipped degenerate for a clean one. Overwrites only dirty cells.
        D3D12_VIEWPORT fullVp{ 0.0f, 0.0f, static_cast<float>(vsm::kPoolTexelsX), static_cast<float>(vsm::kPoolTexelsY), 0.0f, 1.0f };
        D3D12_RECT fullSc{ 0, 0, static_cast<LONG>(vsm::kPoolTexelsX), static_cast<LONG>(vsm::kPoolTexelsY) };
        cl->RSSetViewports(1, &fullVp);
        cl->RSSetScissorRects(1, &fullSc);
        auto clearHandle = renderer->GetRenderContextPool()->Acquire();
        RenderContext& cctx = clearHandle.ref();
        cctx.srvTable[0] = renderer->StageSrvUavTable({ perPageDirtySrv_ }).gpu;
        pageClearMat_->Bind(cl, cctx, false);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        cl->DrawInstanced(4u, vsm::kPoolPageCount, 0u, 0u);
        render::g_renderStats.AddDraw(6u, vsm::kPoolPageCount); // a 4-vertex strip is two triangles
    }
    else
    {
        cl->ClearDepthStencilView(poolDsv_, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    }

    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    const bool maskedActive = gpuScene->Draws().MaskedShadowsActive();
    if (singleDraw)
    {
        // ONE table based at t0. The VSM_PAGE root signature folds what the loop path splits across
        // t0 and t3, because Material::Bind keys tables by their base register and silently drops any
        // base >= RenderContext::kMaxBindings (4 when this was written, 8 since Part E) — a second
        // table past it would never be bound.
        // Only the descriptors actually used are staged (pageProj sits BEFORE the albedos precisely
        // so the unused albedo slots of the 20-wide range need no dummy descriptors), matching what
        // the loop path already does with its 16-wide albedo range.
        // ctx.cbv[1] stays UNSET on purpose: this permutation has no CBV(b1) at all, and pageProj_ is
        // held in NON_PIXEL_SHADER_RESOURCE here — binding it as a root CBV would contradict that.
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 20> tbl{};
        size_t n = 0;
        tbl[n++] = gpuScene->InstanceReadSrv(f);   // t0
        if (maskedActive)
        {
            tbl[n++] = gpuScene->CasterGroupSrv(); // t1
            tbl[n++] = gpuScene->Draws().GroupMaskSrv();   // t2
            tbl[n++] = pageProjSrv_;                // t3
            if (!gpuScene->Draws().MaskedShadowsBindless()) // A6: the bindless PSO reads albedos by heap index
            {
                const std::uint32_t albedos = gpuScene->Draws().MaskedAlbedoCount();
                const auto& src = gpuScene->Draws().MaskedAlbedoSrvs();
                for (std::uint32_t a = 0; a < albedos && n < tbl.size(); ++a) { tbl[n++] = src[a]; } // t4..
            }
        }
        else
        {
            tbl[n++] = pageProjSrv_;                // t1
        }
        ctx.srvTable[0] = renderer->StageSrvUavTable(tbl, n).gpu;
    }
    else if (maskedActive)
    {
        ctx.cbv[1] = pageProj_->GetGPUVirtualAddress(); // initial b1 (overridden per page below)
        // C2: masked PSO — t0..t2 = instances + casterGroup + groupMask, t3.. = masked albedos.
        ctx.srvTable[0] = renderer->StageSrvUavTable({ gpuScene->InstanceReadSrv(f),
                                                       gpuScene->CasterGroupSrv(),
                                                       gpuScene->Draws().GroupMaskSrv() }).gpu;
        if (!gpuScene->Draws().MaskedShadowsBindless()) // A6: no albedo table on the bindless PSO
        {
            ctx.srvTable[3] = renderer->StageSrvUavTable(gpuScene->Draws().MaskedAlbedoSrvs(),
                                                         gpuScene->Draws().MaskedAlbedoCount()).gpu;
        }
    }
    else
    {
        ctx.cbv[1] = pageProj_->GetGPUVirtualAddress(); // initial b1 (overridden per page below)
        ctx.srvTable[0] = renderer->StageSrvUavTable({ gpuScene->InstanceReadSrv(f) }).gpu; // unified copy (Step 2), else ring
    }

    // WHERE THIS PASS'S TIME IS *NOT* (measured 2026-07-30 on the 610-palm grove; raster = the pass
    // minus its Setup/Scatter sub-scopes, baseline 1.083 ms). Each of these was tried by deleting the
    // work outright, so the numbers are hard ceilings, not estimates:
    //   - masked alpha texture fetch removed entirely .... 1.079  (free)
    //   - wind sway removed from the shadow VS ........... 1.073  (free)
    //   - whole-pool depth clear skipped ................. 1.086  (free)
    //   - opaque/masked PSO split (opaque gets the null-PS
    //     depth fast path + CULL_BACK) ................... 1.11 ms and CPU 0.137 -> 0.23  (REGRESSION)
    // So there is nothing left to shave in the shaders, the sampler, or the clear: the cost is the raw
    // rasterization of thin alpha-card foliage into the pages (triangle setup + quad coverage + depth),
    // multiplied by how many pages each caster overlaps. The ONLY levers that move it are reducing
    // geometry x pages: coarser caster LOD (render::g_shadowLodBias, ~-28% at max) and a coarser
    // resolution LOD bias (fewer, coarser pages). Do not spend time on a "cheaper masked shader".
    (singleDraw ? pageMat : indirectMat)->Bind(cl, ctx, false);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Per-instance stream = the per-PAGE visible list (the setup culled each page's casters into its
    // own slice). Each draw's StartInstanceLocation (baked per page/group by the setup) offsets into it.
    D3D12_VERTEX_BUFFER_VIEW visVBV{};
    visVBV.BufferLocation = pageVisibleList_->GetGPUVirtualAddress();
    visVBV.SizeInBytes = static_cast<UINT>(pageVisibleList_->GetDesc().Width);
    visVBV.StrideInBytes = sizeof(std::uint32_t);
    cl->IASetVertexBuffers(1, 1, &visVBV);

    // Mega path: bind the consolidated caster VB/IB ONCE (the per-group offsets were baked into the
    // args by the setup shader), so each page is a single ExecuteIndirect(maxCount=groups).
    if (useMega)
    {
        D3D12_VERTEX_BUFFER_VIEW vbv{};
        vbv.BufferLocation = gpuScene->MegaVertexBuffer()->GetGPUVirtualAddress();
        vbv.SizeInBytes = gpuScene->MegaVertexBytes();
        vbv.StrideInBytes = gpuScene->MegaStride();
        cl->IASetVertexBuffers(0, 1, &vbv);
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = gpuScene->MegaIndexBuffer()->GetGPUVirtualAddress();
        ibv.SizeInBytes = gpuScene->MegaIndexBytes();
        ibv.Format = gpuScene->MegaIndexFormat();
        cl->IASetIndexBuffer(&ibv);
    }

    if (singleDraw)
    {
        // ONE ExecuteIndirect over every (page, group) record — the args are already laid out
        // contiguously as [page][group], so this reads them unchanged with argOffset 0. The per-page
        // viewport became a clip-space scale/bias in the VS and the per-page scissor became the four
        // SV_ClipDistance page borders, so a single full-pool viewport serves all 1024 cells.
        //
        // Free and clean pages carry InstanceCount = 0, written by the setup CS THIS frame, so they
        // cost nothing AND cannot be stale — which is exactly what removes the g_residentIterOnly
        // blink: there is no longer any CPU-side skip for a kFrameCount-old snapshot to get wrong.
        D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(vsm::kPoolTexelsX), static_cast<float>(vsm::kPoolTexelsY), 0.0f, 1.0f };
        D3D12_RECT     sc{ 0, 0, static_cast<LONG>(vsm::kPoolTexelsX), static_cast<LONG>(vsm::kPoolTexelsY) };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        // With compaction the counter caps the walk at the records actually appended (a few hundred
        // instead of pages x groups); maxCount stays the buffer capacity, which is what D3D12 clamps
        // the counter against. Without it, every fixed-layout record is walked and the empty ones are
        // zero-instance no-ops.
        renderer->ExecuteIndirect(cl, sig, vsm::kPoolPageCount * groups * render::kMaxShadowLods,
                                  pageDrawArgs_.Get(), 0,
                                  compactArgs ? pageArgCount_.Get() : nullptr, 0);
        // Tessy N3: the surviving clusters into the same pages -- one DrawInstanced(128 * 3, N) whose args the cull
        // counted (TessyStats bytes 0..15). Same viewport and target; its own PSO and table (VSM_PAGE's with the
        // cluster inputs after PageProj), its own context, so pass B below re-binds the page PSO from `ctx` unchanged.
        if (dec.tessy)
        {
            GPU_SCOPE(cl, ProfilerScopes::kVsmTessyDraw);
            // N6: the mesh shader twin takes the same table; its args are TessyStats bytes 80..91 (tessy_ms_args_cs).
            Material* tessyMat = dec.tessyMs ? gpuScene->Draws().IndirectShadowTessyMeshMaterial()
                                             : gpuScene->Draws().IndirectShadowTessyMaterial();
            auto tessyHandle = renderer->GetRenderContextPool()->Acquire();
            RenderContext& tctx = tessyHandle.ref();
            std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 27> tbl{};
            size_t n = 0;
            tbl[n++] = gpuScene->InstanceReadSrv(f);   // t0
            if (maskedActive)
            {
                tbl[n++] = gpuScene->CasterGroupSrv(); // t1
                tbl[n++] = gpuScene->Draws().GroupMaskSrv();   // t2
            }
            tbl[n++] = pageProjSrv_;                    // t3 masked / t1
            tbl[n++] = tessy_.tessyVisibleSrv_;
            tbl[n++] = gpuScene->MegaVertexRawSrv();
            tbl[n++] = gpuScene->MegaIndexSrv();
            tbl[n++] = gpuScene->TessyClusterSrv();
            tbl[n++] = gpuScene->TessyMeshletSrv();
            tbl[n++] = gpuScene->TessyClusterVertsSrv();
            tbl[n++] = gpuScene->TessyClusterTrisSrv();
            if (maskedActive && !gpuScene->Draws().MaskedShadowsBindless())
            {
                const std::uint32_t albedos = gpuScene->Draws().MaskedAlbedoCount();
                const auto& src = gpuScene->Draws().MaskedAlbedoSrvs();
                for (std::uint32_t a = 0; a < albedos && n < tbl.size(); ++a) { tbl[n++] = src[a]; } // t11..
            }
            tctx.srvTable[0] = renderer->StageSrvUavTable(tbl, n).gpu;
            tessyMat->Bind(cl, tctx, false);
            if (dec.tessyMs)
            {
                renderer->ExecuteIndirect(cl, renderer->RhiDevice().DispatchMeshCommandSignature(), 1, tessy_.tessyStats_.Get(), 80, nullptr, 0);
            }
            else
            {
                cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                renderer->ExecuteIndirect(cl, renderer->RhiDevice().DrawCommandSignature(), 1, tessy_.tessyStats_.Get(), 0, nullptr, 0);
            }
        }
        if (dec.hzb)
        {
            RecordHzbPassB(renderer, cl, gpuScene, viewsSrv, dec, sig, pageMat, ctx,
                           static_cast<UINT>(sizeof(SetupCB)), writeSetupCB);
        }
        return;
    }

    const auto& groupMeshes = gpuScene->GroupMeshes();
    const D3D12_GPU_VIRTUAL_ADDRESS projVA = pageProj_->GetGPUVirtualAddress();
    const UINT64 argStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    for (std::uint32_t p = 0; p < vsm::kPoolPageCount; ++p)
    {
        if (residentSet && residentSet[p] == 0xFFFFFFFFu) { continue; } // free page (stale snapshot) -> skip
        const UINT gx = p % vsm::kPoolPagesX;
        const UINT gy = p / vsm::kPoolPagesX;
        const float ox = static_cast<float>(gx * vsm::kPageSize);
        const float oy = static_cast<float>(gy * vsm::kPageSize);
        D3D12_VIEWPORT vp{ ox, oy, static_cast<float>(vsm::kPageSize), static_cast<float>(vsm::kPageSize), 0.0f, 1.0f };
        D3D12_RECT sc{ static_cast<LONG>(ox), static_cast<LONG>(oy),
                       static_cast<LONG>(ox) + static_cast<LONG>(vsm::kPageSize),
                       static_cast<LONG>(oy) + static_cast<LONG>(vsm::kPageSize) };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->SetGraphicsRootConstantBufferView(0, projVA + static_cast<UINT64>(p) * 256u); // b1 = this page's projection

        if (useMega)
        {
            // All of this page's args are contiguous (one per VIRTUAL group = group x LOD
            // bucket); empty buckets draw 0 instances (no-op).
            const UINT64 argOff = static_cast<UINT64>(p) * groups * render::kMaxShadowLods * argStride;
            renderer->ExecuteIndirect(cl, sig, groups * render::kMaxShadowLods,
                                      pageDrawArgs_.Get(), argOff, nullptr, 0);
            continue;
        }

        // Fallback (heterogeneous meshes): bind + draw per (mesh-group, LOD bucket) -- the
        // per-mesh IB is what varies per bucket here, so each bucket is its own bind + draw.
        // Empty buckets carry InstanceCount 0 and draw nothing.
        for (std::uint32_t g = 0; g < groups; ++g)
        {
            const Mesh* mesh = (g < groupMeshes.size()) ? groupMeshes[g] : nullptr;
            if (!mesh) { continue; }
            ID3D12Resource* vb = mesh->GetVertexBufferResource();
            if (!vb) { continue; }
            D3D12_VERTEX_BUFFER_VIEW vbv{};
            vbv.BufferLocation = vb->GetGPUVirtualAddress();
            vbv.SizeInBytes = static_cast<UINT>(vb->GetDesc().Width);
            vbv.StrideInBytes = mesh->GetVertexStride();
            cl->IASetVertexBuffers(0, 1, &vbv);
            for (std::uint32_t lod = 0; lod < render::kMaxShadowLods; ++lod)
            {
                ID3D12Resource* ib = mesh->GetLodIndexBufferResource(
                    (g < gpuScene->StaticGroupCount()) ? mesh->ClampExplicitLod(lod) : 0u);
                if (!ib) { continue; }
                D3D12_INDEX_BUFFER_VIEW ibv{};
                ibv.BufferLocation = ib->GetGPUVirtualAddress();
                ibv.SizeInBytes = static_cast<UINT>(ib->GetDesc().Width);
                ibv.Format = mesh->GetIndexFormat();
                cl->IASetIndexBuffer(&ibv);
                const UINT64 argOff = static_cast<UINT64>(
                    (p * groups + g) * render::kMaxShadowLods + lod) * argStride;
                renderer->ExecuteIndirect(cl, sig, 1, pageDrawArgs_.Get(), argOff, nullptr, 0);
            }
        }
    }
}

// Occlusion plan S5b.2, after pass A's single draw: the pool pyramid from the pages pass A
// rendered, the deferred pairs retested against it (survivors appended after pass A's list
// entries), pass B's args from the post cull's counts, pass B into the same pages, the counters
// out to the readout. Same command list, same viewport/targets/streams as pass A -- only the
// graphics PSO has to be re-bound after the compute dispatches in between. Every point the
// builder declared is emitted whatever the data says.
void VirtualShadowMap::RecordHzbPassB(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
    D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv, const PageRenderDecisions& dec,
    ID3D12CommandSignature* sig, Material* pageMat, RenderContext& ctx, UINT setupCbSize,
    const std::function<void(std::uint8_t*, std::uint32_t)>& writeSetupCB)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t groups = gpuScene->MeshGroupCount();
    const std::uint32_t activeCasters = gpuScene->ActiveCasterCount();
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    constexpr std::uint32_t kLods = render::kMaxShadowLods;

    // 1. The pyramid: one 16x16 group per physical page, dirty pages only (all resident + the
    //    free ones zeroed on a full build).
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmHzbBuild);
        renderer->EmitPoint(cl, dec.pointHzbBuild);
        struct BuildCB { std::uint32_t full, p0, p1, p2; };
        auto cb = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(BuildCB)), render::kConstantBufferAlignment);
        if (cb.cpu)
        {
            const BuildCB c{ dec.hzbFull ? 1u : 0u, 0u, 0u, 0u };
            std::memcpy(cb.cpu, &c, sizeof(c));
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ poolSrv_, physOwnerSrv_, perPageDirtySrv_ }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ hzbMipUav_[0], hzbMipUav_[1], hzbMipUav_[2], hzbMipUav_[3],
                                                          hzbMipUav_[4], hzbMipUav_[5], hzbMipUav_[6] }).gpu;
            rc.samplerTable[0] = noSampler;
            hzbBuildMat_->Bind(cl, rc);
            cl->Dispatch(vsm::kPoolPagesX, vsm::kPoolPagesY, 1); // numthreads(16,16,1) = one page
            renderer->UAVBarrier(cl, vsmHzb_.Get());
        }
    }

    // 2. The deferred pairs against it, then pass B's args from the counts they produced.
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmHzbPost);
        renderer->EmitPoint(cl, dec.pointHzbPost);
        struct PostCB
        {
            std::uint32_t numCasters, numGroups, numLevels, pageIdShift;
            std::uint32_t perInstanceLod, deferredCap, pad0, pad1;
        };
        const D3D12_CPU_DESCRIPTOR_HANDLE boundsSrv = gpuScene->UnifiedBoundsSrv(f);
        RecordComputeDispatch(renderer, cl, hzbPostMat_.get(), static_cast<UINT>(sizeof(PostCB)),
            [&](std::uint8_t* dst)
            {
                PostCB c{};
                c.numCasters = activeCasters;
                c.numGroups = groups;
                c.numLevels = vsm::kNumClipmapLevels;
                c.pageIdShift = vsm::kPageIdShift; // single draw is a precondition of dec.hzb
                c.perInstanceLod = vsm::g_perInstanceCasterLod ? 1u : 0u;
                c.deferredCap = deferredCap_;
                std::memcpy(dst, &c, sizeof(c));
            },
            // t10 (plan S9e): the render slot -- this frame's matrices and the scatter's LODs, by view.
            { boundsSrv, gpuScene->CasterGroupSrv(), gpuScene->CasterMetaSrv(f), pageTableSrv_, gpuScene->PerGroupSrv(),
              gpuScene->CasterLodSrv(f), deferredPairsSrv_, pageGroupCountSrv_, perPageDirtySrv_, hzbSrv_, viewsSrv },
            { pageGroupCountBUav_, pageVisibleListUav_, hzbCountersUav_ },
            noSampler,
            deferredCap_, 1,
            pageVisibleList_.Get());
        renderer->UAVBarrier(cl, pageGroupCountB_.Get());
        renderer->UAVBarrier(cl, hzbCounters_.Get());

        renderer->EmitPoint(cl, dec.pointSetupB);
        if (dec.compactArgs)
        {
            const UINT zero[4] = { 0u, 0u, 0u, 0u };
            cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ pageArgCountBUav_ }).gpu,
                                             pageArgCountBUav_, pageArgCountB_.Get(), zero, 0, nullptr);
            renderer->UAVBarrier(cl, pageArgCountB_.Get());
        }
        // The setup in pass-B mode: the same constants but `passB`, t11 = pass B's counts, u0/u4 =
        // pass B's args + counter. t1 (Rung 0 args, never read by this shader) and u1/u2 (the
        // projections and the list, written by pass A only) get placeholders: those resources are
        // in their draw states now, and a table may not hold a hole. Tessy's t13 / u5 / u6 likewise: pass B neither
        // diverts nor counts (writeSetupCB leaves gTessy 0 for it).
        RecordComputeDispatch(renderer, cl, pageSetupMat_.get(), setupCbSize,
            [&](std::uint8_t* dst) { writeSetupCB(dst, 1u); },
            { physOwnerSrv_, physOwnerSrv_, boundsSrv, gpuScene->CasterGroupSrv(), physOwnerPrevSrv_, gpuScene->CasterMetaSrv(f),
              pageGroupCountSrv_, gpuScene->PerGroupSrv(), pageScatterDynSrv_,
              gpuScene->GroupLodMegaSrv(), gpuScene->GroupLodOverrideSrv(f), pageGroupCountBSrv_, viewsSrv, physOwnerSrv_ },
            { pageDrawArgsBUav_, perPageDirtyUav_, perPageDirtyUav_, perPageDirtyUav_,
              dec.compactArgs ? pageArgCountBUav_ : perPageDirtyUav_, perPageDirtyUav_, perPageDirtyUav_, requests_.Uav(), allocator_.PageDetailUav() },
            noSampler,
            vsm::kPoolPageCount, 1,
            pageDrawArgsB_.Get());
    }

    // 3. Pass B: the survivors into the same pages. Viewport, scissor, targets and both vertex
    //    streams are still pass A's; only the PSO (replaced by the compute dispatches) is re-bound.
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmPageDrawB);
        renderer->EmitPoint(cl, dec.pointDrawB);
        pageMat->Bind(cl, ctx, false);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        renderer->ExecuteIndirect(cl, sig, vsm::kPoolPageCount * groups * kLods,
                                  pageDrawArgsB_.Get(), 0,
                                  dec.compactArgs ? pageArgCountB_.Get() : nullptr, 0);
        if (hzbReadback_[f])
        {
            cl->CopyBufferRegion(hzbReadback_[f].Get(), 0, hzbCounters_.Get(), 0, 4u * sizeof(std::uint32_t));
        }
        renderer->EmitPoint(cl, dec.pointHzbRestore);
    }
}
