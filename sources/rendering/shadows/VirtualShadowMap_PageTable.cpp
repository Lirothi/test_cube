// VirtualShadowMap: the page table -- the allocation pass, the clipmap's pan, the views' remap, the distant lights,
// the dynamic resolution.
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

void VirtualShadowMap::RecordPageAllocate(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                          const PageRequestPoints& pts,
                                          const vsm::ClipmapSquares* squares)
{
    if (!renderer || !cl || !IsAllocated() || !allocCounters_ || !allocUavHeap_) { return; }
    // Creation happens in EnsureFrameResources, before the graph runs (barrier plan step 4).
    if (!allocInitMat_ || !allocTouchMat_ || !allocFreeMat_ || !allocMapMat_) { return; }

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
    if ((pts.remap || pts.pan) && allocRemapMat_ && frameSlot < render::kFrameCount && viewDataSrv_[frameSlot * 2u].ptr != 0)
    {
        struct RemapCB { std::uint32_t numPages, pass, numViews, pad0; };
        for (std::uint32_t pass = 0; pass < 2u; ++pass)
        {
            RecordComputeDispatch(renderer, cl, allocRemapMat_.get(), static_cast<UINT>(sizeof(RemapCB)),
                [&](std::uint8_t* dst)
                {
                    const RemapCB c{ vsm::kPoolPageCount, pass, views_, 0u };
                    std::memcpy(dst, &c, sizeof(c));
                },
                { viewDataSrv_[frameSlot * 2u] },
                { physOwnerUav_, pageTableUav_, physOwnerPrevUav_ },
                D3D12_GPU_DESCRIPTOR_HANDLE{},
                vsm::kPoolPageCount, 1,
                pageTable_.Get());
            renderer->UAVBarrier(cl, physOwner_.Get());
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
    if (!allocInitialized_)
    {
        RecordComputeDispatch(renderer, cl, allocInitMat_.get(), cbSize, writeCB,
            {},
            { pageTableUav_, physOwnerUav_, physLastFrameUav_ },
            noSampler,
            vsm::kClearRowGroups * kComputeDispatchGroupSize, // the helper divides by 8; the shader's group is 64 x 1, its rows VSM_CLEAR_ROW_THREADS
            (numEntries + vsm::kClearRowGroups * 64u - 1u) / (vsm::kClearRowGroups * 64u) * kComputeDispatchGroupSize,
            pageTable_.Get());
        renderer->UAVBarrier(cl, physOwner_.Get());
        renderer->UAVBarrier(cl, physLastFrame_.Get());
        allocInitialized_ = true;
    }

    // Touch and allocate go by the words of the request's summary (the helper divides by 8; their group is 64 x 1).
    const std::uint32_t wordThreads = (SummaryWords() + 63u) / 64u * kComputeDispatchGroupSize;

    // Pass 1 (touch): keep resident+requested pages alive (LRU) + reset this frame's counters.
    RecordComputeDispatch(renderer, cl, allocTouchMat_.get(), cbSize, writeCB,
        {},
        { requests_.Uav(), pageTableUav_, physLastFrameUav_, allocCountersUav_ },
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
        { physOwnerUav_, physLastFrameUav_, pageTableUav_, freeListUav_, allocCountersUav_,
          dirtyKnown ? perPageDirtyUav_ : freeListUav_ }, // unread when !dirtyKnown (the CB turns the rule off)
        noSampler,
        1, 1,
        freeList_.Get());
    renderer->UAVBarrier(cl, allocCounters_.Get());
    renderer->UAVBarrier(cl, pageTable_.Get());
    renderer->UAVBarrier(cl, physOwner_.Get());

    // Pass 3 (allocate): map each requested-but-not-resident page to a free physical page + append
    // it to the needs-render list.
    RecordComputeDispatch(renderer, cl, allocMapMat_.get(), cbSize, writeCB,
        {},
        { requests_.Uav(), pageTableUav_, physOwnerUav_, physLastFrameUav_, freeListUav_, needsRenderUav_, allocCountersUav_ },
        noSampler,
        wordThreads, 1,
        needsRender_.Get());
    renderer->UAVBarrier(cl, physOwner_.Get());

    // The rect each (view, mip) has pages in, after this frame's mappings: the propagate below and the scatter walk inside it.
    if (allocBoundsMat_)
    {
        RecordComputeDispatch(renderer, cl, allocBoundsMat_.get(), cbSize, writeCB,
            {},
            { physOwnerUav_, levelBoundsUav_, requests_.Uav(), pageDetailUav_ },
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
    if (vsm::g_smrtRayCount > 0u && allocPropagateMat_ && allocBoundsMat_ && squares && squares->count > 0)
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
        RecordComputeDispatch(renderer, cl, allocPropagateMat_.get(),
            static_cast<UINT>(sizeof(PropagateCB)), writePropagateCB,
            {},
            { pageTableUav_, levelBoundsUav_ },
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
        if (f < render::kFrameCount && countersReadback_[f])
        {
            cl->CopyBufferRegion(countersReadback_[f].Get(), 0, allocCounters_.Get(), 0, 4ull * sizeof(std::uint32_t));
            countersReadbackValid_[f] = true;
            countersLodBias_[f] = vsm::g_dynamicLodBias;
        }
        renderer->EmitPoint(cl, pts.countersRestore);
    }

    // Step 20 debug: sample the request bitfield + alloc counters a few frames later.
    requests_.RecordDebugReadback(renderer, cl, { pts.readback, pts.readbackCopy, pts.readbackRestore }, RequestLayout(),
                                  allocCounters_.Get(), physOwner_.Get()); // R20.1
}

void VirtualShadowMap::PlanClipmapPan(const vsm::ClipmapSquares* squares)
{
    lightCache_.panPending_ = false;
    lightCache_.clipmapPan_.fill(0u);
    if (!squares || squares->count != vsm::kNumClipmapLevels) { lightCache_.panSnapValid_ = false; return; }
    const bool canPan = vsm::g_clipmapPan && IsAllocated() && allocRemapMat_ && allocRemapMat_->GetPipelineState() &&
                        physOwnerPrev_ && physOwnerPrevUav_.ptr != 0;
    for (std::uint32_t l = 0; l < vsm::kNumClipmapLevels; ++l)
    {
        const int s = squares->snapX[l] - lightCache_.panSnapX_[l];
        const int t = squares->snapY[l] - lightCache_.panSnapY_[l];
        if (lightCache_.panSnapValid_ && canPan && (s != 0 || t != 0))
        {
            // A radius is a quarter of the side: 32 pages. The light frame's y runs against the page rows.
            const int dx = std::clamp(-s * static_cast<int>(vsm::kClipmapPagesAxis / 4u), -16383, 16383);
            const int dy = std::clamp(t * static_cast<int>(vsm::kClipmapPagesAxis / 4u), -16383, 16383);
            lightCache_.clipmapPan_[l] = (1u << 31u) | static_cast<std::uint32_t>(dx + 16384) | (static_cast<std::uint32_t>(dy + 16384) << 15u);
            lightCache_.panPending_ = true;
        }
        lightCache_.panSnapX_[l] = squares->snapX[l];
        lightCache_.panSnapY_[l] = squares->snapY[l];
    }
    lightCache_.panSnapValid_ = true;
}

void VirtualShadowMap::PlanViewRemap(std::uint64_t frame)
{
    constexpr std::uint32_t kKeep = vsm::kRemapKeep;
    constexpr std::uint32_t kDrop = vsm::kRemapDrop;
    const std::uint32_t kViews = views_; // plan S9e: every per-view vector is this long
    lightCache_.remapPending_ = false;
    lightCache_.prevVpRemapPending_ = false;
    // A parked view is due when a render could have changed its pages unseen, or its light stayed away longer than UE's
    // MaxLightAgeSinceLastRequest (kept while frame - lastReferenced <= age: parked on frame F = last referenced F - 1).
    const auto parkedDue = [&](std::uint32_t v)
    {
        return lightCache_.parkedStale_ || frame - lightCache_.parkedSince_[v] >= vsm::g_maxLightAgeFrames;
    };
    bool anyDue = false;
    for (std::uint32_t v = 0; v < kViews && lightCache_.parkedCount_ > 0u && !anyDue; ++v)
    {
        anyDue = lightCache_.parkedOwners_[v] != kNoViewOwner && parkedDue(v);
    }
    if (lightCache_.nextViewOwners_ == lightCache_.appliedViewOwners_ && !anyDue) { return; }
    // Without the pass (or its last-owner view) the pages stay put and the lights that moved re-render, as before S10c;
    // parked pages are left to the LRU.
    const bool canRemap = vsm::g_lightPageRemap && IsAllocated() && allocRemapMat_ && allocRemapMat_->GetPipelineState() &&
                          physOwnerPrev_ && physOwnerPrevUav_.ptr != 0;
    if (!canRemap)
    {
        std::fill(lightCache_.parkedOwners_.begin(), lightCache_.parkedOwners_.end(), kNoViewOwner);
        lightCache_.parkedCount_ = 0;
        lightCache_.parkedStale_ = false;
        lightCache_.appliedViewOwners_ = lightCache_.nextViewOwners_;
        return;
    }

    std::fill(lightCache_.viewRemap_.begin(), lightCache_.viewRemap_.end(), kKeep);
    std::vector<std::uint8_t> arrival(kViews, 0u);
    std::uint32_t moved = 0, parked = 0, returned = 0, expired = 0, stale = 0;
    const auto unpark = [&](std::uint32_t v) { lightCache_.parkedOwners_[v] = kNoViewOwner; --lightCache_.parkedCount_; };
    const auto park = [&](std::uint32_t v, std::uint32_t owner, std::uint64_t since)
    {
        lightCache_.parkedOwners_[v] = owner;
        lightCache_.parkedSince_[v] = since;
        ++lightCache_.parkedCount_;
    };
    // A view to park on: no light this frame, nothing arriving, nothing parked -- from the top, past the lights in use
    // and out of every pass's range when there is room. Its own leftovers (an older light's) go (the arrival rule).
    const auto freeView = [&]() -> std::uint32_t
    {
        for (std::uint32_t s = kViews; s-- > 0u;)
        {
            if (!vsm::IsClipmapView(s) && lightCache_.nextViewOwners_[s] == kNoViewOwner && !arrival[s] &&
                lightCache_.parkedOwners_[s] == kNoViewOwner) { return s; }
        }
        return kViews;
    };
    const auto inNext = [&](std::uint32_t owner)
    {
        return std::find(lightCache_.nextViewOwners_.begin(), lightCache_.nextViewOwners_.end(), owner) != lightCache_.nextViewOwners_.end();
    };

    // 1. Parked pages nothing vouches for any more go (UE drops the cache entry, and its pages with it).
    for (std::uint32_t v = 0; v < kViews; ++v)
    {
        if (lightCache_.parkedOwners_[v] == kNoViewOwner || !parkedDue(v)) { continue; }
        lightCache_.viewRemap_[v] = kDrop;
        ++(lightCache_.parkedStale_ ? stale : expired);
        unpark(v);
    }
    lightCache_.parkedStale_ = false;

    // 2. A light at a new view takes its pages along: from its old view (its slot changed), or from where they are
    //    parked (it is back in time). Back on the very view they are parked on, nothing moves.
    for (std::uint32_t w = 0; w < kViews; ++w)
    {
        const std::uint32_t owner = lightCache_.nextViewOwners_[w];
        if (owner == kNoViewOwner || lightCache_.appliedViewOwners_[w] == owner) { continue; }
        std::uint32_t from = kViews;
        for (std::uint32_t u = 0; u < kViews; ++u) // a frame the shadowed set changed: views^2 at most
        {
            if (u != w && lightCache_.appliedViewOwners_[u] == owner) { from = u; break; }
        }
        if (from == kViews)
        {
            for (std::uint32_t p = 0; p < kViews && lightCache_.parkedCount_ > 0u; ++p)
            {
                if (lightCache_.parkedOwners_[p] != owner) { continue; }
                unpark(p);
                ++returned;
                if (p != w) { from = p; }
                break;
            }
        }
        if (from < kViews)
        {
            lightCache_.viewRemap_[from] = w;
            arrival[w] = 1u;
            ++moved;
        }
    }

    // 3. A light that left parks its pages where they are while nobody takes the view...
    const bool parking = vsm::g_maxLightAgeFrames > 0u;
    std::vector<std::uint8_t> departed(kViews, 0u);
    for (std::uint32_t u = 0; u < kViews; ++u)
    {
        const std::uint32_t owner = lightCache_.appliedViewOwners_[u];
        if (owner == kNoViewOwner || lightCache_.nextViewOwners_[u] == owner || inNext(owner)) { continue; }
        departed[u] = 1u;
        if (parking && lightCache_.nextViewOwners_[u] == kNoViewOwner && !arrival[u])
        {
            park(u, owner, frame);
            ++parked;
            departed[u] = 0u;
        }
    }
    // 4. ...parked pages a light now lands on move to a free view (or go: they would share its virtual pages)...
    for (std::uint32_t p = 0; p < kViews && lightCache_.parkedCount_ > 0u; ++p)
    {
        if (lightCache_.parkedOwners_[p] == kNoViewOwner || lightCache_.nextViewOwners_[p] == kNoViewOwner) { continue; }
        const std::uint32_t owner = lightCache_.parkedOwners_[p];
        const std::uint64_t since = lightCache_.parkedSince_[p];
        unpark(p);
        const std::uint32_t s = freeView();
        if (s == kViews) { continue; }
        lightCache_.viewRemap_[p] = s;
        arrival[s] = 1u;
        park(s, owner, since);
        ++moved;
    }
    // 5. ...and so do the pages of a light that left a view someone else takes.
    for (std::uint32_t u = 0; u < kViews && parking; ++u)
    {
        if (!departed[u]) { continue; }
        const std::uint32_t s = freeView();
        if (s == kViews) { break; } // every view is in use: they go, as before S10c
        lightCache_.viewRemap_[u] = s;
        arrival[s] = 1u;
        park(s, lightCache_.appliedViewOwners_[u], frame);
        ++parked;
        ++moved;
    }

    // A view something lands on, whose own pages do not move out: free them (that light left for good, or an older
    // light's leftovers are ageing out) -- the arrivals would share its virtual pages.
    std::uint32_t dropped = 0;
    for (std::uint32_t u = 0; u < kViews; ++u)
    {
        if (arrival[u] && lightCache_.viewRemap_[u] == kKeep) { lightCache_.viewRemap_[u] = kDrop; }
        if (lightCache_.viewRemap_[u] == kDrop) { ++dropped; }
    }
    if (moved > 0u || dropped > 0u)
    {
        lightCache_.remapPending_ = true;
        lightCache_.prevVpRemapPending_ = moved > 0u;
        lightCache_.remapStats_.moved += moved;
        lightCache_.remapStats_.dropped += dropped;
        ++lightCache_.remapStats_.frames;
    }
    lightCache_.remapStats_.parked += parked;
    lightCache_.remapStats_.returned += returned;
    lightCache_.remapStats_.expired += expired;
    lightCache_.remapStats_.stale += stale;
    if (moved > 0u || dropped > 0u || parked > 0u || returned > 0u)
    {
        LOG_DEBUG(logging::LogCategory::RenderShadow,
                  "VSM: {} view(s) moved, {} freed; {} parked, {} back, {} expired, {} stale ({} parked now)",
                  moved, dropped, parked, returned, expired, stale, lightCache_.parkedCount_);
    }
    lightCache_.appliedViewOwners_ = lightCache_.nextViewOwners_;
}

void VirtualShadowMap::PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const DirectX::XMFLOAT3& camPos, const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame)
{
    lightCache_.distantMask_.clear();
    lightCache_.distantUpdate_.clear();
    lightCache_.distantScratch_.clear();
    // Plan S9e: a word per 32 views, allocated only on a frame some light is distant (the setup reads none otherwise).
    const auto bit = [this](std::vector<std::uint32_t>& m, std::uint32_t v)
    {
        if (m.empty()) { m.assign((views_ + 31u) / 32u, 0u); }
        m[v >> 5u] |= 1u << (v & 31u);
    };
    const auto lightKey = [](std::uint32_t owner) { return (owner & 0x80000000u) != 0u ? (owner & ~7u) : owner; };
    const std::uint32_t n = (views && vsm::g_distantLightMode != 0)
        ? std::min({ viewCount, views_, static_cast<std::uint32_t>(lightCache_.appliedViewOwners_.size()) }) : 0u;
    const float bias = vsm::LocalMipBias();

    // GetConservativeMipLevelLocal: the camera pixel at the sphere's near side (view depth - radius, not below 0) over
    // the light's radius as the receiver's light-space depth -- the finest mip any receiver of this light can ask for.
    // With the distance select (vsm.localMipFromPixel 0) the same bound in its own terms: the sphere's nearest point.
    for (std::uint32_t v = 0; v < n; ++v)
    {
        if (vsm::IsClipmapView(v) || views[v].params.x < 0.5f) { continue; }
        const std::uint32_t owner = lightCache_.appliedViewOwners_[v];
        const DirectX::XMFLOAT4& s = views[v].cull;
        if (owner == kNoViewOwner || s.w <= 0.0f) { continue; }
        const float dx = s.x - camPos.x, dy = s.y - camPos.y, dz = s.z - camPos.z;
        std::uint32_t mip = 0;
        if (vsm::g_localMipFromPixel)
        {
            const float nearDepth = std::max(0.0f, dx * camForward.x + dy * camForward.y + dz * camForward.z - s.w);
            mip = vsm::LocalMipFromPixel(nearDepth * pixelRadiusPerDepth, views[v].params.w, s.w, bias + views[v].mip.x);
        }
        else
        {
            const float nearDist = std::max(std::sqrt(dx * dx + dy * dy + dz * dz) - s.w, 1e-3f);
            const float level = std::floor(std::log2(nearDist / std::max(vsm::LocalRefDist(), 1e-3f))) + static_cast<float>(vsm::kDistanceMarkShift);
            mip = static_cast<std::uint32_t>(std::clamp(level, 0.0f, static_cast<float>(vsm::kMaxMipLevel)));
        }
        if (mip < vsm::kMaxMipLevel) { continue; }
        bit(lightCache_.distantMask_, v);
        const std::uint32_t key = lightKey(owner);
        if (std::none_of(lightCache_.distantScratch_.begin(), lightCache_.distantScratch_.end(), [&](const DistantLight& d) { return d.key == key; }))
        {
            lightCache_.distantScratch_.push_back(DistantLight{ key, 0u, false });
        }
    }

    // Who redraws: a light that just turned distant (UE: its cache key changed -- not counted in the budget), then the
    // longest-waiting of the rest, up to the budget (UE's priority queue by frames since last scheduled).
    std::uint32_t turned = 0;
    for (DistantLight& d : lightCache_.distantScratch_)
    {
        const auto was = std::find_if(lightCache_.distantLights_.begin(), lightCache_.distantLights_.end(), [&](const DistantLight& o) { return o.key == d.key; });
        if (was == lightCache_.distantLights_.end()) { d.lastUpdate = frame; d.scheduled = true; ++turned; }
        else { d.lastUpdate = was->lastUpdate; }
    }
    std::uint32_t budget = vsm::g_maxDistantUpdatesPerFrame < 0 ? 0xFFFFFFFFu
                                                                 : static_cast<std::uint32_t>(vsm::g_maxDistantUpdatesPerFrame);
    while (budget > 0u)
    {
        DistantLight* oldest = nullptr;
        for (DistantLight& d : lightCache_.distantScratch_)
        {
            if (!d.scheduled && (!oldest || d.lastUpdate < oldest->lastUpdate)) { oldest = &d; }
        }
        if (!oldest) { break; }
        oldest->scheduled = true;
        oldest->lastUpdate = frame;
        --budget;
    }
    std::uint32_t scheduled = 0;
    for (std::uint32_t v = 0; v < n && !lightCache_.distantMask_.empty(); ++v)
    {
        if ((lightCache_.distantMask_[v >> 5u] & (1u << (v & 31u))) == 0u) { continue; }
        const std::uint32_t key = lightKey(lightCache_.appliedViewOwners_[v]);
        const auto d = std::find_if(lightCache_.distantScratch_.begin(), lightCache_.distantScratch_.end(), [&](const DistantLight& o) { return o.key == key; });
        if (d != lightCache_.distantScratch_.end() && d->scheduled) { bit(lightCache_.distantUpdate_, v); }
    }
    for (DistantLight& d : lightCache_.distantScratch_)
    {
        if (d.scheduled) { ++scheduled; }
        d.scheduled = false;
    }
    lightCache_.distantLights_.swap(lightCache_.distantScratch_);
    lightCache_.distantStats_.lights = static_cast<std::uint32_t>(lightCache_.distantLights_.size());
    lightCache_.distantStats_.updates += scheduled;
    lightCache_.distantStats_.turned += turned;
}

void VirtualShadowMap::UpdateDynamicResolution(Renderer* renderer)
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
