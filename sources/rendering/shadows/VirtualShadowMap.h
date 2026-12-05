#pragma once
#include "shaders/shared/capacities.h" // R18.9: the capacities HLSL sizes by too, one record

#include <algorithm>
#include <cstring> // WriteViewData's memcpy
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include "core/math/Math.h"
#include "rendering/core/RenderConstants.h"
#include "rhi/ResourceDeclarations.h"

#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/VsmLayout.h"   // R20.1a: the page layout, the GPU records
#include "rendering/shadows/VsmSettings.h" // R20.1a: the knobs
#include "rendering/shadows/VsmPageRequests.h" // R20.1: the page requests
#include "rendering/shadows/VsmLightCache.h" // R20.2a: the per-light page cache
#include "rendering/shadows/VsmPageAllocator.h" // R20.2b: the page allocation
#include "rendering/shadows/VsmPageRenderDecisions.h" // R20.3: the page render's decisions
#include "rendering/shadows/VsmPageTessy.h" // R20.3a: the page render's Tessy
#include "rendering/shadows/VsmPageHzb.h" // R20.3b: the pages' HZB occlusion
#include "rendering/shadows/VsmPageHistory.h" // R20.3c: the page render's history
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin
class Renderer;
class Material;
class Camera;
class GpuScene;
struct RenderGraphPassContext;
struct RenderContext;
namespace vfx { struct WindState; } // W5: global wind, folded into the per-page shadow view CB

// Rung 2 / Step 18: owns the PERSISTENT (cross-frame, NOT per-frame-tripled — the pool IS the
// cache) physical page pool + page table. Allocated once; still unused (no pass reads/writes
// them until Steps 19-22). Later steps add the screen-space page-request pass, allocation,
// virtual->physical sampling, and per-page caster rendering (reusing Rung 0's cull + indirect).
class VirtualShadowMap
{
public:
    // Allocate the pool + page table once (idempotent; persistent across level switches).
    void EnsureResources(Renderer* renderer);

    // Barrier plan step 4: create everything the Record* functions below used to create
    // lazily, at a point where the GPU is not mid-frame and nothing is recording. Call
    // once per frame BEFORE the render graph runs.
    //
    // Two reasons, in order of importance: a pass's Prepare callback can only register a
    // resource that already exists, and a lazy grow inside a recording body is what freed
    // the spot/point light buffers mid-render and produced the DXGI_DEVICE_HUNG that the
    // --scene-stress harness was built to catch. Idempotent and cheap when nothing changed.
    void EnsureFrameResources(Renderer* renderer, GpuScene* gpuScene);

    // Barrier plan step 5: VSM's own contribution to the page-request pass's Prepare. The
    // resources the Record* functions transition are private to VSM, so VSM registers them
    // rather than exposing every buffer just so SceneRenderer can list them. The context type
    // is forward-declared — the definition lives in the .cpp, which keeps RenderGraph.h out of
    // this header (it already includes Renderer.h, so including it here would be circular).
    //
    // pass-flow S3c: the request/alloc pass's barrier-point indices + the one-shot readback
    // decision, captured by PrepareRequestPass as it declares and carried into the record lambda
    // by the AddPass2 builder — the record bodies emit EmitPoint markers and name no states.
    struct PageRequestPoints {
        std::uint32_t base = 0;            // camera depth SRV + request buffer UAV
        std::uint32_t alloc = 0;           // the six alloc buffers -> UAV
        // Plan S10e: the alloc counters into this frame's readback slot, every frame (dynamic resolution).
        bool remap = false;                // S10c: this frame moves pages between views (PlanViewRemap)
        std::vector<std::uint32_t> viewRemap; // ...per OLD view: keep / drop / new view (filled only when `remap`)
        bool pan = false;                  // this frame some clipmap levels' centres snapped (PlanClipmapPan)
        std::array<std::uint32_t, vsm::kNumClipmapLevels> clipmapPan{}; // ...per level, how their pages move (bits.z)
        bool counters = false;
        std::uint32_t countersCopy = 0;    // counters -> COPY_SOURCE
        std::uint32_t countersRestore = 0; // ...and back to UAV
        bool readback = false;             // this frame runs the one-shot debug readback
        std::uint32_t readbackCopy = 0;    // request/counters/physOwner -> COPY_SOURCE
        std::uint32_t readbackRestore = 0; // ...and back to canonical after the copies
    };
    // Declares this frame's exact uses and returns the point indices. The caller (the AddPass2
    // builder) gates on VsmActive/IsAllocated BEFORE declaring anything, including the depth
    // read it registers itself.
    PageRequestPoints PrepareRequestPass(RenderGraphPassContext& ctx) const;
    // Barrier plan D1.1 → pass-flow S3: the page-render path's runtime decisions (VsmPageRenderDecisions.h; R20.3: a
    // header of its own, since the render's types fill and read it too).
    using PageRenderDecisions = VsmPageRenderDecisions;

    using TessyStats = VsmPageTessy::TessyStats; // R20.3a: the record is the page Tessy's (VsmPageTessy.h)

    // Registers this frame's exact resource uses AND returns the decisions they were derived
    // from. Call only on frames the pass will record (the AddPass2 builder gates both at once).
    PageRenderDecisions PrepareRenderPass(RenderGraphPassContext& ctx, GpuScene* gpuScene,
                                          const vfx::WindState* wind);
    // Step 24b: free every VSM GPU allocation (Legacy mode / teardown). MUST be at GPU idle.
    void ReleaseResources();
    bool IsAllocated() const { return pagePool_ != nullptr && pageTable_ != nullptr; }
    // Plan S9e: the views the page table, the request bits and the per-view records were made for (vsm::MaxVirtualViews
    // at EnsureResources); 0 while unallocated. A capacity change re-creates VSM (Scene::ReconcileShadowCapacity).
    std::uint32_t ViewCount() const { return views_; }

    // Resources + views for the future VSM passes; null/{0} until allocated.
    ID3D12Resource* PagePool() const { return pagePool_.Get(); }
    ID3D12Resource* PageTable() const { return pageTable_.Get(); }
    // Level switch: drop every page mapping — the next RecordPageAllocate re-runs the one-shot
    // init (page table zeroed, all physical pages freed). Cross-level pool content is garbage:
    // the new level's views reuse the same view slots, so its virtual page ids collide with
    // resident entries whose depths were rendered under the OLD level's viewProj/casters.
    void InvalidateAllPages() { allocator_.Invalidate(); hzb_.Invalidate(); }

    // S5b.2: the counters of frame N - kFrameCount -- [0] (caster, page) pairs the scatter
    // deferred, [1] pairs pass B drew, [2] pairs past the deferred-list capacity (drawn in A).
    const std::array<std::uint32_t, 4>& HzbStats() const { return hzb_.Stats(); }
    void PollHzbStats(Renderer* renderer); // once per frame, main thread (the Tessy counters too)
    bool HzbCullThisFrame() const { return hzb_.ThisFrame(); }
    const TessyStats& GetTessyStats() const { return tessy_.Stats(); }
    // Why tessy.vsm is not drawing clusters this frame (empty when it is, or when the knob is off).
    const char* TessyOffReason() const { return tessy_.OffReason(); }
    // N6: why tessy.raster 1 draws through the VS this frame (empty when the mesh shader draws, or the knob is 0).
    const char* TessyMsOffReason() const { return tessy_.MsOffReason(); }

    D3D12_CPU_DESCRIPTOR_HANDLE PagePoolDsv() const { return poolDsv_; }     // render pages (Step 22)
    D3D12_CPU_DESCRIPTOR_HANDLE PagePoolSrv() const { return poolSrv_; }     // sample (Step 21)
    D3D12_CPU_DESCRIPTOR_HANDLE PageTableSrv() const { return pageTableSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE PageTableUav() const { return pageTableUav_; } // written by Step 20

    // Step 19: run the screen-space page-request pass into `cl` (an open command list). Clears
    // the request bitfield, then for each visible pixel projects into every active shadow view
    // and marks the virtual page it needs. `constants` carries the camera, `views` the frame's shadow views (plan S9e:
    // uploaded with `pts`' page remap as this frame's request slot, which RecordPageAllocate's remap reads too);
    // `depthSrv` is the camera depth.
    void RecordPageRequest(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                           const vsm::PageRequestConstants& constants,
                           const vsm::ViewProjEntry* views, std::uint32_t viewCount, const PageRequestPoints& pts,
                           D3D12_CPU_DESCRIPTOR_HANDLE depthSrv, D3D12_CPU_DESCRIPTOR_HANDLE gb1Srv, D3D12_CPU_DESCRIPTOR_HANDLE gbAuxSrv,
                           UINT screenW, UINT screenH, const GpuScene* gpuScene);

    // Step 20: consume the request bitfield produced by RecordPageRequest (same command list,
    // right after it) and turn it into physical-page assignments with cross-frame caching: touch
    // resident+requested pages (LRU keep-alive), free LRU-stale pages back to a free list, then
    // allocate a physical page for each requested-but-not-resident page and append it to the
    // needs-render list (Step 22 input). Persists the page table + free-list/LRU state across
    // frames. Nothing samples/renders the pages yet (add-dormant). Also records the debug readback.
    // `squares` feeds the clipmap LOD fallback chain (pass 4); null or count 0 skips it, which is
    // the correct behaviour when the level has no sun. `active`: the views in use this frame (BuildVsmViews) -- the
    // page bounds and the debug sample walk only them.
    void RecordPageAllocate(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                            const PageRequestPoints& pts,
                            const vsm::ClipmapSquares* squares, const vsm::ActiveViews& active);

    // Step 22: render shadow casters into the resident physical pages. A setup compute builds a
    // per-page off-center projection + per-page indirect args (copied from Rung 0's per-view cull),
    // then the whole pool is cleared and each pool page is drawn via ExecuteIndirect (reusing
    // GpuScene's instance buffer + visible list + indirect depth VS) with its page-cell
    // viewport. `views` are the VSM local shadow views (spots then point faces) in slot order.
    // Same-frame, race-free (no readback). Correctness-first: re-renders every resident page each
    // frame (Step 23 will gate to changed pages only).
    // W5: `wind` (may be null) is copied into every page's PerView slot so the shadow VS sways
    // foliage casters exactly like the gbuffer does.
    // `active`: the views in use this frame (BuildVsmViews) -- the scatter's local targets.
    void RecordPageRender(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                          const vsm::ViewProjEntry* views, std::uint32_t viewCount,
                          const vfx::WindState* wind, const PageRenderDecisions& dec, const vsm::ActiveViews& active);

    // Step 19/20 (temporary): a few frames in, read back the request bitfield + allocation
    // counters and log the requested-page mip histogram + resident/newly-allocated/failed counts,
    // so caching is verifiable (resident stabilizes, newly-allocated ~0 when the scene is stable).
    // Re-armed periodically. Call once per frame (main thread).
    void PollPageRequestDebug(Renderer* renderer);

    // Local-light plan S10e: UE's dynamic resolution -- reads this frame slot's alloc counters (the frame that last
    // used the slot, kFrameCount ago) and moves vsm::g_dynamicLodBias. Once per frame on the main thread, after
    // BeginFrame waited on the slot and before any pass records (they read vsm::LocalRefDist()).
    void UpdateDynamicResolution(Renderer* renderer) { allocator_.UpdateDynamicResolution(renderer); } // R20.2b
    using DynamicResStats = VsmPageAllocator::DynamicResStats; // R20.2b: the record is the allocator's
    const DynamicResStats& DynamicRes() const { return allocator_.DynamicRes(); }
    // S10e: the pool has not settled -- requests were refused, or the bias is still moving. The skip-when-still update
    // must not freeze it then: the controller learns only from frames that allocate, and the pages the old bias asked
    // for give way only to pages a frame requests (the allocate pass's LRU eviction).
    bool DynamicResSettling() const { return allocator_.DynamicRes().valid && allocator_.DynamicRes().settling; }

    // Local-light plan S10c (UE's per-light VSM cache): which LIGHT each VSM view holds. Scene hands this frame's
    // (SetViewOwners, from the shadow slots); the request pass's builder compares it with what the pool's pages were
    // made for (PlanViewRemap) and, where a light changed view, moves its pages along instead of re-rendering them
    // (vsm_page_alloc_remap_cs.hlsl) -- and the prev-matrix table the page cache's dirty test reads. A light that left
    // the set PARKS its pages for vsm::g_maxLightAgeFrames (UE's unreferenced cache entry): on its own view while nobody
    // takes it, else moved to a free one; back in time, they move to its new view. Nothing renders a parked view (its
    // light has no cull view to draw from), so a frame that could change its pages unseen -- one that dirties pages
    // wholesale (forceAll, wind on the locals) or moves a caster -- frees them instead (parkedStale_).
    // R20.2a: the owners, their encoding and the plans are the cache's (VsmLightCache.h); these hand it the view count.
    using ViewOwners = VsmLightCache::ViewOwners;
    static constexpr std::uint32_t SpotViewOwner(std::uint32_t lightIndex) { return VsmLightCache::SpotViewOwner(lightIndex); }
    static constexpr std::uint32_t PointFaceViewOwner(std::uint32_t lightIndex, std::uint32_t face)
    {
        return VsmLightCache::PointFaceViewOwner(lightIndex, face);
    }
    static ViewOwners NoViewOwners(std::uint32_t views) { return VsmLightCache::NoViewOwners(views); }
    void SetViewOwners(const ViewOwners& owners) { lightCache_.SetViewOwners(owners, views_); }
    bool ViewOwnersPending() const { return lightCache_.ViewOwnersPending(); }
    // Builder (main thread), before PrepareRequestPass, only on a frame the pool updates. `frame` = the renderer's.
    void PlanViewRemap(std::uint64_t frame);
    // Which clipmap levels' centres snapped since the pool's pages were made: UE's pan, their pages move with them
    // (VSM_NEXT_FLAG_KEEP_PAGE; vsm_page_alloc_remap_cs.hlsl), and the level's matrix change dirties nothing.
    void PlanClipmapPan(const vsm::ClipmapSquares* squares);
    using RemapStats = VsmLightCache::RemapStats; // R20.2a: the record is the cache's
    const RemapStats& Remaps() const { return lightCache_.Remaps(); }
    bool IsViewParked(std::uint32_t view) const { return lightCache_.IsViewParked(view); }

    // For get_readouts: what the page render's history decided on its last frame -- every page redrawn (forceAll), the
    // wind's levels (windDirtyMaxLevel), the levels that took the wind's pose (vsm.windSliceTexels), the wind's reach
    // (vsm.windPageMarks; 0 = no page needs the wind), and the views whose matrix or rigid flag changed (their pages
    // redraw). Written by PrepareRenderPass and RecordPageRender, read at the hand-over.
    struct HistoryStats
    {
        std::uint64_t frame = 0;
        std::uint32_t forceAll = 0;
        std::uint32_t windLevels = 0;
        std::uint32_t windTickMask = 0;
        float windReach = 0.0f;
        bool windMarks = false;
        std::uint32_t viewsDirty = 0;
    };
    const HistoryStats& History() const { return historyStats_; }

    // Plan S10d (vsm::g_distantLightMode): which views belong to distant lights this frame and which of those lights the
    // round robin redraws. Builder of the page-render pass, once a frame, after PlanViewRemap (the view owners name the
    // lights) and before PrepareRenderPass (which hands the result to the setup). `views` = BuildVsmViews' list (cull =
    // the light's sphere), the camera = the main view, `pixelRadiusPerDepth` = vsm::PixelRadiusPerDepth at render res.
    void PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount, const DirectX::XMFLOAT3& camPos,
                           const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame);
    using DistantStats = VsmLightCache::DistantStats;
    const DistantStats& Distant() const { return lightCache_.Distant(); }

    // --- Live debug stats for the dev-window "VSM" tab. Filled by PollPageRequestDebug from the
    // deferred readback (a kFrameCount-old snapshot, refreshed a few times/sec). They reflect the
    // last ACTIVE frame — values freeze while VSM is off or the camera is still (request/alloc/render
    // are skipped then), which is expected. ---
    using DebugStats = VsmPageRequests::DebugStats; // R20.1: the record is the requests'
    const DebugStats& Stats() const { return requests_.Stats(); }

    // Physical-page ownership snapshot for the dev-window pool grid: kPoolPageCount entries, each
    // 0xFFFFFFFF (free) or the owning virtual-page id (view = vsm::ViewOfPage(id)). Same
    // kFrameCount-old snapshot as Stats(); empty until the first sample.
    const std::vector<std::uint32_t>& PhysOwnerSnapshot() const { return requests_.PhysOwnerSnapshot(); }

private:
    GpuResource pagePool_;   // R32_TYPELESS depth atlas (kPoolTexelsX x kPoolTexelsY) — D32, see EnsureResources
    GpuResource pageTable_;  // StructuredBuffer<uint>[PageTableEntries(views_)]
    // Plan S9e: the view count everything below was sized for (see ViewCount), and its derived sizes.
    std::uint32_t views_ = 0;
    std::uint32_t PageTableEntries() const { return vsm::PageTableEntries(views_); }
    std::uint32_t RequestWords() const { return vsm::RequestWords(views_); }
    // [the pixels' marks | the water's caster mask | the coarse pages' marks | the summary of both]
    std::uint32_t CoarseRequestBase() const { return RequestWords() + vsm::kWaterMaskWords; }
    std::uint32_t SummaryRequestBase() const { return CoarseRequestBase() + RequestWords(); }
    std::uint32_t SummaryWords() const { return vsm::RequestSummaryWords(views_); }
    std::uint32_t RequestBufferWords() const { return SummaryRequestBase() + SummaryWords(); }
    VsmPageRequests::Layout RequestLayout() const // R20.1: the sizes above, for the requests
    {
        return { RequestWords(), CoarseRequestBase(), SummaryRequestBase(), SummaryWords(), RequestBufferWords() };
    }
    // Plan S9e: the per-view records (vsm::ViewGpuData), an UPLOAD ring of kFrameCount x 2 slots of views_ records -- slot
    // f * 2 the request pass's, f * 2 + 1 the render pass's -- persistently mapped, one SRV per slot. The CPU writes a slot
    // only in the frame that owns it (BeginFrame waited on its fence); viewDataHigh_ = how many records a slot's last write
    // left non-default (the rest stay zero / kRemapKeep from creation, so a write touches no more than it must).
    static constexpr std::uint32_t kViewDataSlots = render::kFrameCount * 2u;
    Microsoft::WRL::ComPtr<ID3D12Resource> viewData_;
    std::uint8_t* viewDataPtr_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> viewDataHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE viewDataSrv_[kViewDataSlots]{};
    std::uint32_t viewDataHigh_[kViewDataSlots]{};
    void EnsureViewData(Renderer* renderer);
    // Writes records [0, count) of slot `slot` from `fill(i, record)` and resets the ones the slot's last write left past
    // that; returns the slot's SRV ({0} when the ring is missing).
    template <typename Fill>
    D3D12_CPU_DESCRIPTOR_HANDLE WriteViewData(std::uint32_t slot, std::uint32_t count, Fill&& fill);
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;    // pool DSV
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvUavHeap_; // pool SRV + page-table SRV/UAV

    D3D12_CPU_DESCRIPTOR_HANDLE poolDsv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE poolSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageTableSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageTableUav_{};

    // R20.2b: the page allocation -- the physical pages' buffers and views, the kernels, the counters' readback and
    // the dynamic resolution (VsmPageAllocator.h). The page table above stays with the pool.
    VsmPageAllocator allocator_;

    void EnsureShaderResources(Renderer* renderer); // lazily create all VSM compute PSOs
    std::shared_ptr<Material> pageSetupMat_;         // vsm_page_setup_cs.hlsl (Step 22)
    std::shared_ptr<Material> pageScatterMat_;       // vsm_page_scatter_cs.hlsl (spatial scatter cull)
    std::shared_ptr<Material> pageScatterClearMat_;  // vsm_page_scatter_clear_cs.hlsl (zero the counts)
    std::shared_ptr<Material> pageClearMat_;         // vsm_page_clear.hlsl (page cache: gated depth clear)
    bool shaderResourcesTried_ = false;

    // Step 22: per-page render state. pageProj_ = off-center viewProj per physical page (256-byte
    // stride for root-CBV alignment); pageDrawArgs_ = per (page, mesh-group) indirect args copied
    // from Rung 0's per-view cull. DEFAULT-heap, persistent.
    GpuResource pageProj_;
    GpuResource pageDrawArgs_;
    // Per-page-cull plan (Step 1): per (page, caster-slot) visible-list. The setup shader culls the
    // caster set to each page's frustum and writes that page's compacted, mesh-group-grouped caster
    // ids into its [p*casters, (p+1)*casters) slice; the page draw binds this as the slot-1 stream.
    GpuResource pageVisibleList_;
    // Page-caching plan (Rung 1): physOwnerPrev_ = last frame's physOwner (new-page detection);
    // perPageDirty_ = per-page dirty bit the setup computes + the gated depth-clear reads.
    GpuResource physOwnerPrev_;
    GpuResource perPageDirty_;
    // Spatial scatter cull (directional clipmap only): instead of every page testing every caster
    // (O(pages x casters)), each caster projects its AABB into each clipmap level's page grid and
    // writes itself into the few pages it actually covers. pageGroupCount_ = per (page, mesh-group)
    // instance count, doubling as the append cursor (a caster's rank within its group's run);
    // pageScatterDyn_ = per-page "a dynamic caster landed here" flag for the page cache.
    GpuResource pageGroupCount_;
    GpuResource pageScatterDyn_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> renderHeap_; // physOwnerSrv, rung0ArgsSrv, pageDrawArgsUav, pageProjUav, pageVisibleListUav, physOwnerPrevSrv, perPageDirtyUav, perPageDirtySrv
    D3D12_CPU_DESCRIPTOR_HANDLE physOwnerSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE rung0ArgsSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageDrawArgsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageProjUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageVisibleListUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE physOwnerPrevSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE physOwnerPrevUav_{}; // S10c: the page remap (vsm_page_alloc_remap_cs.hlsl)
    D3D12_CPU_DESCRIPTOR_HANDLE perPageDirtyUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE perPageDirtySrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageScatterDynUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageScatterDynSrv_{};
    // Single-draw page render: pageProj_ as a StructuredBuffer<float4> for the VSM_PAGE vertex
    // shader (16 elements per page's 256-byte slot). The loop path binds the same buffer as a
    // per-page root CBV instead, which is why this is an SRV and not a replacement.
    D3D12_CPU_DESCRIPTOR_HANDLE pageProjSrv_{};
    // Compacted draw args: single uint the setup CS atomically bumps per appended (page, group)
    // record; consumed as ExecuteIndirect's count buffer. 4 uints so the allocation is comfortably
    // aligned — only element 0 is used.
    GpuResource pageArgCount_;
    D3D12_CPU_DESCRIPTOR_HANDLE pageArgCountUav_{};
    // R20.3a: the page render's Tessy -- the cluster cull's runs, survivors and counters, their views, the counters'
    // readback, the two kernels and last frame's decisions (VsmPageTessy.h).
    VsmPageTessy tessy_;
    // R20.3c: the page render's history -- the wind's cross-frame state and each clipmap level's pose, last frame's
    // per-view matrices and rigid flags (VsmPageHistory.h).
    VsmPageHistory history_;
    // R20.3b: the pages' light-space two-pass HZB occlusion (S5b.2) -- the pool pyramid, the deferred pairs, pass B's
    // buffers, the two kernels, the cross-frame validity and the counters' readback (VsmPageHzb.h).
    VsmPageHzb hzb_;
    // The pass-B chain after pass A's single draw (see the definition). `writeSetupCB` fills the
    // setup CB exactly as pass A did, with the pass-B flag.
    void RecordHzbPassB(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                        D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv, const PageRenderDecisions& dec,
                        ID3D12CommandSignature* sig, Material* pageMat, RenderContext& ctx, UINT setupCbSize,
                        const std::function<void(std::uint8_t*, std::uint32_t)>& writeSetupCB);
    // R20.3d: RecordPageRender by stages, one call a stage, bodies verbatim (VirtualShadowMap_Render.cpp). Its arguments
    // and what its head decided -- the inputs the stages read -- travel in one record; a stage names those it reads.
    struct PageRenderFrame
    {
        Renderer* renderer;
        ID3D12GraphicsCommandList* cl;
        GpuScene* gpuScene;
        const vfx::WindState* wind;
        const PageRenderDecisions& dec;
        Material* indirectMat;
        ID3D12CommandSignature* sig;
        UINT f;
        std::uint32_t groups;
        D3D12_CPU_DESCRIPTOR_HANDLE boundsSrv;
        D3D12_CPU_DESCRIPTOR_HANDLE casterGroupSrv;
        D3D12_CPU_DESCRIPTOR_HANDLE casterMetaSrv;
        std::uint32_t activeCasters;
        std::uint32_t viewCount;
        D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv;
        bool caching;
        std::uint32_t forceAll;
        bool useMega;
        Material* pageMat;
        bool singleDraw;
        bool compactArgs;
        D3D12_CPU_DESCRIPTOR_HANDLE perGroupSrv;
        bool scatterActive;
        bool scatterLocals;
        std::uint32_t argBaseElems;
        vsm::ActiveViews active; // the views in use (the scatter's local targets)
    };
    D3D12_CPU_DESCRIPTOR_HANDLE WriteRenderSlots(GpuScene* gpuScene, const vsm::ViewProjEntry* views,
                                                 std::uint32_t viewCount, const PageRenderDecisions& dec, UINT f);
    void LogSingleDrawFallback(int megaOff, std::uint32_t activeCasters, bool singleDraw);
    void RecordPageBase(const PageRenderFrame& fr);
    void RecordPageScatter(const PageRenderFrame& fr);
    void WriteSetupCB(std::uint8_t* dst, std::uint32_t passB, const PageRenderFrame& fr) const;
    void RecordPageSetup(const PageRenderFrame& fr);
    void RecordPageCacheSnapshot(const PageRenderFrame& fr);
    const std::uint32_t* CopyResidentSet(const PageRenderFrame& fr);
    void RecordPagePoolClear(const PageRenderFrame& fr);
    void BindPageDraw(const PageRenderFrame& fr, RenderContext& ctx, bool maskedActive);
    void RecordPageSingleDraw(const PageRenderFrame& fr, RenderContext& ctx, bool maskedActive);
    void RecordPageLoop(const PageRenderFrame& fr, const std::uint32_t* residentSet);
    // PrepareRenderPass' declarations (R20.3d): the pass's uses at its points, up to the consume.
    void DeclarePageRenderUses(RenderGraphPassContext& ctx, GpuScene* gpuScene, PageRenderDecisions& d);
    std::uint32_t   renderGroups_ = 0;           // mesh-group count pageDrawArgs_ is sized for
    std::uint32_t   scatterGroups_ = 0;          // mesh-group count pageGroupCount_ is sized for
    std::uint32_t   renderCasters_ = 0;          // caster count pageVisibleList_ is sized for
    bool            cacheWarmup_ = true;         // force one full render until physOwnerPrev_ is valid (else garbage)
    HistoryStats historyStats_{};                // the readout's (History)
    // Single-draw page render: last logged reason the path was unavailable while g_pageDrawSingle
    // was on (0 = available / nothing logged). Dedupes the DBWIN line to one per distinct cause —
    // a silent fallback to the per-page loop is the expensive thing to diagnose later.
    int             singleDrawFallbackLogged_ = 0;
    ID3D12Resource* cachedRung0Args_ = nullptr;  // detect a GpuScene rebuild (re-create the SRV)
    void EnsureRenderResources(Renderer* renderer, GpuScene* gpuScene);

    // Step 22 CPU: the render loop only draws RESIDENT pool pages, not all kPoolPageCount. A per-
    // frame readback ring of physOwner (kFrameCount-latency) tells the CPU which physical pages are
    // resident so it skips the ~free ones (which otherwise cost ~15k no-op draw bindings/frame). The
    // page content (pageProj/args) is always current, so the only effect of the latency is a
    // newly-resident page showing unshadowed for a few frames (edge pop-in while moving).
    Microsoft::WRL::ComPtr<ID3D12Resource> residentReadback_[render::kFrameCount];
    const std::uint32_t* residentReadbackPtr_[render::kFrameCount] = {};
    bool residentReadbackValid_[render::kFrameCount] = {};
    // R20.2a: the per-light page cache -- the views' lights, the remap, the parked views, the pan, the distant lights
    // (VsmLightCache.h).
    VsmLightCache lightCache_;
    bool RemapReady() const; // the remap pass can run: the plans' `remapReady` (VirtualShadowMap_PageTable.cpp)

    // R20.1: the page requests -- the bitfield, its kernels, the debug readback and its stats (VsmPageRequests.h).
    VsmPageRequests requests_;

    // D1.1 → pass-flow S3: pure — returns the frame's decisions, stores nothing.
    PageRenderDecisions ComputePageRenderDecisions(GpuScene* gpuScene,
                                                   const vfx::WindState* wind) const;
};

// The view-data ring's write. Architecture plan R8.4: defined here, not in VirtualShadowMap.cpp, since the request and
// the render passes (VirtualShadowMap_Request.cpp, VirtualShadowMap_Render.cpp) each instantiate it with their own fill.
template <typename Fill>
D3D12_CPU_DESCRIPTOR_HANDLE VirtualShadowMap::WriteViewData(std::uint32_t slot, std::uint32_t count, Fill&& fill)
{
    if (!viewDataPtr_ || slot >= kViewDataSlots) { return {}; }
    count = std::min(count, views_);
    // Write-combined memory: each record is built on the stack and copied, never read back.
    std::uint8_t* dst = viewDataPtr_ + static_cast<size_t>(slot) * views_ * sizeof(vsm::ViewGpuData);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        vsm::ViewGpuData r{};
        r.bits.w = vsm::kRemapKeep;
        fill(i, r);
        std::memcpy(dst + static_cast<size_t>(i) * sizeof(r), &r, sizeof(r));
    }
    vsm::ViewGpuData def{};
    def.bits.w = vsm::kRemapKeep;
    for (std::uint32_t i = count; i < viewDataHigh_[slot]; ++i)
    {
        std::memcpy(dst + static_cast<size_t>(i) * sizeof(def), &def, sizeof(def));
    }
    viewDataHigh_[slot] = count;
    return viewDataSrv_[slot];
}
