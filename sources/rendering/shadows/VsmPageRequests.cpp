// VsmPageRequests: VSM's page requests -- the request pass's kernels and their buffer, the debug readback and the stats
// it publishes. (Architecture plan R20.1: out of VirtualShadowMap, bodies verbatim; VirtualShadowMap_Request.cpp keeps
// the pass's declarations and its view data.)
#include "rendering/shadows/VsmPageRequests.h"

#include <algorithm>
#include "rhi/GpuAlloc.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h" // GPU_SCOPE(kVsmWaterMask)
#include "rendering/core/Renderer.h"
#include "core/logging/Log.h" // R23.3: no longer through Renderer.h
#include "rendering/core/ComputeDispatch.h"
#include "rendering/shadows/GpuScene.h" // the water mask's caster bounds
#include "rendering/meshes/LodSelect.h" // render::g_shadowLodBias (vsm_pages.log)
#include "core/diagnostics/ArtifactWriter.h" // logs/vsm_pages.log (g_logPageStats file mirror)
#include "shaders/shared/vsm_water_mask.h" // WaterMaskCB's fields, once (R5.3)
#include "rendering/shadows/VsmSettings.h" // vsm::g_waterCasterMask, vsm::g_logPageStats
#include "materials/Material.h" // the request kernels

// R20.1: the request kernels (were VirtualShadowMap::EnsureShaderResources' blocks); VirtualShadowMap checks them.
void VsmPageRequests::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/vsm_page_request_clear_cs.hlsl";
        cd.csEntry = "CSMain";
        pageRequestClearMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/vsm_page_request_cs.hlsl";
        cd.csEntry = "CSMain";
        pageRequestMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/vsm_water_mask_cs.hlsl";
        cd.csEntry = "CSMain";
        waterMaskMat_ = mm->GetOrCreateCompute(renderer, cd); // optional: without it every water pixel marks
    }
}

bool VsmPageRequests::KernelsReady() const
{
    auto ok = [](const std::shared_ptr<Material>& m) { return m && m->GetPipelineState(); };
    return ok(pageRequestClearMat_) && ok(pageRequestMat_);
}

void VsmPageRequests::DropKernels()
{
    pageRequestClearMat_.reset();
    pageRequestMat_.reset();
}

// R20.1: the request bitfield, `words` long (were VirtualShadowMap::EnsureResources' lines); false when it failed.
bool VsmPageRequests::CreateBuffer(ID3D12Device* dev, ResourceDeclarations decls, const D3D12_HEAP_PROPERTIES& heap,
                                   std::uint32_t words)
{
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(words) * sizeof(std::uint32_t);
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, MemTag::ShadowVsm, L"VSM.PageRequest", IID_PPV_ARGS(requestBuffer_.GetAddressOfForCreate()))) || !requestBuffer_)
    {
        requestBuffer_.Reset(); // VirtualShadowMap drops the page table and the pool
        return false;
    }
    requestBuffer_.DeclareCreated(decls, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"VSM.PageRequest");
    return true;
}

// Its UAV at `at`, a slot of VirtualShadowMap's heap.
void VsmPageRequests::CreateUav(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE at, std::uint32_t words)
{
    requestUav_ = at;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rqUd{};
    rqUd.Format = DXGI_FORMAT_UNKNOWN;
    rqUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rqUd.Buffer.FirstElement = 0;
    rqUd.Buffer.NumElements = words;
    rqUd.Buffer.StructureByteStride = sizeof(std::uint32_t);
    dev->CreateUnorderedAccessView(requestBuffer_.Get(), nullptr, &rqUd, requestUav_);
}

void VsmPageRequests::ReleaseBuffer()
{
    requestBuffer_.Reset();
}

// R20.1: VirtualShadowMap::ReleaseResources' lines -- a later EnsureResources makes them again; the kernels stay.
void VsmPageRequests::Release()
{
    requestBuffer_.Reset();
    requestCleared_ = false;   // and a fresh request buffer its first clear
    debugReadback_.Reset();
    debugReadbackState_ = 0;
    debugReadbackFrame_ = 0;
    debugReadbackDoneFrame_ = 0;
    debugLoggedFrame_ = 0;
    stats_ = DebugStats{};             // dev-window readout invalid until VSM is active again
    physOwnerSnapshot_.clear();
    requestUav_ = {};
}

// The exact gate RecordDebugReadback uses. Shared so Prepare and Record cannot drift apart —
// duplicating the condition is what makes over-registration creep back in.
bool VsmPageRequests::WillRecordDebugReadback(Renderer* renderer) const
{
    return renderer != nullptr && debugReadbackState_ == 0 &&
           renderer->GetTotalFrameNumber() > render::kFrameCount;
}

void VsmPageRequests::Record(Renderer* renderer, ID3D12GraphicsCommandList* cl, const vsm::PageRequestConstants& constants,
                             std::uint32_t viewCount, D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv,
                             D3D12_CPU_DESCRIPTOR_HANDLE depthSrv, D3D12_CPU_DESCRIPTOR_HANDLE gb1Srv,
                             D3D12_CPU_DESCRIPTOR_HANDLE gbAuxSrv, UINT screenW, UINT screenH, const GpuScene* gpuScene,
                             const Layout& layout)
{
    // R20.1: VirtualShadowMap::RecordPageRequest's tail -- its head wrote the views (VirtualShadowMap's ring), clamped
    // viewCount and returned on what this cannot run without.
    const UINT f = renderer->GetCurrentFrameIndex();
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!pageRequestClearMat_ || !pageRequestMat_) { return; }
    vsm::PageRequestConstants cb = constants;
    cb.numViews = viewCount;

    // The request bitfield is UAV-written by both dispatches. pass-flow S3c: its barrier rides
    // the base point, emitted by the pass body's marker before this is called.

    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};

    // Clear last frame's marks by their summary, and the water's mask behind the bitfield; the buffer's first frame, all of it, in rows.
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmRequestClear);
        struct ClearCB { std::uint32_t fullWords, summaryBase, summaryWords, coarseBase, waterBase, waterWords, pad0, pad1; };
        const std::uint32_t bufferWords = layout.bufferWords;
        const ClearCB clear{ requestCleared_ ? 0u : bufferWords, layout.summaryBase, layout.summaryWords, layout.coarseBase, layout.requestWords, vsm::kWaterMaskWords, 0u, 0u };
        const std::uint32_t rowThreads = vsm::kClearRowGroups * 64u;
        const UINT clearWidth = requestCleared_ ? (std::max(layout.summaryWords, vsm::kWaterMaskWords) + 63u) / 64u * kComputeDispatchGroupSize // the helper divides by 8
                                                : vsm::kClearRowGroups * kComputeDispatchGroupSize;
        const UINT clearHeight = requestCleared_ ? 1u : (bufferWords + rowThreads - 1u) / rowThreads * kComputeDispatchGroupSize;
        RecordComputeDispatch(renderer, cl, pageRequestClearMat_.get(), static_cast<UINT>(sizeof(ClearCB)),
            [&clear](std::uint8_t* dst) { std::memcpy(dst, &clear, sizeof(clear)); },
            {},
            { requestUav_ },
            noSampler,
            clearWidth, clearHeight,
            requestBuffer_.Get());
        requestCleared_ = true;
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
        if (waterMaskMat_ && waterMaskMat_->GetPipelineState() && boundsSrv.ptr != 0 && metaSrv.ptr != 0)
        {
            struct WaterMaskCB {
                // shaders/shared/vsm_water_mask.h (architecture plan R5.3): the fields, once for HLSL and C++.
                using uint = shader_shared::uint;
                VSM_WATER_MASK_FIELDS
            };
            const WaterMaskCB maskCb{ casters, viewCount, layout.requestWords, vsm::kWaterMaskMargin };
            if (casters > 0u)
            {
                GPU_SCOPE(cl, ProfilerScopes::kVsmWaterMask);
                RecordComputeDispatch(renderer, cl, waterMaskMat_.get(), static_cast<UINT>(sizeof(WaterMaskCB)),
                    [&maskCb](std::uint8_t* dst) { std::memcpy(dst, &maskCb, sizeof(maskCb)); },
                    { boundsSrv, metaSrv, viewsSrv },
                    { requestUav_ },
                    noSampler,
                    ((casters + 63u) / 64u) * kComputeDispatchGroupSize, 1, // the helper divides by 8; the shader's group is 64 x 1
                    requestBuffer_.Get());
            }
        }
        else
        {
            waterMode = 0u;
        }
    }
    cb.waterMask = DirectX::XMUINT4(layout.requestWords, waterMode, layout.coarseBase, layout.summaryBase);

    // Mark: one thread per DOWN-SAMPLED screen block (reduced res) -> project the block-center
    // pixel into each active local shadow view -> mark its mip page. The downscale comes from the
    // constants (lodParams.z), so the CPU dispatch size and the shader's block stride stay in sync
    // when it is tuned at runtime.
    UINT ds = static_cast<UINT>(constants.lodParams.z);
    if (ds < 1u) { ds = 1u; }
    const UINT reqW = (screenW + ds - 1u) / ds;
    const UINT reqH = (screenH + ds - 1u) / ds;
    GPU_SCOPE(cl, ProfilerScopes::kVsmRequestMark);
    RecordComputeDispatch(renderer, cl, pageRequestMat_.get(), static_cast<UINT>(sizeof(vsm::PageRequestConstants)),
        [&cb](std::uint8_t* dst) { std::memcpy(dst, &cb, sizeof(cb)); },
        { depthSrv, viewsSrv, gb1Srv, gbAuxSrv },
        { requestUav_ },
        noSampler,
        reqW, reqH,
        requestBuffer_.Get());
    // Leaves requestBuffer_ in UNORDERED_ACCESS (the mark dispatch's UAV barrier) so
    // RecordPageAllocate, called right after this on the same command list, can read it.
}

void VsmPageRequests::RecordDebugReadback(Renderer* renderer, ID3D12GraphicsCommandList* cl, const ReadbackPoints& pts,
                                          const Layout& layout, ID3D12Resource* allocCounters, ID3D12Resource* physOwner,
                                          const vsm::ActiveViews& active)
{
    // pass-flow S3c: the decision was taken once, in PrepareRequestPass, and travels here as a
    // capture — evaluating WillRecordDebugReadback again is the drift this replaces.
    if (!pts.readback) { return; }

    const UINT64 reqBytes   = static_cast<UINT64>(layout.requestWords) * sizeof(std::uint32_t);
    const UINT64 cntBytes   = static_cast<UINT64>(vsm::kAllocCounterWords) * sizeof(std::uint32_t);
    const UINT64 ownerBytes = static_cast<UINT64>(vsm::kPoolPageCount) * sizeof(std::uint32_t); // physOwner snapshot (dev grid)
    const UINT64 summaryBytes = static_cast<UINT64>(layout.summaryWords) * sizeof(std::uint32_t);
    if (!debugReadback_)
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
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowVsm, L"VSM.DebugReadback", IID_PPV_ARGS(debugReadback_.GetAddressOf()));
    }
    if (!debugReadback_) { return; }
    GPU_SCOPE(cl, ProfilerScopes::kVsmRequestReadback);

    // pass-flow S3c: one marker moves all three sources to COPY_SOURCE before the first copy
    // (the first named Transition used to emit the whole point anyway — this makes it explicit).
    renderer->EmitPoint(cl, pts.readbackCopy);
    // The light grid plan's «Попутная правка»: the request words of the views in use, at the same offsets -- the whole
    // bitfield at the spots' ceiling (1024 + 6 x 512 views) is 11 MB a sample, 0.17 ms every 30 frames where the views in
    // use took 0.02. The marks lie only there (the request walks the lights, the clipmap within [0, lowEnd)).
    std::uint32_t lowWords = layout.requestWords, highFirst = 0u, highLast = 0u;
    if (active.lowEnd != 0u)
    {
        lowWords = std::min(layout.requestWords, (vsm::ViewBase(active.lowEnd) + 31u) / 32u);
        if (active.highEnd > active.highBegin)
        {
            highFirst = std::max(lowWords, vsm::ViewBase(active.highBegin) / 32u);
            highLast = std::min(layout.requestWords, (vsm::ViewBase(active.highEnd) + 31u) / 32u);
            if (highFirst >= highLast) { highFirst = highLast = 0u; }
        }
    }
    readbackLowWords_ = lowWords;
    readbackHighFirst_ = highFirst;
    readbackHighLast_ = highLast;
    cl->CopyBufferRegion(debugReadback_.Get(), 0, requestBuffer_.Get(), 0, static_cast<UINT64>(lowWords) * sizeof(std::uint32_t));
    if (highLast > highFirst)
    {
        const UINT64 at = static_cast<UINT64>(highFirst) * sizeof(std::uint32_t);
        cl->CopyBufferRegion(debugReadback_.Get(), at, requestBuffer_.Get(), at, static_cast<UINT64>(highLast - highFirst) * sizeof(std::uint32_t));
    }
    cl->CopyBufferRegion(debugReadback_.Get(), reqBytes, allocCounters, 0, cntBytes);
    if (physOwner)
    {
        cl->CopyBufferRegion(debugReadback_.Get(), reqBytes + cntBytes, physOwner, 0, ownerBytes);
    }
    cl->CopyBufferRegion(debugReadback_.Get(), reqBytes + cntBytes + ownerBytes, requestBuffer_.Get(),
                         static_cast<UINT64>(layout.summaryBase) * sizeof(std::uint32_t), summaryBytes);

    // Step 7 prerequisite (D2's frame epilogue): return these to their CANONICAL states instead
    // of parking them in COPY_SOURCE — a one-frame parked state is exactly what a static
    // canonical table cannot express. One marker restores all of them after the copies.
    renderer->EmitPoint(cl, pts.readbackRestore);

    debugReadbackFrame_ = renderer->GetTotalFrameNumber();
    debugReadbackState_ = 1;
}

bool VsmPageRequests::Poll(Renderer* renderer, const Layout& layout, std::uint32_t views)
{
    bool logged = false;
    if (!renderer) { return false; }
    // Re-arm a new sample once the cooldown elapses (see RecordDebugReadback).
    if (debugReadbackState_ == 2 &&
        renderer->GetTotalFrameNumber() >= debugReadbackDoneFrame_ + kRequestReadbackPeriod)
    {
        debugReadbackState_ = 0;
        return logged;
    }
    if (debugReadbackState_ != 1 || !debugReadback_) { return logged; }
    if (renderer->GetTotalFrameNumber() < debugReadbackFrame_ + render::kFrameCount) { return logged; }

    const size_t reqBytes   = static_cast<size_t>(layout.requestWords) * sizeof(std::uint32_t);
    const size_t cntBytes   = vsm::kAllocCounterWords * sizeof(std::uint32_t);
    const size_t ownerBytes = static_cast<size_t>(vsm::kPoolPageCount) * sizeof(std::uint32_t);
    const size_t summaryBytes = static_cast<size_t>(layout.summaryWords) * sizeof(std::uint32_t);
    D3D12_RANGE readRange{ 0, reqBytes + cntBytes + ownerBytes + summaryBytes };
    void* mapped = nullptr;
    if (FAILED(debugReadback_->Map(0, &readRange, &mapped)) || !mapped)
    {
        debugReadbackState_ = 2;
        return logged;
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
    for (std::uint32_t s = 0; s < layout.summaryWords; ++s)
    {
        for (std::uint32_t summaryBits = summary[s]; summaryBits != 0u; summaryBits &= summaryBits - 1u)
        {
            const std::uint32_t word = s * 32u + static_cast<std::uint32_t>(std::countr_zero(summaryBits));
            if (word >= readbackLowWords_ && (word < readbackHighFirst_ || word >= readbackHighLast_)) { continue; } // not copied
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
    const std::uint32_t failCount = counters[2]; // pages pixels asked for that couldn't allocate (pool full)
    const std::uint32_t resident  = counters[3] + newAlloc;
    const std::uint32_t coarseFail = counters[vsm::kAllocCounterCoarseFail]; // coarse-only pages left out (they yield)
    (void)freeCount;

    // Physical-page ownership snapshot for the dev-window grid (physical -> owning virtual page).
    const auto* owners = reinterpret_cast<const std::uint32_t*>(
        static_cast<const std::uint8_t*>(mapped) + reqBytes + cntBytes);
    physOwnerSnapshot_.assign(owners, owners + vsm::kPoolPageCount);

    const D3D12_RANGE noWrite{ 0, 0 };
    debugReadback_->Unmap(0, &noWrite);

    // Publish the live stats the dev-window "VSM" tab reads.
    stats_.valid = true;
    stats_.sampleFrame = debugReadbackFrame_;
    stats_.requested = total;
    stats_.resident = resident;
    stats_.newAlloc = newAlloc;
    stats_.fail = failCount;
    stats_.coarseFail = coarseFail;
    for (std::uint32_t l = 0; l < vsm::kNumMipLevels; ++l) { stats_.perLevel[l] = perLevel[l]; }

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
            const std::uint32_t o = physOwnerSnapshot_[p];
            if (o == 0xFFFFFFFFu) { continue; } // VSM_INVALID = free
            ++ownersTotal;
            const std::uint32_t v = vsm::ViewOfPage(o);
            if (vsm::IsClipmapView(v)) { ++ownersClip[v - vsm::kClipmapFirstView]; }
            else if (v < views) { ++ownersLocal; }
        }
        diag::WriteArtifactf("vsm_pages.log", diag::ArtifactMode::PerRunTruncate,
            "frame=%llu bias=%d req=%u (L0=%u L1=%u L2=%u L3=%u L4=%u L5=%u L6=%u L7=%u) resident=%u new=%u fail=%u"
            " | owners: total=%u local=%u clip=[%u %u %u %u %u %u %u %u]\n",
            static_cast<unsigned long long>(debugReadbackFrame_), render::g_shadowLodBias,
            total, perLevel[0], perLevel[1], perLevel[2], perLevel[3], perLevel[4], perLevel[5], perLevel[6], perLevel[7],
            resident, newAlloc, failCount,
            ownersTotal, ownersLocal,
            ownersClip[0], ownersClip[1], ownersClip[2], ownersClip[3],
            ownersClip[4], ownersClip[5], ownersClip[6], ownersClip[7]);
    }

    // Session-log mirror — OFF by default (vsm::g_logPageStats), throttled independently of the
    // (faster) stats sampling so a captured stress/dev run is not flooded. The on-screen readout
    // updates every sample regardless; this only mirrors it into the log when explicitly enabled.
    if (vsm::g_logPageStats && renderer->GetTotalFrameNumber() >= debugLoggedFrame_ + kDbwinLogPeriod)
    {
        char buf[384];
        std::snprintf(buf, sizeof(buf),
            "[VSM] request %u (L0=%u L1=%u L2=%u L3=%u L4=%u L5=%u L6=%u L7=%u) | resident=%u new=%u fail=%u | spots[%u %u %u %u %u %u %u %u] (pool=%u).\n",
            total, perLevel[0], perLevel[1], perLevel[2], perLevel[3], perLevel[4], perLevel[5], perLevel[6], perLevel[7],
            resident, newAlloc, failCount,
            perSpot[0], perSpot[1], perSpot[2], perSpot[3], perSpot[4], perSpot[5], perSpot[6], perSpot[7],
            vsm::kPoolPageCount);
        logging::WriteRaw(logging::LogLevel::Debug, logging::LogCategory::RenderShadow, buf);
        logged = true; // VirtualShadowMap writes Tessy's line after it
        debugLoggedFrame_ = renderer->GetTotalFrameNumber();
    }
    debugReadbackState_ = 2;
    debugReadbackDoneFrame_ = renderer->GetTotalFrameNumber();
    return logged;
}
