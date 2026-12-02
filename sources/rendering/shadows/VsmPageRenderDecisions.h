#pragma once

// Architecture plan R20.3: VirtualShadowMap::PageRenderDecisions, verbatim, in a header of its own -- the page render's
// types (VsmPageTessy, ...) fill and read it, and VirtualShadowMap.h holds them. VirtualShadowMap keeps the name by
// alias (VirtualShadowMap::PageRenderDecisions).

#include <cstdint>
#include <vector>
#include <DirectXMath.h>

#include "rendering/shadows/VsmLayout.h" // vsm::kNumClipmapLevels

// Barrier plan D1.1 → pass-flow S3: the page-render path's runtime decisions, taken ONCE per
// frame by PrepareRenderPass and RETURNED to the caller — SceneRenderer's AddPass2 builder
// captures them into the record lambda, so Prepare and Record read the SAME values by
// construction (they used to travel through a class member, which is a bridge two code paths
// can still disagree over; a by-value capture cannot).
struct VsmPageRenderDecisions {
    bool caching = false;
    bool useMega = false;
    bool singleDraw = false;
    bool compactArgs = false;
    bool scatterActive = false;
    // S5: local views are in the scatter this frame (scatterActive AND g_scatterLocalViews).
    bool scatterLocals = false;
    std::uint32_t forceAll = 1u;
    // Clipmap levels below this wind-animate and wind-dirty; 0 = calm. See gWindDirtyMaxLevel.
    std::uint32_t windDirtyMaxLevel = 0u;
    // vsm.windPageMarks (gWindPageMarks): 1 = of those levels' pages the wind redraws only those a swaying caster marked
    // in the scatter; `windReach` = where the shadow VS's sway ends round the camera (m, the fade's end; huge when it
    // does not fade, 0 = the wind holds still: nothing marks), `windCams` = (camera x, z) this frame and last.
    std::uint32_t windPageMarks = 0u;
    float windReach = 0.0f;
    float windCams[4] = {};
    float windFadeCam[3] = {}; // the fade's centre this frame (gWindFade.xyz): the same camera the marks were made for
    // vsm.windSliceTexels: the clipmap levels that take the wind's pose this frame (bit per level; the others keep the
    // pose they took last), and per level the pose its pages are drawn with -- (time, prevTime, dirX, dirZ), (amp, freq,
    // gust, prevGust), (the fade's camera, its end) -- and the cameras its marks look round: (now, at its last take).
    std::uint32_t windTickMask = ~0u;
    DirectX::XMFLOAT4 windLevelPose[vsm::kNumClipmapLevels * 3] = {};
    DirectX::XMFLOAT4 windLevelCams[vsm::kNumClipmapLevels] = {};
    // Plan S10d: the views of distant lights, and of those the round robin redraws this frame (bit per view, 32 per
    // word; empty when there are none).
    std::vector<std::uint32_t> distantMask;
    std::vector<std::uint32_t> distantUpdate;
    // pass-flow S3b: the ABSOLUTE declaration indices of the pass's barrier points, captured
    // by PrepareRenderPass as it declares them. RecordPageRender emits each with an EmitPoint
    // marker — the record body names no resource and no state. Scatter/cache indices are only
    // meaningful when their decision above is true.
    std::uint32_t pointBase = 0;
    std::uint32_t pointScatterWrite = 0;
    std::uint32_t pointScatterRead = 0;
    std::uint32_t pointCacheCopy = 0; // physOwnerPrev -> COPY_DEST, BEFORE the snapshot copy
    std::uint32_t pointCacheRead = 0; // physOwnerPrev/perPageDirty -> NPS, AFTER the copy
    std::uint32_t pointConsume = 0;
    // S5b.2: the two-pass light occlusion runs this frame (scatter + single draw + PSOs +
    // buffers); `hzbPrevValid` = last frame's pyramid may be tested against (a render with a
    // build happened last frame, same allocation epoch); `hzbFull` = rebuild every resident
    // page and zero the free ones (first build / after a level switch).
    bool hzb = false;
    bool hzbPrevValid = false;
    bool hzbFull = false;
    std::uint32_t pointHzbBuild = 0;   // pool -> NPS, pyramid -> UAV, dirty bits -> NPS
    std::uint32_t pointHzbPost = 0;    // pyramid -> NPS, list/countsB/counters -> UAV, pairs -> NPS
    std::uint32_t pointSetupB = 0;     // countsB -> NPS, argsB/argCountB/dirty -> UAV
    std::uint32_t pointDrawB = 0;      // pool -> DEPTH_WRITE, argsB -> INDIRECT, list -> vertex, counters -> COPY_SOURCE
    std::uint32_t pointHzbRestore = 0; // counters -> UAV
    // Tessy N3: this frame the setup hands the buckets of groups with clusters to the cluster cull and the clusters
    // are drawn (tessy::g_vsm, the scatter + single draw, the tables, both PSOs). `tessyStats` = the counters exist
    // (cleared, counted and read back every frame, whatever `tessy` says: they are N0's pair counter too).
    bool tessy = false;
    bool tessyStats = false;
    const char* tessyOffReason = ""; // why tessy.vsm is on and `tessy` is not ("" otherwise)
    // Tessy N6: the clusters go through the mesh shader (tessy::g_vsmMeshShader, a mesh shader tier, its PSO, the
    // args pass, the DispatchMesh signature); false with `tessy` = the VS path. `tessyMsOffReason` says why not.
    bool tessyMs = false;
    const char* tessyMsOffReason = "";
    std::uint32_t tessyMsCull = 0; // tessy::g_vsmMsCull's bits (tessy_common.hlsli kTessyMsCull*), 0 off the MS path
    // Tessy N7c: the runs of groups with a cluster DAG on a clipmap page take the DAG's cut (tessy::g_lod).
    bool tessyLod = false;
    // ...and on a CLIPMAP page that cut is the camera's (tessy::g_vsmCameraCut, while the camera draws the DAG): the
    // caster draws the clusters its receiver drew, the same surface in every level. `tessyDagCam` = its eye and
    // threshold (GpuScene::CullDecisions::tessyDagCam). A local light's page keeps its own texels' cut.
    bool tessyLodCamCut = false;
    float tessyDagCam[4] = {};
};
