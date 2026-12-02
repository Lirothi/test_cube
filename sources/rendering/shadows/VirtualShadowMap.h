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
    // Barrier plan D1.1 → pass-flow S3: the page-render path's runtime decisions, taken ONCE per
    // frame by PrepareRenderPass and RETURNED to the caller — SceneRenderer's AddPass2 builder
    // captures them into the record lambda, so Prepare and Record read the SAME values by
    // construction (they used to travel through a class member, which is a bridge two code paths
    // can still disagree over; a by-value capture cannot).
    struct PageRenderDecisions {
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

    // Tessy N0/N3 counters of frame N - kFrameCount (tessy_vsm_cull_cs.hlsl names the bytes). Pairs = (page, caster)
    // instances; "whole" = drawn as the whole mesh, "tessy" = handed to the cluster cull (`tessyWholeTris` = what they
    // would have cost drawn whole).
    struct TessyStats
    {
        std::uint32_t clusters = 0;        // drawn
        std::uint32_t records = 0;         // the draw's instances / mesh shader groups: clusters on the VS path, meshlets on the MS's
        std::uint32_t runs = 0;            // (page x bucket) runs the setup appended
        std::uint32_t wholePairs = 0;
        std::uint32_t wholeTris = 0;
        std::uint32_t tessyPairs = 0;
        std::uint32_t tessyWholeTris = 0;
        std::uint32_t clustersTested = 0;
        std::uint32_t clusterTris = 0;     // the drawn clusters' triangles
        std::uint32_t clustersLost = 0;    // past the visible-cluster buffer (a hole: must stay 0)
        std::uint32_t runsLost = 0;        // past the run list (drawn whole instead: no hole)
        std::uint32_t padMisses = 0;       // tessy.validate: clusters whose swayed vertices left the padded box
        std::uint32_t padMissMaxUm = 0;    // ...and by how far at most, in micrometres
        std::uint32_t padNeedCm = 0;       // tessy.validate: the boxes' growth the sway needed (six faces, summed, cm)
        std::uint32_t padGotCm = 0;        // ...and the growth the pad gave them: the bound's slack is the ratio
        std::uint32_t padMaxOffCm = 0;     // tessy.validate: sum of each cluster's largest true vertex displacement
        std::uint32_t padDCm = 0;          // ...of its shear bound D
        std::uint32_t padFCm = 0;          // ...and of its flutter bound F
        std::uint32_t rectCulled = 0;      // tessy.clusterCull: clusters that held no texel centre of their page
        bool tessyOn = false;              // that frame drew clusters
        bool tessyMs = false;              // ...through the mesh shader (N6)
        bool valid = false;
    };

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
    void InvalidateAllPages() { allocInitialized_ = false; hzbInvalidate_ = true; }

    // S5b.2: the counters of frame N - kFrameCount -- [0] (caster, page) pairs the scatter
    // deferred, [1] pairs pass B drew, [2] pairs past the deferred-list capacity (drawn in A).
    const std::array<std::uint32_t, 4>& HzbStats() const { return hzbStats_; }
    void PollHzbStats(Renderer* renderer); // once per frame, main thread (the Tessy counters too)
    bool HzbCullThisFrame() const { return hzbThisFrame_; }
    const TessyStats& GetTessyStats() const { return tessyStatsLast_; }
    // Why tessy.vsm is not drawing clusters this frame (empty when it is, or when the knob is off).
    const char* TessyOffReason() const { return tessyOffReason_; }
    // N6: why tessy.raster 1 draws through the VS this frame (empty when the mesh shader draws, or the knob is 0).
    const char* TessyMsOffReason() const { return tessyMsOffReason_; }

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
    // the correct behaviour when the level has no sun.
    void RecordPageAllocate(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                            const PageRequestPoints& pts,
                            const vsm::ClipmapSquares* squares);

    // Step 22: render shadow casters into the resident physical pages. A setup compute builds a
    // per-page off-center projection + per-page indirect args (copied from Rung 0's per-view cull),
    // then the whole pool is cleared and each pool page is drawn via ExecuteIndirect (reusing
    // GpuScene's instance buffer + visible list + indirect depth VS) with its page-cell
    // viewport. `views` are the VSM local shadow views (spots then point faces) in slot order.
    // Same-frame, race-free (no readback). Correctness-first: re-renders every resident page each
    // frame (Step 23 will gate to changed pages only).
    // W5: `wind` (may be null) is copied into every page's PerView slot so the shadow VS sways
    // foliage casters exactly like the gbuffer does.
    void RecordPageRender(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                          const vsm::ViewProjEntry* views, std::uint32_t viewCount,
                          const vfx::WindState* wind, const PageRenderDecisions& dec);

    // Step 19/20 (temporary): a few frames in, read back the request bitfield + allocation
    // counters and log the requested-page mip histogram + resident/newly-allocated/failed counts,
    // so caching is verifiable (resident stabilizes, newly-allocated ~0 when the scene is stable).
    // Re-armed periodically. Call once per frame (main thread).
    void PollPageRequestDebug(Renderer* renderer);

    // Local-light plan S10e: UE's dynamic resolution -- reads this frame slot's alloc counters (the frame that last
    // used the slot, kFrameCount ago) and moves vsm::g_dynamicLodBias. Once per frame on the main thread, after
    // BeginFrame waited on the slot and before any pass records (they read vsm::LocalRefDist()).
    void UpdateDynamicResolution(Renderer* renderer);
    struct DynamicResStats { float poolLoad = 0.0f; float lodBias = 0.0f; std::int32_t refused = 0; bool valid = false;
                             bool settling = false; };
    const DynamicResStats& DynamicRes() const { return dynamicRes_; }
    // S10e: the pool has not settled -- requests were refused, or the bias is still moving. The skip-when-still update
    // must not freeze it then: the controller learns only from frames that allocate, and the pages the old bias asked
    // for give way only to pages a frame requests (the allocate pass's LRU eviction).
    bool DynamicResSettling() const { return dynamicRes_.valid && dynamicRes_.settling; }

    // Local-light plan S10c (UE's per-light VSM cache): which LIGHT each VSM view holds. Scene hands this frame's
    // (SetViewOwners, from the shadow slots); the request pass's builder compares it with what the pool's pages were
    // made for (PlanViewRemap) and, where a light changed view, moves its pages along instead of re-rendering them
    // (vsm_page_alloc_remap_cs.hlsl) -- and the prev-matrix table the page cache's dirty test reads. A light that left
    // the set PARKS its pages for vsm::g_maxLightAgeFrames (UE's unreferenced cache entry): on its own view while nobody
    // takes it, else moved to a free one; back in time, they move to its new view. Nothing renders a parked view (its
    // light has no cull view to draw from), so a frame that could change its pages unseen -- one that dirties pages
    // wholesale (forceAll, wind on the locals) or moves a caster -- frees them instead (parkedStale_).
    static constexpr std::uint32_t kNoViewOwner = 0xFFFFFFFFu;
    // Plan S9e: one per view (ViewCount; SetViewOwners takes any length and keeps the first ViewCount, the rest none).
    using ViewOwners = std::vector<std::uint32_t>;
    static constexpr std::uint32_t SpotViewOwner(std::uint32_t lightIndex) { return lightIndex & 0x7FFFFFFFu; }
    static constexpr std::uint32_t PointFaceViewOwner(std::uint32_t lightIndex, std::uint32_t face)
    {
        return 0x80000000u | ((lightIndex & 0x0FFFFFFFu) << 3u) | (face & 7u);
    }
    static ViewOwners NoViewOwners(std::uint32_t views) { return ViewOwners(views, kNoViewOwner); }
    void SetViewOwners(const ViewOwners& owners)
    {
        nextViewOwners_.assign(views_, kNoViewOwner);
        std::copy_n(owners.begin(), std::min<size_t>(owners.size(), views_), nextViewOwners_.begin());
    }
    bool ViewOwnersPending() const { return nextViewOwners_ != appliedViewOwners_; }
    // Builder (main thread), before PrepareRequestPass, only on a frame the pool updates. `frame` = the renderer's.
    void PlanViewRemap(std::uint64_t frame);
    // Which clipmap levels' centres snapped since the pool's pages were made: UE's pan, their pages move with them
    // (VSM_NEXT_FLAG_KEEP_PAGE; vsm_page_alloc_remap_cs.hlsl), and the level's matrix change dirties nothing.
    void PlanClipmapPan(const vsm::ClipmapSquares* squares);
    // moved = views moved (to a light's new view, a return or a parking spot); dropped = views freed for an arrival or
    // because their parked light did not come back in time (expired) or could not vouch for them (stale).
    struct RemapStats
    {
        std::uint32_t moved = 0, dropped = 0, parked = 0, returned = 0, expired = 0, stale = 0;
        std::uint64_t frames = 0;
    };
    const RemapStats& Remaps() const { return remapStats_; }
    bool IsViewParked(std::uint32_t view) const
    {
        return view < parkedOwners_.size() && parkedOwners_[view] != kNoViewOwner;
    }

    // Plan S10d (vsm::g_distantLightMode): which views belong to distant lights this frame and which of those lights the
    // round robin redraws. Builder of the page-render pass, once a frame, after PlanViewRemap (the view owners name the
    // lights) and before PrepareRenderPass (which hands the result to the setup). `views` = BuildVsmViews' list (cull =
    // the light's sphere), the camera = the main view, `pixelRadiusPerDepth` = vsm::PixelRadiusPerDepth at render res.
    void PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount, const DirectX::XMFLOAT3& camPos,
                           const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame);
    // lights = distant this frame; updates = redraws the round robin scheduled; turned = lights that turned distant.
    struct DistantStats { std::uint32_t lights = 0; std::uint64_t updates = 0, turned = 0; };
    const DistantStats& Distant() const { return distantStats_; }

    // --- Live debug stats for the dev-window "VSM" tab. Filled by PollPageRequestDebug from the
    // deferred readback (a kFrameCount-old snapshot, refreshed a few times/sec). They reflect the
    // last ACTIVE frame — values freeze while VSM is off or the camera is still (request/alloc/render
    // are skipped then), which is expected. ---
    struct DebugStats
    {
        bool          valid = false;                     // a sample has landed at least once
        std::uint64_t sampleFrame = 0;                   // total-frame the sampled data was produced
        std::uint32_t requested = 0;                     // total requested virtual pages (this sample)
        std::uint32_t resident = 0;                      // physical pages currently mapped (of kPoolPageCount)
        std::uint32_t newAlloc = 0;                      // pages newly allocated on the sampled frame
        std::uint32_t fail = 0;                          // requests that couldn't allocate (pool full)
        std::uint32_t perLevel[vsm::kNumMipLevels] = {}; // requested pages per mip level (LOD histogram)
    };
    const DebugStats& Stats() const { return stats_; }

    // Physical-page ownership snapshot for the dev-window pool grid: kPoolPageCount entries, each
    // 0xFFFFFFFF (free) or the owning virtual-page id (view = vsm::ViewOfPage(id)). Same
    // kFrameCount-old snapshot as Stats(); empty until the first sample.
    const std::vector<std::uint32_t>& PhysOwnerSnapshot() const { return physOwnerSnapshot_; }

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

    // Step 19: page-request bitfield (1 bit / virtual page) + its UAV. DEFAULT-heap; written +
    // consumed in-frame (single buffer, cleared each frame).
    GpuResource requestBuffer_;
    D3D12_CPU_DESCRIPTOR_HANDLE           requestUav_{};

    // Step 20: persistent (cross-frame — this IS the cache) page-allocation state. All DEFAULT-heap
    // RWStructuredBuffer<uint>, kept in UNORDERED_ACCESS. physOwner/physLastFrame/free-list/LRU
    // survive level switches with the pool + page table.
    GpuResource physOwner_;     // [kPoolPageCount] physical -> virtual owner / INVALID
    GpuResource physLastFrame_; // [kPoolPageCount] physical -> last requested frame
    GpuResource freeList_;      // [kPoolPageCount] free physical indices (rebuilt per frame)
    GpuResource needsRender_;   // [kPoolPageCount] pages allocated this frame (Step 22 input)
    GpuResource allocCounters_; // [4] free / needs / fail / resident
    GpuResource levelBounds_;   // vsm::LevelBoundsWords: the rect each (view, mip) has pages in (vsm_page_bounds_cs.hlsl)
    GpuResource pageDetail_;    // [kPoolPageCount] what each page is asked for as (ditto)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> allocUavHeap_; // the alloc-state UAVs + the bounds' SRV
    D3D12_CPU_DESCRIPTOR_HANDLE physOwnerUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE physLastFrameUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE freeListUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE needsRenderUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE allocCountersUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE levelBoundsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE levelBoundsSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageDetailUav_{};
    bool allocInitialized_ = false; // one-shot page-table/owner init done
    bool requestCleared_ = false;   // the request buffer's first clear, whole: the frames after it go by the summary

    void EnsureShaderResources(Renderer* renderer); // lazily create all VSM compute PSOs
    std::shared_ptr<Material> pageRequestClearMat_;  // vsm_page_request_clear_cs.hlsl
    std::shared_ptr<Material> pageRequestMat_;       // vsm_page_request_cs.hlsl
    std::shared_ptr<Material> waterMaskMat_;         // vsm_water_mask_cs.hlsl
    std::shared_ptr<Material> allocInitMat_;         // vsm_page_alloc_init_cs.hlsl
    std::shared_ptr<Material> allocTouchMat_;        // vsm_page_alloc_touch_cs.hlsl
    std::shared_ptr<Material> allocFreeMat_;         // vsm_page_alloc_freelist_cs.hlsl
    std::shared_ptr<Material> allocMapMat_;          // vsm_page_alloc_map_cs.hlsl
    std::shared_ptr<Material> allocBoundsMat_;       // vsm_page_bounds_cs.hlsl
    std::shared_ptr<Material> allocPropagateMat_;    // vsm_page_propagate_cs.hlsl (clipmap LOD fallback)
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
    // ---- Tessy N3: the cluster cull's runs, its survivors and the counters (+ the draw's args) ----
    // Fixed capacities, allocated with the render resources whatever tessy.vsm says (a switch allocates nothing). A
    // run past kTessyRunCap is drawn whole by the setup (never lost); a cluster past kTessyVisibleCap is lost and
    // counted (TessyStats::clustersLost -- a warning, it must stay 0).
    static constexpr std::uint32_t kTessyRunCap = 65536u;      // 1 MB
    static constexpr std::uint32_t kTessyVisibleCap = 524288u; // 8 MB
    static constexpr std::uint32_t kTessyStatsUints = 32u;     // tessy_vsm_cull_cs.hlsl names the bytes
    static constexpr std::uint32_t kTessyCullGroups = 1024u;   // thread groups of the cull; each walks runs g, g + 1024, ...
    GpuResource tessyRuns_;      // uint4 {page, first list entry, casters, virtual group}
    GpuResource tessyVisible_;   // uint4 {list entry, cluster index, base vertex, 0} (tessy_common.hlsli)
    GpuResource tessyStats_;     // [0..3] D3D12_DRAW_ARGUMENTS, the counters (TessyStats), [20..22] DISPATCH_MESH args
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyHeap_; // runs UAV, visible UAV, visible SRV, stats raw UAV
    D3D12_CPU_DESCRIPTOR_HANDLE tessyRunsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyVisibleUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyVisibleSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyStatsUav_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyReadback_[render::kFrameCount];
    const std::uint32_t* tessyReadbackPtr_[render::kFrameCount] = {};
    std::uint64_t tessyReadbackFrame_[render::kFrameCount] = {};
    bool tessyReadbackOn_[render::kFrameCount] = {}; // that frame drew clusters
    bool tessyReadbackMs_[render::kFrameCount] = {}; // ...through the mesh shader
    TessyStats tessyStatsLast_{};
    std::shared_ptr<Material> tessyCullMat_;          // tessy_vsm_cull_cs.hlsl
    std::shared_ptr<Material> tessyMsArgsMat_;        // tessy_ms_args_cs.hlsl (N6)
    bool tessyLast_ = false;                          // last frame's decision: a switch re-renders every page once
    bool tessyMsLast_ = false;                        // ...and the rasterizer's (N6), the same rule
    const char* tessyOffReason_ = "";
    const char* tessyMsOffReason_ = "";
    float tessyLodKeyLast_ = 0.0f; // N7c: the DAG cut as last frame took it (its texels, 0 = off; a change flushes the cache)
    bool tessyLodCamCutLast_ = false; // ...and whether the clipmap pages took the camera's cut (a change flushes it too)
    // vsm.windPageMarks' cross-frame state (PrepareRenderPass): last frame's camera xz (the fade's centre), the wind it drew
    // (time, direction, amplitude, frequency, gust), and the levels / reach it swayed -- a change of those redraws every page
    // once, since a page drawn swaying keeps that pose until something dirties it.
    bool windPrevValid_ = false;
    float windPrevCam_[2] = {};
    float windPrevState_[6] = {};
    std::uint32_t windPrevLevels_ = 0u;
    float windPrevReach_ = 0.0f;
    float windPrevSlice_ = 0.0f;
    // vsm.windSliceTexels: per clipmap level, the slice of the wind's clock it last took, the pose it took then and the
    // camera xz it took it at (and the one before).
    std::int64_t windLevelSlice_[vsm::kNumClipmapLevels] = {};
    DirectX::XMFLOAT4 windLevelPose_[vsm::kNumClipmapLevels * 3] = {};
    float windLevelCam_[vsm::kNumClipmapLevels][4] = {};
    const char* tessyLoggedReason_ = nullptr;         // the reason last logged (an event per change)
    const char* tessyMsLoggedReason_ = nullptr;
    void EnsureTessyResources(Renderer* renderer);
    // ---- Occlusion plan S5b.2: the light-space two-pass HZB occlusion of the clipmap pages ----
    // The pool pyramid: R32_FLOAT at half the pool, 7 mips (8192 x 1024 -> 128 x 16), i.e. a self-contained
    // 64 -> 1 chain per 128-texel page, storing 1 - z with a min reduction (vsm_hzb_build_cs.hlsl).
    // Persistent like the pool: a cached page's region still describes its cached depth.
    static constexpr std::uint32_t kHzbMips = 7;
    GpuResource vsmHzb_;
    GpuResource deferredPairs_;   // uint2[deferredCap_]: (leading caster slot, virtual page id)
    GpuResource hzbCounters_;     // uint[4]: deferred, drawn in B, overflow, pad
    GpuResource pageGroupCountB_; // pass B's per (page, virtual group) counts (shape of pageGroupCount_)
    GpuResource pageDrawArgsB_;   // pass B's args (shape of pageDrawArgs_)
    GpuResource pageArgCountB_;   // pass B's compaction counter
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> hzbHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE hzbSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE hzbMipUav_[kHzbMips]{};
    D3D12_CPU_DESCRIPTOR_HANDLE deferredPairsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE deferredPairsSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE hzbCountersUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountBUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountBSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageDrawArgsBUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageArgCountBUav_{};
    std::uint32_t deferredCap_ = 0;         // entries deferredPairs_ holds
    std::uint32_t scatterGroupsB_ = 0;      // group count pageGroupCountB_/pageDrawArgsB_ are sized for
    std::shared_ptr<Material> hzbBuildMat_; // vsm_hzb_build_cs.hlsl
    std::shared_ptr<Material> hzbPostMat_;  // vsm_hzb_post_cs.hlsl
    // Cross-frame validity (the builder's): the pyramid describes the pool iff every render since
    // its build also built it; a level switch (InvalidateAllPages) voids it and asks for a full build.
    std::uint64_t lastRenderFrame_ = 0;
    std::uint64_t hzbLastBuildFrame_ = 0;
    bool hzbInvalidate_ = true;
    bool hzbThisFrame_ = false;
    int hzbLogged_ = 0x7fffffff;   // last logged (on, prevValid | off-reason) state
    Microsoft::WRL::ComPtr<ID3D12Resource> hzbReadback_[render::kFrameCount];
    const std::uint32_t* hzbReadbackPtr_[render::kFrameCount] = {};
    std::uint64_t hzbReadbackFrame_[render::kFrameCount] = {};
    std::array<std::uint32_t, 4> hzbStats_{};
    void EnsureHzbResources(Renderer* renderer, std::uint32_t groups, std::uint32_t casters);
    bool groupsBSized_(GpuScene* gpuScene) const;
    // The pass-B chain after pass A's single draw (see the definition). `writeSetupCB` fills the
    // setup CB exactly as pass A did, with the pass-B flag.
    void RecordHzbPassB(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                        D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv, const PageRenderDecisions& dec,
                        ID3D12CommandSignature* sig, Material* pageMat, RenderContext& ctx, UINT setupCbSize,
                        const std::function<void(std::uint8_t*, std::uint32_t)>& writeSetupCB);
    std::uint32_t   renderGroups_ = 0;           // mesh-group count pageDrawArgs_ is sized for
    std::uint32_t   scatterGroups_ = 0;          // mesh-group count pageGroupCount_ is sized for
    std::uint32_t   renderCasters_ = 0;          // caster count pageVisibleList_ is sized for
    // Last frame's per-view matrices (page cache: a moved view re-renders wholesale; see
    // gViewDirtyMask in vsm_page_setup_cs.hlsl).
    std::vector<DirectX::XMFLOAT4X4> prevViewVp_; // views_ (plan S9e)
    // render::g_localShadowWindRange: each view's rigid flag last frame -- a change redraws the view once, so no page keeps a
    // swayed pose under a rigid light (or the reverse). views_, follows the remap like prevViewVp_.
    std::vector<std::uint8_t> prevWindRigid_;
    bool prevViewVpValid_ = false;
    bool            cacheWarmup_ = true;         // force one full render until physOwnerPrev_ is valid (else garbage)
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
    // Plan S10e: the alloc counters of each frame slot (16 bytes, persistently mapped), the LOD bias that frame used
    // (UE's LastGlobalResolutionLodBias comes back with its counters the same way), and the controller's state.
    Microsoft::WRL::ComPtr<ID3D12Resource> countersReadback_[render::kFrameCount];
    const std::uint32_t* countersReadbackPtr_[render::kFrameCount] = {};
    bool countersReadbackValid_[render::kFrameCount] = {};
    float countersLodBias_[render::kFrameCount] = {};
    std::uint64_t lastFrameOverBudget_ = 0;
    bool poolOverflowLogged_ = false;
    DynamicResStats dynamicRes_{};
    // Plan S10c: the lights the pages are for (applied) and this frame's (next); per OLD view the remap the GPU pass
    // applies (keep / drop / new view); whether the alloc pass runs it this frame, and whether the dirty test's
    // prevViewVp_ still has to follow it (the render pass's builder applies that).
    // Plan S9e: every per-view vector here is views_ long (EnsureResources sizes them, ReleaseResources empties them).
    ViewOwners appliedViewOwners_;
    ViewOwners nextViewOwners_;
    std::vector<std::uint32_t> viewRemap_;
    bool remapPending_ = false;
    bool prevVpRemapPending_ = false;
    // PlanClipmapPan: this frame's moves, and each level's centre the pool's pages were made for.
    bool panPending_ = false;
    std::array<std::uint32_t, vsm::kNumClipmapLevels> clipmapPan_{};
    std::array<std::int32_t, vsm::kNumClipmapLevels> panSnapX_{};
    std::array<std::int32_t, vsm::kNumClipmapLevels> panSnapY_{};
    bool panSnapValid_ = false;
    // Per view: the light whose pages it parks (kNoViewOwner = none) and since which frame; parkedStale_ = a render since
    // could have changed them unseen (PrepareRenderPass), so the next plan frees every parked view.
    ViewOwners parkedOwners_;
    std::vector<std::uint64_t> parkedSince_;
    std::uint32_t parkedCount_ = 0;
    bool parkedStale_ = false;
    RemapStats remapStats_{};
    // Plan S10d: this frame's distant views / scheduled views (PlanDistantLights -> PrepareRenderPass), and per distant
    // light (spot owner, or a point's owner without its face bits) the frame it last redrew.
    std::vector<std::uint32_t> distantMask_;   // bit per view, (views_ + 31) / 32 words; empty = none this frame
    std::vector<std::uint32_t> distantUpdate_;
    struct DistantLight { std::uint32_t key = 0; std::uint64_t lastUpdate = 0; bool scheduled = false; };
    std::vector<DistantLight> distantLights_;
    std::vector<DistantLight> distantScratch_;
    DistantStats distantStats_{};
    std::shared_ptr<Material> allocRemapMat_;        // vsm_page_alloc_remap_cs.hlsl (S10c)

    // Step 19/20 validation: deferred readback of the request bitfield + alloc counters, re-armed
    // periodically so a live/stress run samples several times. The single readback buffer holds
    // [request words | alloc counters].
    static constexpr std::uint64_t kRequestReadbackPeriod = 30; // frames between samples (dev-window live-ish)
    static constexpr std::uint64_t kDbwinLogPeriod = 180;       // throttle the session-log mirror (vsm::g_logPageStats) separately
    Microsoft::WRL::ComPtr<ID3D12Resource> debugReadback_;
    std::uint64_t debugReadbackFrame_ = 0;     // frame the copy was scheduled
    std::uint64_t debugReadbackDoneFrame_ = 0; // frame the last sample logged
    std::uint64_t debugLoggedFrame_ = 0;       // frame the last DBWIN line was emitted (log throttle)
    int           debugReadbackState_ = 0;     // 0 = not started, 1 = pending, 2 = done

    // Dev-window readout: filled from the readback each sample (see PollPageRequestDebug).
    DebugStats                 stats_;
    std::vector<std::uint32_t> physOwnerSnapshot_; // kPoolPageCount, physical -> owning virtual page / INVALID

    void RecordDebugReadback(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                             const PageRequestPoints& pts); // Step 20: copy request+counters
    // Step 7: the gate RecordDebugReadback uses, shared with PrepareRequestPass so the two cannot
    // drift — a Prepare that registers what its Record skips is fatal once barriers are compiled.
    bool WillRecordDebugReadback(Renderer* renderer) const;
    // D1.1 → pass-flow S3: pure — returns the frame's decisions, stores nothing.
    PageRenderDecisions ComputePageRenderDecisions(GpuScene* gpuScene,
                                                   const vfx::WindState* wind) const;
    void EnsureAllocResources(Renderer* renderer); // create the alloc buffers + descriptors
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
