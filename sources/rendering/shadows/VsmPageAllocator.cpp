// VsmPageAllocator: VSM's page allocation -- the physical pages' buffers and their views, the allocation kernels and
// pass, the counters' readback and the dynamic resolution. (Architecture plan R20.2b: out of VirtualShadowMap, bodies
// verbatim; VirtualShadowMap_PageTable.cpp keeps RecordPageAllocate, which hands the pass what it binds of VSM's.)
#include "rendering/shadows/VsmPageAllocator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "core/logging/Log.h"
#include "core/memory/MemTags.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h" // the request's parts: Alloc, Bounds, Propagate
#include "rhi/GpuAlloc.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/ComputeDispatch.h"
#include "materials/Material.h"
#include "rendering/shadows/VsmBuffers.h"
#include "rendering/shadows/VsmSettings.h"
#include "shaders/shared/shader_types.h" // HLSL's type names, for the shared CB below
#include "shaders/shared/vsm_propagate.h" // PropagateCB's fields, once (R5.3)

using vsm::CreateUavUintBuffer;

// R20.2b: was VirtualShadowMap::EnsureAllocResources.
void VsmPageAllocator::Create(Renderer* renderer, std::uint32_t views)
{
    if (allocCounters_) { return; } // already created (persistent)
    if (!renderer || !renderer->GetDevice()) { return; }
    ID3D12Device* dev = renderer->GetDevice();

    // Same story as PageProj: the multi-draw path leaves this in COPY_SOURCE. Combined.
    physOwner_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PhysOwner"), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr);
    physLastFrame_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PhysLastFrame"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    freeList_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.FreeList"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    needsRender_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.NeedsRender"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    allocCounters_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kAllocCounterWords, L"VSM.AllocCounters"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    levelBounds_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::LevelBoundsWords(views), L"VSM.LevelBounds"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    pageDetail_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PageDetail"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    if (!physOwner_ || !physLastFrame_ || !freeList_ || !needsRender_ || !allocCounters_ || !levelBounds_ || !pageDetail_)
    {
        physOwner_.Reset(); physLastFrame_.Reset(); freeList_.Reset();
        needsRender_.Reset(); allocCounters_.Reset(); levelBounds_.Reset(); pageDetail_.Reset();
        return;
    }
    // Plan S10e: one readback slot of the counters per frame in flight, persistently mapped (dynamic resolution).
    {
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = vsm::kAllocCounterWords * sizeof(std::uint32_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (UINT i = 0; i < render::kFrameCount; ++i)
        {
            countersReadbackValid_[i] = false;
            if (SUCCEEDED(gpu::CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, MemTag::ShadowVsm, L"VSM.AllocCountersReadback", IID_PPV_ARGS(countersReadback_[i].ReleaseAndGetAddressOf()))))
            {
                void* p = nullptr;
                if (SUCCEEDED(countersReadback_[i]->Map(0, nullptr, &p))) { countersReadbackPtr_[i] = static_cast<const std::uint32_t*>(p); }
            }
        }
    }

    // One non-shader-visible heap for the alloc-state UAVs (staged into the frame heap per
    // dispatch alongside the existing pageTable/request UAVs) and the level bounds' SRV.
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 8;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.AllocUavHeap", IID_PPV_ARGS(allocUavHeap_.GetAddressOf()))) || !allocUavHeap_)
    {
        allocUavHeap_.Reset();
        return;
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = allocUavHeap_->GetCPUDescriptorHandleForHeapStart();
    auto makeUav = [&](ID3D12Resource* res, std::uint32_t numUints, UINT slot)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h{ base.ptr + static_cast<SIZE_T>(slot) * incr };
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.FirstElement = 0;
        ud.Buffer.NumElements = numUints;
        ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateUnorderedAccessView(res, nullptr, &ud, h);
        return h;
    };
    physOwnerUav_     = makeUav(physOwner_.Get(),     vsm::kPoolPageCount, 0);
    physLastFrameUav_ = makeUav(physLastFrame_.Get(), vsm::kPoolPageCount, 1);
    freeListUav_      = makeUav(freeList_.Get(),      vsm::kPoolPageCount, 2);
    needsRenderUav_   = makeUav(needsRender_.Get(),   vsm::kPoolPageCount, 3);
    allocCountersUav_ = makeUav(allocCounters_.Get(), vsm::kAllocCounterWords, 4);
    levelBoundsUav_   = makeUav(levelBounds_.Get(), vsm::LevelBoundsWords(views), 5);
    pageDetailUav_    = makeUav(pageDetail_.Get(), vsm::kPoolPageCount, 7);
    levelBoundsSrv_   = D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + static_cast<SIZE_T>(6u) * incr };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = vsm::LevelBoundsWords(views);
        sd.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateShaderResourceView(levelBounds_.Get(), &sd, levelBoundsSrv_);
    }
}

// R20.2b: were VirtualShadowMap::EnsureShaderResources' lines.
void VsmPageAllocator::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    auto makeCompute = [&](const wchar_t* file)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = file;
        cd.csEntry = "CSMain";
        return mm->GetOrCreateCompute(renderer, cd);
    };
    allocInitMat_  = makeCompute(L"shaders/vsm_page_alloc_init_cs.hlsl");
    allocTouchMat_ = makeCompute(L"shaders/vsm_page_alloc_touch_cs.hlsl");
    allocFreeMat_  = makeCompute(L"shaders/vsm_page_alloc_freelist_cs.hlsl");
    allocMapMat_   = makeCompute(L"shaders/vsm_page_alloc_map_cs.hlsl");
    allocBoundsMat_ = makeCompute(L"shaders/vsm_page_bounds_cs.hlsl");
    allocPropagateMat_ = makeCompute(L"shaders/vsm_page_propagate_cs.hlsl");
    allocRemapMat_ = makeCompute(L"shaders/vsm_page_alloc_remap_cs.hlsl"); // S10c (optional: without it moved lights re-render)
}

bool VsmPageAllocator::KernelsReady() const
{
    auto ok = [](const std::shared_ptr<Material>& m) { return m && m->GetPipelineState(); };
    return ok(allocInitMat_) && ok(allocTouchMat_) && ok(allocFreeMat_) && ok(allocMapMat_);
}

void VsmPageAllocator::DropKernels()
{
    allocInitMat_.reset(); allocTouchMat_.reset(); allocFreeMat_.reset(); allocMapMat_.reset();
}

bool VsmPageAllocator::RemapKernelReady() const { return allocRemapMat_ && allocRemapMat_->GetPipelineState(); }

bool VsmPageAllocator::BoundsKernelReady() const { return allocBoundsMat_ && allocBoundsMat_->GetPipelineState(); }

// R20.2b: were VirtualShadowMap::ReleaseResources' lines.
void VsmPageAllocator::Release()
{
    physOwner_.Reset();
    physLastFrame_.Reset();
    freeList_.Reset();
    needsRender_.Reset();
    allocCounters_.Reset();
    levelBounds_.Reset();
    pageDetail_.Reset();
    allocUavHeap_.Reset();
    allocInitialized_ = false; // fresh alloc buffers need the one-shot page-table/owner init again
    for (UINT i = 0; i < render::kFrameCount; ++i)
    {
        countersReadback_[i].Reset(); // S10e
        countersReadbackPtr_[i] = nullptr;
        countersReadbackValid_[i] = false;
        countersLodBias_[i] = 0.0f;
    }
    // S10e: a fresh pool starts at full resolution (the bias was the old pool's answer).
    vsm::g_dynamicLodBias = 0.0f;
    lastFrameOverBudget_ = 0;
    poolOverflowLogged_ = false;
    dynamicRes_ = {};
    physOwnerUav_ = physLastFrameUav_ = freeListUav_ = needsRenderUav_ = allocCountersUav_ = levelBoundsUav_ = levelBoundsSrv_ = pageDetailUav_ = {};
}

// R20.2b: was VirtualShadowMap::RecordPageAllocate's body.
bool VsmPageAllocator::Record(Renderer* renderer, ID3D12GraphicsCommandList* cl, const RecordInputs& in)
{
    if (!allocCounters_ || !allocUavHeap_) { return false; }
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!allocInitMat_ || !allocTouchMat_ || !allocFreeMat_ || !allocMapMat_) { return false; }

    const std::uint32_t numEntries = in.pageTableEntries;
    const std::uint32_t numPages = vsm::kPoolPageCount;
    const std::uint32_t curFrame = static_cast<std::uint32_t>(renderer->GetTotalFrameNumber());

    // pass-flow S3c: the six alloc buffers' barriers (whatever this frame actually needs) come
    // from the compiled alloc point, emitted wholesale.
    renderer->EmitPoint(cl, in.pointAlloc);

    // vsm_page_alloc_common.hlsli VsmAllocCB; then the views in use (in.active, all 0 = every view) and the map pass's phase.
    struct AllocCB { std::uint32_t numEntries, numPages, curFrame, lruThreshold, redrawUnrequestedFrames, coarseBase, coarseCache, summaryBase, numViews,
                     viewsLowEnd, viewsHighBegin, viewsHighEnd, mapPhase; };
    // The last render's per-page verdict (the free list frees what was redrawn for nobody); without it, that rule is off.
    const bool dirtyKnown = in.perPageDirty && in.perPageDirtyUav.ptr != 0;
    const auto makeCB = [&](std::uint32_t mapPhase)
    {
        return AllocCB{ numEntries, numPages, curFrame, vsm::g_lruThreshold, dirtyKnown ? vsm::g_redrawUnrequestedFrames : 0u, in.coarseRequestBase, vsm::g_coarseCacheDynamic ? 1u : 0u,
                        in.summaryRequestBase, in.views, in.active.lowEnd, in.active.highBegin, in.active.highEnd, mapPhase };
    };
    auto writeCB = [&](std::uint8_t* dst)
    {
        const AllocCB c = makeCB(0u);
        std::memcpy(dst, &c, sizeof(c));
    };
    const UINT cbSize = static_cast<UINT>(sizeof(AllocCB));
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};

    {
    GPU_SCOPE(cl, ProfilerScopes::kVsmRequestAlloc); // remap, touch, free list, map
    // Plan S10c: lights that changed view take their pages along (PlanViewRemap), before the touch pass reads the table:
    // pass 0 clears the moving entries and frees what an arrival would collide with, pass 1 re-owns and re-enters.
    // Plan S9e: the remap rides this frame's request slot (bits.w of every view, RecordPageRequest wrote it); the clipmap's
    // pan the same (bits.z).
    if (in.remapOrPan && allocRemapMat_ && in.remapViews.ptr != 0)
    {
        struct RemapCB { std::uint32_t numPages, pass, numViews, pad0; };
        for (std::uint32_t pass = 0; pass < 2u; ++pass)
        {
            RecordComputeDispatch(renderer, cl, allocRemapMat_.get(), static_cast<UINT>(sizeof(RemapCB)),
                [&](std::uint8_t* dst)
                {
                    const RemapCB c{ vsm::kPoolPageCount, pass, in.views, 0u };
                    std::memcpy(dst, &c, sizeof(c));
                },
                { in.remapViews },
                { physOwnerUav_, in.pageTableUav, in.physOwnerPrevUav },
                D3D12_GPU_DESCRIPTOR_HANDLE{},
                vsm::kPoolPageCount, 1,
                in.pageTable);
            renderer->UAVBarrier(cl, physOwner_.Get());
            renderer->UAVBarrier(cl, in.physOwnerPrev);
        }
    }

    // Pass 0 (one-shot): clear the page table + mark all physical pages free. Persists across
    // frames + level switches (the pool IS the cache), so this runs exactly once.
    if (!allocInitialized_)
    {
        RecordComputeDispatch(renderer, cl, allocInitMat_.get(), cbSize, writeCB,
            {},
            { in.pageTableUav, physOwnerUav_, physLastFrameUav_ },
            noSampler,
            vsm::kClearRowGroups * kComputeDispatchGroupSize, // the helper divides by 8; the shader's group is 64 x 1, its rows VSM_CLEAR_ROW_THREADS
            (numEntries + vsm::kClearRowGroups * 64u - 1u) / (vsm::kClearRowGroups * 64u) * kComputeDispatchGroupSize,
            in.pageTable);
        renderer->UAVBarrier(cl, physOwner_.Get());
        renderer->UAVBarrier(cl, physLastFrame_.Get());
        allocInitialized_ = true;
        // An event: the first frame of a pool, a level switch, a flush of the page cache (tessy.lod) -- each one whole
        // redraw of every requested page, and nothing else says it happened.
        LOG_INFO(logging::LogCategory::RenderShadow, "vsm pages: one-shot init -- the page table cleared, every physical page "
                 "freed (frame {})", renderer->GetTotalFrameNumber());
    }

    // Touch and allocate go by the words of the request's summary (the helper divides by 8; their group is 64 x 1).
    const std::uint32_t wordThreads = (in.summaryWords + 63u) / 64u * kComputeDispatchGroupSize;

    // Pass 1 (touch): keep resident+requested pages alive (LRU) + reset this frame's counters.
    RecordComputeDispatch(renderer, cl, allocTouchMat_.get(), cbSize, writeCB,
        {},
        { in.requestUav, in.pageTableUav, physLastFrameUav_, allocCountersUav_ },
        noSampler,
        wordThreads, 1,
        physLastFrame_.Get());
    renderer->UAVBarrier(cl, allocCounters_.Get());

    // Pass 2 (build free list): UE's available list -- free the pages older than the LRU age, then list the empty
    // pages and the cached ones nobody asked for this frame in the order pass 3 takes them (empty first, then least
    // recently requested). ONE group of 1024 threads sorts the whole pool in groupshared, two pages a thread.
    static_assert(vsm::kPoolPageCount == 2048u, "vsm_page_alloc_freelist_cs.hlsl and vsm_page_bounds_cs.hlsl walk the pool as 1024 threads x 2");
    RecordComputeDispatch(renderer, cl, allocFreeMat_.get(), cbSize, writeCB,
        {},
        { physOwnerUav_, physLastFrameUav_, in.pageTableUav, freeListUav_, allocCountersUav_,
          dirtyKnown ? in.perPageDirtyUav : freeListUav_, // unread when !dirtyKnown (the CB turns the rule off)
          in.requestUav }, // a page in use no pixel asked for goes to the list's bottom (the coarse pages yield)
        noSampler,
        1, 1,
        freeList_.Get());
    renderer->UAVBarrier(cl, allocCounters_.Get());
    renderer->UAVBarrier(cl, in.pageTable);
    renderer->UAVBarrier(cl, physOwner_.Get());

    // Pass 3 (allocate): map each requested-but-not-resident page to a free physical page + append
    // it to the needs-render list -- the pages pixels asked for first, then those asked for only as coarse ones, from what
    // the first left (the light grid plan's L3, found item 1: 3072 coarse pages of 512 shadowed points took the pool from
    // the pixels' ~1010; vsm_page_alloc_map_cs.hlsl).
    for (std::uint32_t phase = 0; phase < 2u; ++phase)
    {
        RecordComputeDispatch(renderer, cl, allocMapMat_.get(), cbSize,
            [&](std::uint8_t* dst) { const AllocCB c = makeCB(phase); std::memcpy(dst, &c, sizeof(c)); },
            {},
            { in.requestUav, in.pageTableUav, physOwnerUav_, physLastFrameUav_, freeListUav_, needsRenderUav_, allocCountersUav_ },
            noSampler,
            wordThreads, 1,
            needsRender_.Get());
        renderer->UAVBarrier(cl, physOwner_.Get());
        renderer->UAVBarrier(cl, in.pageTable);
        renderer->UAVBarrier(cl, allocCounters_.Get());
    }
    } // VsmPageRequest.Alloc

    // The rect each (view, mip) has pages in, after this frame's mappings: the propagate below and the scatter walk inside it.
    if (allocBoundsMat_)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmRequestBounds);
        RecordComputeDispatch(renderer, cl, allocBoundsMat_.get(), cbSize, writeCB,
            {},
            { physOwnerUav_, levelBoundsUav_, in.requestUav, pageDetailUav_ },
            noSampler,
            1, 1,
            levelBounds_.Get());
        renderer->UAVBarrier(cl, pageDetail_.Get());
    }

    // Pass 4 (propagate): give every UNMAPPED clipmap page a pointer to the nearest mapped page of
    // a coarser level. Must run AFTER pass 3, or it would miss this frame's new mappings, and it
    // rewrites every non-mapped clipmap page unconditionally because the table persists across
    // frames (a pointer left from last frame may name a page that now belongs to someone else).
    // See shaders/vsm_page_propagate_cs.hlsl for why the read/write race is benign.
    // Gated on SMRT being ON. Nothing else reads the fallback bit -- every existing consumer tests
    // "mapped here" (bit 31), which these entries never set -- so with SMRT off this dispatch would
    // be pure cost for output nobody reads.
    const vsm::ClipmapSquares* squares = in.squares;
    if (vsm::g_smrtRayCount > 0u && allocPropagateMat_ && allocBoundsMat_ && squares && squares->count > 0)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmRequestPropagate);
        renderer->UAVBarrier(cl, in.pageTable);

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
        RecordComputeDispatch(renderer, cl, allocPropagateMat_.get(),
            static_cast<UINT>(sizeof(PropagateCB)), writePropagateCB,
            {},
            { in.pageTableUav, levelBoundsUav_ },
            noSampler,
            (propagateThreads + 63u) / 64u * kComputeDispatchGroupSize, 1, // the helper divides by 8; the shader's group is 64 x 1
            in.pageTable);
    }

    // Plan S10e: this frame's counters into its readback slot (UpdateDynamicResolution reads it kFrameCount frames on).
    // The points are emitted whatever happens between them -- a declared point left unrecorded desynchronises the graph.
    if (in.counters)
    {
        renderer->EmitPoint(cl, in.countersCopy);
        const UINT f = renderer->GetCurrentFrameIndex();
        if (f < render::kFrameCount && countersReadback_[f])
        {
            cl->CopyBufferRegion(countersReadback_[f].Get(), 0, allocCounters_.Get(), 0,
                                 static_cast<UINT64>(vsm::kAllocCounterWords) * sizeof(std::uint32_t));
            countersReadbackValid_[f] = true;
            countersLodBias_[f] = vsm::g_dynamicLodBias;
        }
        renderer->EmitPoint(cl, in.countersRestore);
    }
    return true;
}

void VsmPageAllocator::UpdateDynamicResolution(Renderer* renderer)
{
    if (!renderer) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount || !countersReadbackValid_[f] || !countersReadbackPtr_[f]) { return; }
    // The slot's frame retired (BeginFrame waited on it): read what its allocation saw, then let this frame's copy
    // overwrite it. UE's message carries the free count (negative when requests were refused) and the bias it used.
    countersReadbackValid_[f] = false;
    const std::int32_t freePages = static_cast<std::int32_t>(countersReadbackPtr_[f][0]);
    const float usedBias = countersLodBias_[f];
    const float pool = static_cast<float>(vsm::kPoolPageCount);
    const float load = 1.0f - static_cast<float>(freePages) / pool;
    dynamicRes_.poolLoad = load;
    dynamicRes_.refused = freePages < 0 ? -freePages : 0;
    dynamicRes_.valid = true;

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
        if (load <= maxLoad && frame - lastFrameOverBudget_ > kFramesBeforeUp)
        {
            bias += (target - bias) * kUpLerp;
        }
        else if (load > maxLoad)
        {
            lastFrameOverBudget_ = frame;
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
    dynamicRes_.settling = dynamicRes_.refused > 0 || std::abs(wanted - bias) > kSettledBias ||
                           std::abs(bias - usedBias) > kSettledBias;
    vsm::g_dynamicLodBias = bias;
    dynamicRes_.lodBias = bias;

    // UE warns once per overflow episode (the same wording's facts): requests the pool could not serve read as lit.
    if (dynamicRes_.refused > 0)
    {
        if (!poolOverflowLogged_)
        {
            LOG_WARNING(logging::LogCategory::RenderShadow,
                        "VSM page pool overflow: {} page allocations were not served this frame (pool {} pages) -- the "
                        "pages read as lit until the dynamic resolution bias ({:.2f}, max {:.2f}) catches up",
                        dynamicRes_.refused, vsm::kPoolPageCount, bias, maxBias);
            poolOverflowLogged_ = true;
        }
    }
    else
    {
        poolOverflowLogged_ = false;
    }
}
