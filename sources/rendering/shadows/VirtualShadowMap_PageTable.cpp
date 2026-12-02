// VirtualShadowMap: the page table -- the allocation pass, the dynamic resolution; and the forwards that hand the
// per-light cache (VsmLightCache.cpp: the clipmap's pan, the views' remap, the distant lights) the view count and
// whether the remap pass can run.
// (Architecture plan R8.4: the class's definition split by responsibility, bodies unchanged; the pool and its resources
// are VirtualShadowMap.cpp. R20.2a: the cache's plans moved out.)
#include "rendering/shadows/VirtualShadowMap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "core/logging/Log.h" // the pool overflow's warning
#include "rendering/core/Renderer.h"
#include "rendering/core/ComputeDispatch.h" // the allocation kernels' dispatches
#include "materials/Material.h" // the kernels' PSOs (RemapReady)
#include "shaders/shared/shader_types.h" // HLSL's type names, for the shared CB below
#include "shaders/shared/vsm_propagate.h" // PropagateCB's fields, once (R5.3)

void VirtualShadowMap::RecordPageAllocate(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                          const PageRequestPoints& pts,
                                          const vsm::ClipmapSquares* squares)
{
    if (!renderer || !cl || !IsAllocated() || !allocator_.allocCounters_ || !allocator_.allocUavHeap_) { return; }
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!allocator_.allocInitMat_ || !allocator_.allocTouchMat_ || !allocator_.allocFreeMat_ || !allocator_.allocMapMat_) { return; }

    const std::uint32_t numEntries = PageTableEntries();
    const std::uint32_t numPages = vsm::kPoolPageCount;
    const std::uint32_t curFrame = static_cast<std::uint32_t>(renderer->GetTotalFrameNumber());

    // pass-flow S3c: the six alloc buffers' barriers (whatever this frame actually needs) come
    // from the compiled alloc point, emitted wholesale.
    renderer->EmitPoint(cl, pts.alloc);

    // Plan S10c: lights that changed view take their pages along (PlanViewRemap), before the touch pass reads the table:
    // pass 0 clears the moving entries and frees what an arrival would collide with, pass 1 re-owns and re-enters.
    // Plan S9e: the remap rides this frame's request slot (bits.w of every view, RecordPageRequest wrote it); the clipmap's
    // pan the same (bits.z).
    const UINT frameSlot = renderer->GetCurrentFrameIndex();
    if ((pts.remap || pts.pan) && allocator_.allocRemapMat_ && frameSlot < render::kFrameCount && viewDataSrv_[frameSlot * 2u].ptr != 0)
    {
        struct RemapCB { std::uint32_t numPages, pass, numViews, pad0; };
        for (std::uint32_t pass = 0; pass < 2u; ++pass)
        {
            RecordComputeDispatch(renderer, cl, allocator_.allocRemapMat_.get(), static_cast<UINT>(sizeof(RemapCB)),
                [&](std::uint8_t* dst)
                {
                    const RemapCB c{ vsm::kPoolPageCount, pass, views_, 0u };
                    std::memcpy(dst, &c, sizeof(c));
                },
                { viewDataSrv_[frameSlot * 2u] },
                { allocator_.physOwnerUav_, pageTableUav_, physOwnerPrevUav_ },
                D3D12_GPU_DESCRIPTOR_HANDLE{},
                vsm::kPoolPageCount, 1,
                pageTable_.Get());
            renderer->UAVBarrier(cl, allocator_.physOwner_.Get());
            renderer->UAVBarrier(cl, physOwnerPrev_.Get());
        }
    }

    struct AllocCB { std::uint32_t numEntries, numPages, curFrame, lruThreshold, redrawUnrequestedFrames, coarseBase, coarseCache, summaryBase, numViews, pad0, pad1, pad2; };
    // The last render's per-page verdict (the free list frees what was redrawn for nobody); without it, that rule is off.
    const bool dirtyKnown = perPageDirty_ && perPageDirtyUav_.ptr != 0;
    auto writeCB = [&](std::uint8_t* dst)
    {
        AllocCB c{ numEntries, numPages, curFrame, vsm::g_lruThreshold, dirtyKnown ? vsm::g_redrawUnrequestedFrames : 0u, CoarseRequestBase(), vsm::g_coarseCacheDynamic ? 1u : 0u,
                   SummaryRequestBase(), views_, 0u, 0u, 0u };
        std::memcpy(dst, &c, sizeof(c));
    };
    const UINT cbSize = static_cast<UINT>(sizeof(AllocCB));
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};

    // Pass 0 (one-shot): clear the page table + mark all physical pages free. Persists across
    // frames + level switches (the pool IS the cache), so this runs exactly once.
    if (!allocator_.allocInitialized_)
    {
        RecordComputeDispatch(renderer, cl, allocator_.allocInitMat_.get(), cbSize, writeCB,
            {},
            { pageTableUav_, allocator_.physOwnerUav_, allocator_.physLastFrameUav_ },
            noSampler,
            vsm::kClearRowGroups * kComputeDispatchGroupSize, // the helper divides by 8; the shader's group is 64 x 1, its rows VSM_CLEAR_ROW_THREADS
            (numEntries + vsm::kClearRowGroups * 64u - 1u) / (vsm::kClearRowGroups * 64u) * kComputeDispatchGroupSize,
            pageTable_.Get());
        renderer->UAVBarrier(cl, allocator_.physOwner_.Get());
        renderer->UAVBarrier(cl, allocator_.physLastFrame_.Get());
        allocator_.allocInitialized_ = true;
    }

    // Touch and allocate go by the words of the request's summary (the helper divides by 8; their group is 64 x 1).
    const std::uint32_t wordThreads = (SummaryWords() + 63u) / 64u * kComputeDispatchGroupSize;

    // Pass 1 (touch): keep resident+requested pages alive (LRU) + reset this frame's counters.
    RecordComputeDispatch(renderer, cl, allocator_.allocTouchMat_.get(), cbSize, writeCB,
        {},
        { requests_.Uav(), pageTableUav_, allocator_.physLastFrameUav_, allocator_.allocCountersUav_ },
        noSampler,
        wordThreads, 1,
        allocator_.physLastFrame_.Get());
    renderer->UAVBarrier(cl, allocator_.allocCounters_.Get());

    // Pass 2 (build free list): UE's available list -- free the pages older than the LRU age, then list the empty
    // pages and the cached ones nobody asked for this frame in the order pass 3 takes them (empty first, then least
    // recently requested). ONE group of 1024 threads sorts the whole pool in groupshared, two pages a thread.
    static_assert(vsm::kPoolPageCount == 2048u, "vsm_page_alloc_freelist_cs.hlsl and vsm_page_bounds_cs.hlsl walk the pool as 1024 threads x 2");
    RecordComputeDispatch(renderer, cl, allocator_.allocFreeMat_.get(), cbSize, writeCB,
        {},
        { allocator_.physOwnerUav_, allocator_.physLastFrameUav_, pageTableUav_, allocator_.freeListUav_, allocator_.allocCountersUav_,
          dirtyKnown ? perPageDirtyUav_ : allocator_.freeListUav_ }, // unread when !dirtyKnown (the CB turns the rule off)
        noSampler,
        1, 1,
        allocator_.freeList_.Get());
    renderer->UAVBarrier(cl, allocator_.allocCounters_.Get());
    renderer->UAVBarrier(cl, pageTable_.Get());
    renderer->UAVBarrier(cl, allocator_.physOwner_.Get());

    // Pass 3 (allocate): map each requested-but-not-resident page to a free physical page + append
    // it to the needs-render list.
    RecordComputeDispatch(renderer, cl, allocator_.allocMapMat_.get(), cbSize, writeCB,
        {},
        { requests_.Uav(), pageTableUav_, allocator_.physOwnerUav_, allocator_.physLastFrameUav_, allocator_.freeListUav_, allocator_.needsRenderUav_, allocator_.allocCountersUav_ },
        noSampler,
        wordThreads, 1,
        allocator_.needsRender_.Get());
    renderer->UAVBarrier(cl, allocator_.physOwner_.Get());

    // The rect each (view, mip) has pages in, after this frame's mappings: the propagate below and the scatter walk inside it.
    if (allocator_.allocBoundsMat_)
    {
        RecordComputeDispatch(renderer, cl, allocator_.allocBoundsMat_.get(), cbSize, writeCB,
            {},
            { allocator_.physOwnerUav_, allocator_.levelBoundsUav_, requests_.Uav(), allocator_.pageDetailUav_ },
            noSampler,
            1, 1,
            allocator_.levelBounds_.Get());
        renderer->UAVBarrier(cl, allocator_.pageDetail_.Get());
    }

    // Pass 4 (propagate): give every UNMAPPED clipmap page a pointer to the nearest mapped page of
    // a coarser level. Must run AFTER pass 3, or it would miss this frame's new mappings, and it
    // rewrites every non-mapped clipmap page unconditionally because the table persists across
    // frames (a pointer left from last frame may name a page that now belongs to someone else).
    // See shaders/vsm_page_propagate_cs.hlsl for why the read/write race is benign.
    // Gated on SMRT being ON. Nothing else reads the fallback bit -- every existing consumer tests
    // "mapped here" (bit 31), which these entries never set -- so with SMRT off this dispatch would
    // be pure cost for output nobody reads.
    if (vsm::g_smrtRayCount > 0u && allocator_.allocPropagateMat_ && allocator_.allocBoundsMat_ && squares && squares->count > 0)
    {
        renderer->UAVBarrier(cl, pageTable_.Get());

        struct PropagateCB
        {
            // shaders/shared/vsm_propagate.h (architecture plan R5.3): the fields, once for HLSL and C++.
            using float4 = shader_shared::float4;
            using uint = shader_shared::uint;
            using uint2 = shader_shared::uint2;
            VSM_PROPAGATE_FIELDS(vsm::kNumClipmapLevels)
        };
        static_assert(sizeof(PropagateCB) ==
                          16 + sizeof(vsm::ClipmapLevelSquare) * vsm::kNumClipmapLevels,
                      "PropagateCB must stay a tight mirror of VsmPropagateCB in the shader");
        auto writePropagateCB = [&](std::uint8_t* dst)
        {
            PropagateCB c{};
            c.gNumClipLevels = squares->count;
            c.gPagesPerAxis = vsm::kClipmapPagesAxis;
            for (std::uint32_t l = 0; l < squares->count && l < vsm::kNumClipmapLevels; ++l)
            {
                const vsm::ClipmapLevelSquare& sq = squares->level[l];
                c.gLevelXform[l] = Math::float4(sq.centreX, sq.centreY, sq.extent, sq._pad);
            }
            std::memcpy(dst, &c, sizeof(c));
        };
        const std::uint32_t propagateThreads = squares->count * vsm::kClipmapPages;
        RecordComputeDispatch(renderer, cl, allocator_.allocPropagateMat_.get(),
            static_cast<UINT>(sizeof(PropagateCB)), writePropagateCB,
            {},
            { pageTableUav_, allocator_.levelBoundsUav_ },
            noSampler,
            (propagateThreads + 63u) / 64u * kComputeDispatchGroupSize, 1, // the helper divides by 8; the shader's group is 64 x 1
            pageTable_.Get());
    }

    // Plan S10e: this frame's counters into its readback slot (UpdateDynamicResolution reads it kFrameCount frames on).
    // The points are emitted whatever happens between them -- a declared point left unrecorded desynchronises the graph.
    if (pts.counters)
    {
        renderer->EmitPoint(cl, pts.countersCopy);
        const UINT f = renderer->GetCurrentFrameIndex();
        if (f < render::kFrameCount && allocator_.countersReadback_[f])
        {
            cl->CopyBufferRegion(allocator_.countersReadback_[f].Get(), 0, allocator_.allocCounters_.Get(), 0, 4ull * sizeof(std::uint32_t));
            allocator_.countersReadbackValid_[f] = true;
            allocator_.countersLodBias_[f] = vsm::g_dynamicLodBias;
        }
        renderer->EmitPoint(cl, pts.countersRestore);
    }

    // Step 20 debug: sample the request bitfield + alloc counters a few frames later.
    requests_.RecordDebugReadback(renderer, cl, { pts.readback, pts.readbackCopy, pts.readbackRestore }, RequestLayout(),
                                  allocator_.allocCounters_.Get(), allocator_.physOwner_.Get()); // R20.1
}

// R20.2a: the remap pass can run -- the pool, its kernel, last frame's owners (the pan and the views' remap both need
// it; without it the pages stay put and the lights that moved re-render).
bool VirtualShadowMap::RemapReady() const
{
    return IsAllocated() && allocator_.allocRemapMat_ && allocator_.allocRemapMat_->GetPipelineState() && physOwnerPrev_ &&
           physOwnerPrevUav_.ptr != 0;
}

void VirtualShadowMap::PlanClipmapPan(const vsm::ClipmapSquares* squares)
{
    lightCache_.PlanClipmapPan(squares, RemapReady()); // R20.2a
}

void VirtualShadowMap::PlanViewRemap(std::uint64_t frame)
{
    lightCache_.PlanViewRemap(frame, views_, RemapReady()); // R20.2a
}

void VirtualShadowMap::PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const DirectX::XMFLOAT3& camPos, const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame)
{
    lightCache_.PlanDistantLights(views, viewCount, camPos, camForward, pixelRadiusPerDepth, frame, views_); // R20.2a
}

void VirtualShadowMap::UpdateDynamicResolution(Renderer* renderer)
{
    if (!renderer) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount || !allocator_.countersReadbackValid_[f] || !allocator_.countersReadbackPtr_[f]) { return; }
    // The slot's frame retired (BeginFrame waited on it): read what its allocation saw, then let this frame's copy
    // overwrite it. UE's message carries the free count (negative when requests were refused) and the bias it used.
    allocator_.countersReadbackValid_[f] = false;
    const std::int32_t freePages = static_cast<std::int32_t>(allocator_.countersReadbackPtr_[f][0]);
    const float usedBias = allocator_.countersLodBias_[f];
    const float pool = static_cast<float>(vsm::kPoolPageCount);
    const float load = 1.0f - static_cast<float>(freePages) / pool;
    allocator_.dynamicRes_.poolLoad = load;
    allocator_.dynamicRes_.refused = freePages < 0 ? -freePages : 0;
    allocator_.dynamicRes_.valid = true;

    const float maxLoad = vsm::g_dynamicResMaxPoolLoad;
    const float maxBias = std::max(vsm::g_dynamicResMaxLodBias, 0.0f);
    float bias = vsm::g_dynamicLodBias;
    float wanted = bias; // where the controller is heading (the settling test below)
    if (maxLoad > 0.0f && maxBias > 0.0f)
    {
        // VirtualShadowMapCacheManager.cpp:689-721, term for term: react fast going down, slowly coming back up.
        constexpr float kDownLerp = 0.5f;
        constexpr float kUpLerp = 0.1f;
        constexpr std::uint64_t kFramesBeforeUp = 10;
        const std::uint64_t frame = renderer->GetTotalFrameNumber();
        const float ratio = load / maxLoad;
        const float target = std::max(0.0f, usedBias + (ratio > 0.0f ? std::log2(ratio) : -maxBias));
        wanted = std::clamp(target, 0.0f, maxBias);
        if (load <= maxLoad && frame - allocator_.lastFrameOverBudget_ > kFramesBeforeUp)
        {
            bias += (target - bias) * kUpLerp;
        }
        else if (load > maxLoad)
        {
            allocator_.lastFrameOverBudget_ = frame;
            bias += (target - bias) * kDownLerp;
        }
        bias = std::clamp(bias, 0.0f, maxBias);
    }
    else
    {
        bias = 0.0f;
    }
    // Settling while pages are refused, or while the bias is still a step away from where the load wants it (the up
    // path waits kFramesBeforeUp frames first: a frozen update would freeze it at its peak).
    constexpr float kSettledBias = 0.05f;
    allocator_.dynamicRes_.settling = allocator_.dynamicRes_.refused > 0 || std::abs(wanted - bias) > kSettledBias ||
                           std::abs(bias - usedBias) > kSettledBias;
    vsm::g_dynamicLodBias = bias;
    allocator_.dynamicRes_.lodBias = bias;

    // UE warns once per overflow episode (the same wording's facts): requests the pool could not serve read as lit.
    if (allocator_.dynamicRes_.refused > 0)
    {
        if (!allocator_.poolOverflowLogged_)
        {
            LOG_WARNING(logging::LogCategory::RenderShadow,
                        "VSM page pool overflow: {} page allocations were not served this frame (pool {} pages) -- the "
                        "pages read as lit until the dynamic resolution bias ({:.2f}, max {:.2f}) catches up",
                        allocator_.dynamicRes_.refused, vsm::kPoolPageCount, bias, maxBias);
            allocator_.poolOverflowLogged_ = true;
        }
    }
    else
    {
        allocator_.poolOverflowLogged_ = false;
    }
}
