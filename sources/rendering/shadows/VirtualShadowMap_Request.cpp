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
    ctx.Use(requests_.requestBuffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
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
    pts.readback = WillRecordDebugReadback(ctx.renderer);
    if (!pts.readback) { return pts; }
    ctx.NextPoint();
    pts.readbackCopy = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(requests_.requestBuffer_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.Use(physOwner_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
    // ...and back to canonical — RecordDebugReadback no longer parks them in COPY_SOURCE.
    ctx.NextPoint();
    pts.readbackRestore = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(requests_.requestBuffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(allocCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(physOwner_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
    return pts;
}

// The exact gate RecordDebugReadback uses. Shared so Prepare and Record cannot drift apart —
// duplicating the condition is what makes over-registration creep back in.
bool VirtualShadowMap::WillRecordDebugReadback(Renderer* renderer) const
{
    return renderer != nullptr && requests_.debugReadbackState_ == 0 &&
           renderer->GetTotalFrameNumber() > render::kFrameCount;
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
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!requests_.pageRequestClearMat_ || !requests_.pageRequestMat_) { return; }
    vsm::PageRequestConstants cb = constants;
    cb.numViews = viewCount;

    // The request bitfield is UAV-written by both dispatches. pass-flow S3c: its barrier rides
    // the base point, emitted by the pass body's marker before this is called.

    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};

    // Clear last frame's marks by their summary, and the water's mask behind the bitfield; the buffer's first frame, all of it, in rows.
    {
        struct ClearCB { std::uint32_t fullWords, summaryBase, summaryWords, coarseBase, waterBase, waterWords, pad0, pad1; };
        const std::uint32_t bufferWords = RequestBufferWords();
        const ClearCB clear{ requests_.requestCleared_ ? 0u : bufferWords, SummaryRequestBase(), SummaryWords(), CoarseRequestBase(), RequestWords(), vsm::kWaterMaskWords, 0u, 0u };
        const std::uint32_t rowThreads = vsm::kClearRowGroups * 64u;
        const UINT clearWidth = requests_.requestCleared_ ? (std::max(SummaryWords(), vsm::kWaterMaskWords) + 63u) / 64u * kComputeDispatchGroupSize // the helper divides by 8
                                                : vsm::kClearRowGroups * kComputeDispatchGroupSize;
        const UINT clearHeight = requests_.requestCleared_ ? 1u : (bufferWords + rowThreads - 1u) / rowThreads * kComputeDispatchGroupSize;
        RecordComputeDispatch(renderer, cl, requests_.pageRequestClearMat_.get(), static_cast<UINT>(sizeof(ClearCB)),
            [&clear](std::uint8_t* dst) { std::memcpy(dst, &clear, sizeof(clear)); },
            {},
            { requests_.requestUav_ },
            noSampler,
            clearWidth, clearHeight,
            requests_.requestBuffer_.Get());
        requests_.requestCleared_ = true;
    }

    // The water's marks go only where a caster can shadow them: the mask behind the bitfield, this frame's boxes against
    // this frame's levels. The unified bounds are in their read state from Main_ShadowCull on (the page render reads them
    // the same way). No mask to read: every water pixel marks, as before.
    std::uint32_t waterMode = static_cast<std::uint32_t>(std::clamp(vsm::g_waterCasterMask, 0, 2));
    if (constants.waterPlane.x != 0.0f && waterMode == 1u)
    {
        const D3D12_CPU_DESCRIPTOR_HANDLE boundsSrv = gpuScene ? gpuScene->UnifiedBoundsSrv(f) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const D3D12_CPU_DESCRIPTOR_HANDLE metaSrv = gpuScene ? gpuScene->CasterMetaSrv(f) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const std::uint32_t casters = gpuScene ? gpuScene->ActiveCasterCount() : 0u;
        if (requests_.waterMaskMat_ && requests_.waterMaskMat_->GetPipelineState() && boundsSrv.ptr != 0 && metaSrv.ptr != 0)
        {
            struct WaterMaskCB {
                // shaders/shared/vsm_water_mask.h (architecture plan R5.3): the fields, once for HLSL and C++.
                using uint = shader_shared::uint;
                VSM_WATER_MASK_FIELDS
            };
            const WaterMaskCB maskCb{ casters, viewCount, RequestWords(), vsm::kWaterMaskMargin };
            if (casters > 0u)
            {
                GPU_SCOPE(cl, ProfilerScopes::kVsmWaterMask);
                RecordComputeDispatch(renderer, cl, requests_.waterMaskMat_.get(), static_cast<UINT>(sizeof(WaterMaskCB)),
                    [&maskCb](std::uint8_t* dst) { std::memcpy(dst, &maskCb, sizeof(maskCb)); },
                    { boundsSrv, metaSrv, viewsSrv },
                    { requests_.requestUav_ },
                    noSampler,
                    ((casters + 63u) / 64u) * kComputeDispatchGroupSize, 1, // the helper divides by 8; the shader's group is 64 x 1
                    requests_.requestBuffer_.Get());
            }
        }
        else
        {
            waterMode = 0u;
        }
    }
    cb.waterMask = DirectX::XMUINT4(RequestWords(), waterMode, CoarseRequestBase(), SummaryRequestBase());

    // Mark: one thread per DOWN-SAMPLED screen block (reduced res) -> project the block-center
    // pixel into each active local shadow view -> mark its mip page. The downscale comes from the
    // constants (lodParams.z), so the CPU dispatch size and the shader's block stride stay in sync
    // when it is tuned at runtime.
    UINT ds = static_cast<UINT>(constants.lodParams.z);
    if (ds < 1u) { ds = 1u; }
    const UINT reqW = (screenW + ds - 1u) / ds;
    const UINT reqH = (screenH + ds - 1u) / ds;
    RecordComputeDispatch(renderer, cl, requests_.pageRequestMat_.get(), static_cast<UINT>(sizeof(vsm::PageRequestConstants)),
        [&cb](std::uint8_t* dst) { std::memcpy(dst, &cb, sizeof(cb)); },
        { depthSrv, viewsSrv, gb1Srv, gbAuxSrv },
        { requests_.requestUav_ },
        noSampler,
        reqW, reqH,
        requests_.requestBuffer_.Get());
    // Leaves requestBuffer_ in UNORDERED_ACCESS (the mark dispatch's UAV barrier) so
    // RecordPageAllocate, called right after this on the same command list, can read it.
}

void VirtualShadowMap::RecordDebugReadback(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                           const PageRequestPoints& pts)
{
    // pass-flow S3c: the decision was taken once, in PrepareRequestPass, and travels here as a
    // capture — evaluating WillRecordDebugReadback again is the drift this replaces.
    if (!pts.readback) { return; }

    const UINT64 reqBytes   = static_cast<UINT64>(RequestWords()) * sizeof(std::uint32_t);
    const UINT64 cntBytes   = 4ull * sizeof(std::uint32_t);
    const UINT64 ownerBytes = static_cast<UINT64>(vsm::kPoolPageCount) * sizeof(std::uint32_t); // physOwner snapshot (dev grid)
    const UINT64 summaryBytes = static_cast<UINT64>(SummaryWords()) * sizeof(std::uint32_t);
    if (!requests_.debugReadback_)
    {
        D3D12_HEAP_PROPERTIES rb{};
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = reqBytes + cntBytes + ownerBytes + summaryBytes;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        gpu::CreateCommittedResource(renderer->GetDevice(), &rb, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowVsm, L"VSM.DebugReadback", IID_PPV_ARGS(requests_.debugReadback_.GetAddressOf()));
    }
    if (!requests_.debugReadback_) { return; }

    // pass-flow S3c: one marker moves all three sources to COPY_SOURCE before the first copy
    // (the first named Transition used to emit the whole point anyway — this makes it explicit).
    renderer->EmitPoint(cl, pts.readbackCopy);
    cl->CopyBufferRegion(requests_.debugReadback_.Get(), 0, requests_.requestBuffer_.Get(), 0, reqBytes);
    cl->CopyBufferRegion(requests_.debugReadback_.Get(), reqBytes, allocCounters_.Get(), 0, cntBytes);
    if (physOwner_)
    {
        cl->CopyBufferRegion(requests_.debugReadback_.Get(), reqBytes + cntBytes, physOwner_.Get(), 0, ownerBytes);
    }
    cl->CopyBufferRegion(requests_.debugReadback_.Get(), reqBytes + cntBytes + ownerBytes, requests_.requestBuffer_.Get(),
                         static_cast<UINT64>(SummaryRequestBase()) * sizeof(std::uint32_t), summaryBytes);

    // Step 7 prerequisite (D2's frame epilogue): return these to their CANONICAL states instead
    // of parking them in COPY_SOURCE — a one-frame parked state is exactly what a static
    // canonical table cannot express. One marker restores all of them after the copies.
    renderer->EmitPoint(cl, pts.readbackRestore);

    requests_.debugReadbackFrame_ = renderer->GetTotalFrameNumber();
    requests_.debugReadbackState_ = 1;
}

void VirtualShadowMap::PollPageRequestDebug(Renderer* renderer)
{
    if (!renderer) { return; }
    // Re-arm a new sample once the cooldown elapses (see RecordDebugReadback).
    if (requests_.debugReadbackState_ == 2 &&
        renderer->GetTotalFrameNumber() >= requests_.debugReadbackDoneFrame_ + kRequestReadbackPeriod)
    {
        requests_.debugReadbackState_ = 0;
        return;
    }
    if (requests_.debugReadbackState_ != 1 || !requests_.debugReadback_) { return; }
    if (renderer->GetTotalFrameNumber() < requests_.debugReadbackFrame_ + render::kFrameCount) { return; }

    const size_t reqBytes   = static_cast<size_t>(RequestWords()) * sizeof(std::uint32_t);
    const size_t cntBytes   = 4 * sizeof(std::uint32_t);
    const size_t ownerBytes = static_cast<size_t>(vsm::kPoolPageCount) * sizeof(std::uint32_t);
    const size_t summaryBytes = static_cast<size_t>(SummaryWords()) * sizeof(std::uint32_t);
    D3D12_RANGE readRange{ 0, reqBytes + cntBytes + ownerBytes + summaryBytes };
    void* mapped = nullptr;
    if (FAILED(requests_.debugReadback_->Map(0, &readRange, &mapped)) || !mapped)
    {
        requests_.debugReadbackState_ = 2;
        return;
    }
    const auto* words = reinterpret_cast<const std::uint32_t*>(mapped);
    const auto* counters = reinterpret_cast<const std::uint32_t*>(
        static_cast<const std::uint8_t*>(mapped) + reqBytes);

    // Total requested pages + a per-mip-level histogram across all views (confirms mip
    // selection: far receivers should populate the coarse levels), by the summary: millions of bits a sample would be a hitch of its own.
    // A local view occupies kPagesPerView contiguous bits, laid out level 0..kMaxMipLevel via LevelPageOffset; a clipmap level has no mips (L0).
    // Per-view request counts for the 8 spot views (slots 0..7): spots with 0 pages are the ones
    // whose receivers the request never covers (starved -> no VSM shadow).
    std::uint32_t total = 0;
    std::uint32_t perLevel[vsm::kNumMipLevels] = {};
    std::uint32_t perSpot[8] = {};
    const auto* summary = reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(mapped) + reqBytes + cntBytes + ownerBytes);
    for (std::uint32_t s = 0; s < SummaryWords(); ++s)
    {
        for (std::uint32_t summaryBits = summary[s]; summaryBits != 0u; summaryBits &= summaryBits - 1u)
        {
            const std::uint32_t word = s * 32u + static_cast<std::uint32_t>(std::countr_zero(summaryBits));
            for (std::uint32_t bits = words[word]; bits != 0u; bits &= bits - 1u)
            {
                const std::uint32_t page = word * 32u + static_cast<std::uint32_t>(std::countr_zero(bits));
                const std::uint32_t v = vsm::ViewOfPage(page);
                std::uint32_t level = 0u;
                if (!vsm::IsClipmapView(v))
                {
                    const std::uint32_t inView = page - vsm::ViewBase(v);
                    while (level < vsm::kMaxMipLevel && inView >= vsm::LevelPageOffset(level + 1u)) { ++level; }
                }
                ++perLevel[level];
                ++total;
                if (v < 8u) { ++perSpot[v]; }
            }
        }
    }

    // Alloc counters (VSM_CNT_*): resident = carried-over survivors + newly allocated this frame.
    const std::uint32_t freeCount = counters[0]; // post-allocate: leftover free pages (may underflow if pool full)
    const std::uint32_t newAlloc  = counters[1]; // pages allocated (needs-render) this frame
    const std::uint32_t failCount = counters[2]; // requested pages that couldn't allocate (pool full)
    const std::uint32_t resident  = counters[3] + newAlloc;
    (void)freeCount;

    // Physical-page ownership snapshot for the dev-window grid (physical -> owning virtual page).
    const auto* owners = reinterpret_cast<const std::uint32_t*>(
        static_cast<const std::uint8_t*>(mapped) + reqBytes + cntBytes);
    requests_.physOwnerSnapshot_.assign(owners, owners + vsm::kPoolPageCount);

    const D3D12_RANGE noWrite{ 0, 0 };
    requests_.debugReadback_->Unmap(0, &noWrite);

    // Publish the live stats the dev-window "VSM" tab reads.
    requests_.stats_.valid = true;
    requests_.stats_.sampleFrame = requests_.debugReadbackFrame_;
    requests_.stats_.requested = total;
    requests_.stats_.resident = resident;
    requests_.stats_.newAlloc = newAlloc;
    requests_.stats_.fail = failCount;
    for (std::uint32_t l = 0; l < vsm::kNumMipLevels; ++l) { requests_.stats_.perLevel[l] = perLevel[l]; }

    // File log — every sample (no DBWIN throttle), logs/vsm_pages.log. The per-view residency
    // breakdown comes from the physOwner snapshot (ViewOfPage(owner id) = view), which is what
    // the round-trip perf investigation needs: WHICH views' resident sets grew
    // (docs/bug_shadow_lod_bias_perf.md §4). Truncated on the first sample of a run.
    if (vsm::g_logPageStats)
    {
        std::uint32_t ownersTotal = 0, ownersLocal = 0;
        std::uint32_t ownersClip[vsm::kNumClipmapLevels] = {};
        for (std::uint32_t p = 0; p < vsm::kPoolPageCount; ++p)
        {
            const std::uint32_t o = requests_.physOwnerSnapshot_[p];
            if (o == 0xFFFFFFFFu) { continue; } // VSM_INVALID = free
            ++ownersTotal;
            const std::uint32_t v = vsm::ViewOfPage(o);
            if (vsm::IsClipmapView(v)) { ++ownersClip[v - vsm::kClipmapFirstView]; }
            else if (v < views_) { ++ownersLocal; }
        }
        diag::WriteArtifactf("vsm_pages.log", diag::ArtifactMode::PerRunTruncate,
            "frame=%llu bias=%d req=%u (L0=%u L1=%u L2=%u L3=%u L4=%u L5=%u L6=%u L7=%u) resident=%u new=%u fail=%u"
            " | owners: total=%u local=%u clip=[%u %u %u %u %u %u %u %u]\n",
            static_cast<unsigned long long>(requests_.debugReadbackFrame_), render::g_shadowLodBias,
            total, perLevel[0], perLevel[1], perLevel[2], perLevel[3], perLevel[4], perLevel[5], perLevel[6], perLevel[7],
            resident, newAlloc, failCount,
            ownersTotal, ownersLocal,
            ownersClip[0], ownersClip[1], ownersClip[2], ownersClip[3],
            ownersClip[4], ownersClip[5], ownersClip[6], ownersClip[7]);
    }

    // Session-log mirror — OFF by default (vsm::g_logPageStats), throttled independently of the
    // (faster) stats sampling so a captured stress/dev run is not flooded. The on-screen readout
    // updates every sample regardless; this only mirrors it into the log when explicitly enabled.
    if (vsm::g_logPageStats && renderer->GetTotalFrameNumber() >= requests_.debugLoggedFrame_ + kDbwinLogPeriod)
    {
        char buf[384];
        std::snprintf(buf, sizeof(buf),
            "[VSM] request %u (L0=%u L1=%u L2=%u L3=%u L4=%u L5=%u L6=%u L7=%u) | resident=%u new=%u fail=%u | spots[%u %u %u %u %u %u %u %u] (pool=%u).\n",
            total, perLevel[0], perLevel[1], perLevel[2], perLevel[3], perLevel[4], perLevel[5], perLevel[6], perLevel[7],
            resident, newAlloc, failCount,
            perSpot[0], perSpot[1], perSpot[2], perSpot[3], perSpot[4], perSpot[5], perSpot[6], perSpot[7],
            vsm::kPoolPageCount);
        logging::WriteRaw(logging::LogLevel::Debug, logging::LogCategory::RenderShadow, buf);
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
        requests_.debugLoggedFrame_ = renderer->GetTotalFrameNumber();
    }
    requests_.debugReadbackState_ = 2;
    requests_.debugReadbackDoneFrame_ = renderer->GetTotalFrameNumber();
}
