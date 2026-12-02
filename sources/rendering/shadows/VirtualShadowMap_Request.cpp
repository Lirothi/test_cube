// VirtualShadowMap: the page requests -- the request pass (the pages the frame's pixels need), its debug readback.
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

VirtualShadowMap::PageRequestPoints VirtualShadowMap::PrepareRequestPass(
    RenderGraphPassContext& ctx) const
{
    // pass-flow S3c: declares in body order AND captures each point's absolute index — the
    // record bodies emit these as EmitPoint markers. The AddPass2 builder has already gated on
    // VsmActive/IsAllocated and registered the camera-depth read into the CURRENT point, which
    // is why `base` is captured before the first Use here.
    PageRequestPoints pts;
    pts.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(requests_.Buffer(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.NextPoint();
    pts.alloc = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(pageTable_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(physOwner_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(physLastFrame_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(freeList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(needsRender_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(levelBounds_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageDetail_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // The free list reads the last render's per-page verdict (a page redrawn for nobody goes).
    if (perPageDirty_) { ctx.Use(perPageDirty_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    // Plan S10c: the page remap moves last frame's owners too (the render pass declares it back to a read).
    pts.remap = remapPending_;
    pts.pan = panPending_;
    pts.clipmapPan = clipmapPan_;
    if (pts.remap) { pts.viewRemap = viewRemap_; }
    if (pts.remap || pts.pan) { ctx.Use(physOwnerPrev_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    // Plan S10e: the counters into this frame's readback slot after the allocation, every frame, and back.
    pts.counters = ctx.renderer && ctx.renderer->GetCurrentFrameIndex() < render::kFrameCount &&
                   countersReadback_[ctx.renderer->GetCurrentFrameIndex()] != nullptr;
    if (pts.counters)
    {
        ctx.NextPoint();
        pts.countersCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        ctx.NextPoint();
        pts.countersRestore = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    // The debug readback runs on exactly one frame; the decision is taken HERE and travels in
    // `pts.readback`, so declaration and record cannot evaluate it twice.
    pts.readback = requests_.WillRecordDebugReadback(ctx.renderer);
    if (!pts.readback) { return pts; }
    ctx.NextPoint();
    pts.readbackCopy = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(requests_.Buffer(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.Use(physOwner_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
    // ...and back to canonical — RecordDebugReadback no longer parks them in COPY_SOURCE.
    ctx.NextPoint();
    pts.readbackRestore = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(requests_.Buffer(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(physOwner_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
    return pts;
}

void VirtualShadowMap::RecordPageRequest(Renderer* renderer, ID3D12GraphicsCommandList* cl,
    const vsm::PageRequestConstants& constants, const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const PageRequestPoints& pts, D3D12_CPU_DESCRIPTOR_HANDLE depthSrv, D3D12_CPU_DESCRIPTOR_HANDLE gb1Srv,
    D3D12_CPU_DESCRIPTOR_HANDLE gbAuxSrv, UINT screenW, UINT screenH, const GpuScene* gpuScene)
{
    if (!renderer || !cl || !IsAllocated() || !views) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }

    // Plan S9e: this frame's request slot -- the views, and on a remap frame every view's remap (a parking spot sits
    // past the active views), which RecordPageAllocate's remap reads from the same slot: written before anything here
    // can bail, so the remap never reads a slot kFrameCount frames old.
    viewCount = std::min(viewCount, views_);
    const bool remap = pts.remap && pts.viewRemap.size() >= views_;
    const D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv = WriteViewData(f * 2u, (remap || pts.pan) ? views_ : viewCount,
        [&](std::uint32_t i, vsm::ViewGpuData& r)
        {
            if (i < viewCount)
            {
                r.viewProj = views[i].viewProj;
                r.params = views[i].params;
                r.cull = views[i].cull;
                r.mip = views[i].mip;
            }
            if (remap) { r.bits.w = pts.viewRemap[i]; }
            if (pts.pan && vsm::IsClipmapView(i)) { r.bits.z = pts.clipmapPan[i - vsm::kClipmapFirstView]; }
        });
    if (viewsSrv.ptr == 0 || depthSrv.ptr == 0 || screenW == 0 || screenH == 0) { return; }
    requests_.Record(renderer, cl, constants, viewCount, viewsSrv, depthSrv, gb1Srv, gbAuxSrv, screenW, screenH, gpuScene,
                     RequestLayout()); // R20.1: the clear, the water mask, the marks
}

void VirtualShadowMap::PollPageRequestDebug(Renderer* renderer)
{
    // R20.1: the sample, the stats and the session-log line are the requests' (VsmPageRequests::Poll); Tessy's line
    // rides the same throttle, after it.
    if (!requests_.Poll(renderer, RequestLayout(), views_)) { return; }
    char buf[384];
    // Tessy N0/N3 on the same throttle: the (page, caster) pairs and where they went (frame N - 3).
    const TessyStats& t = tessyStatsLast_;
    if (t.valid)
    {
        std::snprintf(buf, sizeof(buf),
            "[VSM] tessy %s | pairs whole %u (%u tris) | to clusters %u (%u tris whole) -> %u of %u clusters (%u tris) | lost %u clusters, %u runs.\n",
            t.tessyOn ? "on" : "off", t.wholePairs, t.wholeTris, t.tessyPairs, t.tessyWholeTris, t.clusters,
            t.clustersTested, t.clusterTris, t.clustersLost, t.runsLost);
        logging::WriteRaw(logging::LogLevel::Debug, logging::LogCategory::RenderShadow, buf);
    }
}
