#pragma once

// Architecture plan R19.2b (12.0, p. 6): the Tessy atlas (docs/tessy_plan.md N4, N5, N7e) as a type of its own, out of
// ShadowGpuData (R19.0's table) -- the counter layout, the buffers the atlas kernel writes and the draws read, their
// descriptor heap, the kernels' and the cluster view's materials, the frame's decisions and verdicts, the stats
// readback, and the methods that need only them. The state stays open (`tessyAtlas_.tessyX_`) while the culls, the camera
// and the draws that bind it are GpuScene's (R19.3-R19.5).

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/ShadowCull.h"         // R19.7: the culls' decisions its binders take

class GpuScene;
class Renderer;
struct RenderGraphPassContext;
class Material;

class TessyAtlas
{
public:
    // ---- Tessy N4 (docs/tessy_plan.md): the atlas views' clusters ----
    // Fixed sizes, one region a frame (the ring's rule), created with the cluster tables (EnsureResources after
    // TessyClusterTables::Upload): the
    // survivors' meshlet records, per (row set x view) {first record, records} and its DispatchMesh args, the counters.
    // Four row sets: the main rows, S7's static rows, the camera's row (the cluster view, N5's G-buffer), the SDSM
    // partitions' rows (tessy.sdsm).
    static constexpr std::uint32_t kTessyAtlasRowSets = 4u;
    static constexpr std::uint32_t kTessyAtlasRowSetCap = 131072u;      // records a row set
    static constexpr std::uint32_t kTessyAtlasRecordCap = kTessyAtlasRowSets * kTessyAtlasRowSetCap; // a frame (8 MB)
    static constexpr std::uint32_t kTessyAtlasRows = kTessyAtlasRowSets * render::kShadowViewCeiling;
    // A frame's DispatchMesh args (12 bytes a row), rounded up to 16: a RAW view starts on 16 bytes, and three row sets
    // of the ceiling's rows are not (the second frame's view removed the device at its creation). After them, N5's
    // per-run counts for the classic merged commands (0 = the run was taken whole: skip its empty commands).
    static constexpr UINT64 kTessyCamClassicCountOffset = (static_cast<UINT64>(kTessyAtlasRows) * 12u + 15u) & ~UINT64{ 15u };
    static constexpr UINT64 kTessyAtlasArgsRegionBytes =
        kTessyCamClassicCountOffset + ((static_cast<UINT64>(render::kShadowViewCeiling) * 4u + 15u) & ~UINT64{ 15u });
    // R19.7 (were GpuScene's): row set 2 is the camera's (the cluster view, N5's G-buffer), row set 3 the SDSM partitions'.
    static constexpr std::uint32_t kTessyCameraRowSet = 2u;
    static constexpr std::uint32_t kTessySunRowSet = 3u;
    // A partition's virtual groups are shared out over this many 256-thread groups (vg % split), each with its own run and
    // its own DispatchMesh: one 1024-thread group a partition left the GPU nearly idle -- 0.05 ms of cull on the grove for
    // 6 k tests, as much as the clusters saved the draw.
    static constexpr std::uint32_t kTessySunSplit = 16u;
    // (a partition is a cascade tile: render::sdsm::kMaxPartitions == CascadeHzb::kCascades)
    static_assert(render::CascadeHzb::kCascades * kTessySunSplit <= render::kShadowViewCeiling, "the SDSM runs fit the row set");

    // GPU-idle, once (after the cluster tables' upload): the buffers, fixed sizes, one region a frame, and their heap.
    void EnsureResources(ID3D12Device* dev, ResourceDeclarations decls);
    D3D12_CPU_DESCRIPTOR_HANDLE Descriptor(UINT frame, UINT slot) const;
    void EnsureStatsReadback(ID3D12Device* dev);
    void PollStats(std::uint64_t now); // the counters of frame now - kFrameCount, logged every 5 s

    // R19.7: the cluster cull kernels and the cluster view's PSOs, once with the GPU scene's shader resources.
    void CreateShaders(Renderer* renderer);
    // R19.7: the culls' decisions about the clusters (PrepareCullPass's, PrepareDirectionalCullPass's blocks): each sets
    // its frame flag, its verdict and the event on a change. `viewDagValid`: the cull's per-view DAG ring exists;
    // `wanted`: tessy.debug asks for the cluster view (and the camera row is drawn by the GPU).
    void DecideAtlas(GpuScene& scene, ShadowCull::CullDecisions& dec, bool readbackWanted, bool viewDagValid,
                     RenderGraphPassContext& ctx);
    void DecideView(GpuScene& scene, ShadowCull::CullDecisions& dec, bool wanted, RenderGraphPassContext& ctx);
    void DecideSun(GpuScene& scene, ShadowCull::DirectionalCullDecisions& dec, std::uint32_t views,
                   RenderGraphPassContext& ctx);
    // A frame the main cull skips has no SDSM clusters (its builder decides after this one), no cleared counters and
    // no cluster view; the directional cull clears its own flag whatever it decides.
    void ResetCullFrame() { tessySunFrame_ = false; tessyCountersCleared_ = false; tessyViewFrame_ = false; }
    void ClearSunFrame() { tessySunFrame_ = false; }
    void SetCountersCleared(bool cleared) { tessyCountersCleared_ = cleared; } // the main cull zeroes the whole region
    bool CullKernelReady() const { return tessyAtlasCullMat_ && tessyAtlasHeap_; }
    ID3D12Resource* CamDeferredBuffer() const { return tessyCamDeferred_.Get(); }
    ID3D12Resource* ArgsBuffer() const { return tessyAtlasArgs_.Get(); } // DispatchMesh args + N5's classic counts
    // The passes' declarations of the cluster buffers and the records the main / directional cull make.
    void UseForCull(RenderGraphPassContext& ctx, D3D12_RESOURCE_STATES camDeferred) const;
    void UseForDraws(RenderGraphPassContext& ctx, bool camDeferred) const;
    bool PrepareStatsCopy(RenderGraphPassContext& ctx);
    void RecordClearCounters(Renderer* renderer, ID3D12GraphicsCommandList* cl, UINT f);
    void RecordOutputBarriers(Renderer* renderer, ID3D12GraphicsCommandList* cl);
    void RecordStatsCopy(ID3D12GraphicsCommandList* cl, UINT f);
    void RecordSunStatsCopy(ID3D12GraphicsCommandList* cl, UINT f);

    // [0] [4] [8] claims of row sets 0-2, [12] not fit, [16] tested, [20] camera deferred, [24] [28] camera triangles / DAG
    // clusters; [32] [36] [40] [44] [48] the SDSM rows' claim, not fit, tested, triangles, clusters holding no sample
    // (tessy.clusterCull) -- a range of its own (descriptor 8 clears it in Main_SdsmCull, after the main cull and the
    // camera's post pass used theirs); [64] row sets 0-2's clusters holding no sample; [80 + 4 r] camera run r's finished
    // slices (tessy.camSplit: the last one writes the run's classic count -- tessy_atlas_cull_cs kRunDoneOffset).
    static constexpr UINT kTessyCamRunDoneOffset = 80u;
    static constexpr std::uint32_t kTessyCamRunsMax = 64u;
    static constexpr std::uint32_t kTessyCamSplitMax = 32u;
    static constexpr UINT kTessyAtlasCounterBytes = kTessyCamRunDoneOffset + 4u * kTessyCamRunsMax;
    static constexpr UINT kTessySunCounterOffset = 32u;
    static constexpr UINT kTessySunCounterBytes = 32u;
    static constexpr UINT kTessyRectCulledOffset = 64u;
    static constexpr UINT kTessyAtlasDescriptorsPerFrame = 9u;
    // N5: the clusters the camera row's cull deferred (last frame's pyramid hid them), {caster, cluster, camId, base
    // vertex} or dead; one region a frame. Main_ShadowCull writes it (UAV), Main_CamCullPost reads it (NON_PIXEL).
    static constexpr std::uint32_t kTessyCamDeferCap = 65536u;
    static_assert(kTessyAtlasCounterBytes % 16u == 0u, "the counter buffer's RAW views start on 16 bytes");
    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    void RecordTessySunCull_(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                             const ShadowCull::DirectionalCullDecisions& dec, bool empty);
    // Tessy (tessy.sdsm): partition p's surviving meshlets as one DispatchMesh into the bound tile, with the partition's
    // GPU-written view CB -- after RecordIndirectShadowDraws drew the rest of pass A. Nothing when the SDSM cull did not
    // take its clusters this frame.
    void RecordTessySunDraw(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t partition,
                            D3D12_GPU_VIRTUAL_ADDRESS viewCB);
    D3D12_GPU_DESCRIPTOR_HANDLE TessyAtlasDrawTable(GpuScene& scene, Renderer* renderer, UINT f);
    // Draws the camera row's records in colour into the bound scene colour + depth (Main_DebugDraw). `viewCB` = the
    // camera's G-buffer PerView (BuildGBufferViewCB). False when the view is off this frame.
    bool RecordTessyView(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                         D3D12_GPU_VIRTUAL_ADDRESS viewCB);
    // `frustumSrv`: the SDSM row set's planes (SdsmShadows::FrustumSrv); the others read the frustum ring. `empty`: no
    // virtual group is read -- every view's run is written empty. `partitionSrv` / `sunTexels`: the SDSM row set's
    // partitions (their lightViewProj) and the tiles' content rect, for tessy.clusterCull (none: no test there).
    void RecordTessyAtlasCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                              const ShadowCull::CullDecisions& dec, std::uint32_t rowSet,
                              D3D12_CPU_DESCRIPTOR_HANDLE frustumSrv = {}, bool empty = false,
                              D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv = {}, float sunTexels = 0.0f);
    // R19.7: what GpuScene forwarded here (its readouts and the frame's switches), moved verbatim.
    const char* TessySunVerdict() const { return tessySunVerdict_; }
    // Those counters as last polled: [0] main rows', [1] S7 static rows', [2] the camera's (the cluster view, N5's
    // G-buffer pass A) meshlet records, [3] views (or camera runs) that did not fit, [4] clusters tested, [5] the camera
    // clusters last frame's pyramid hid (N5: deferred to pass B), [6] / [7] the camera runs' triangles / DAG clusters
    // written in pass A (N7d); [8] the SDSM partitions' meshlet records, [9] their runs that did not fit, [10] their
    // clusters tested, [11] their triangles (tessy.sdsm); the row set's cap.
    const std::array<std::uint32_t, 84>& TessyAtlasStats() const { return tessyAtlasStats_; }
    // The cluster view: on this frame (PrepareCullPass decided it), and its verdict ("on (clusters)", or why not).
    bool TessyViewThisFrame() const { return tessyViewFrame_; }
    const char* TessyViewVerdict() const { return tessyViewVerdict_; }

private:
    GpuResource tessyAtlasVisible_;
    GpuResource tessyAtlasInfo_;
    GpuResource tessyAtlasArgs_;
    GpuResource tessyAtlasCounter_;
    // per frame: 4 UAVs, 2 SRVs, N5's deferred UAV + SRV, the SDSM counters' UAV (the clear's range)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyAtlasHeap_;
    UINT tessyAtlasIncr_ = 0;
    std::shared_ptr<Material> tessyAtlasCullMat_;       // tessy_atlas_cull_cs.hlsl
    std::shared_ptr<Material> tessyCameraCullMat_;      // ...TESSY_CULL_THREADS=1024: the camera row (N5, the cluster view)
    GpuResource tessyCamDeferred_; // N5: the camera row's deferred clusters (kTessyCamDeferCap)
    bool tessyAtlasDagLogged_ = false;                  // N7e: the atlases' DAG cut as last logged
    std::shared_ptr<Material> tessyViewMat_;            // ...TESSY_VIEW: the cluster view's colour draw (Main_DebugDraw)
    std::shared_ptr<Material> tessyViewMaskedMat_;
    bool tessyViewFrame_ = false;                       // ...and the cluster view's, read by Main_DebugDraw
    std::uint32_t tessyViewMode_ = 0;                   // tessy::g_debugView as this frame took it (1 clusters, 2 meshlets)
    const char* tessyAtlasLogged_ = nullptr;            // the verdict last logged (an event per change)
    bool tessySunFrame_ = false;                        // PrepareDirectionalCullPass's decision, read by Main_SdsmShadow
    bool tessyCountersCleared_ = false;                 // PrepareCullPass's: the main cull zeroes the whole counter region
    const char* tessySunVerdict_ = "off";               // tessy.sdsm's verdict (Developer Controls, get_readouts)
    const char* tessySunLogged_ = nullptr;
    const char* tessyViewLogged_ = nullptr;
    const char* tessyViewVerdict_ = "off";              // the cluster view's verdict, for Developer Controls
    std::uint64_t tessyAtlasTableFrame_ = ~0ull;        // the draw table, staged once a frame (drawTableMutex_)
    std::mutex drawTableMutex_; // R19.7: the views stage it on workers in parallel (was IndirectShadowDraws' mutex)
    D3D12_GPU_DESCRIPTOR_HANDLE tessyAtlasTable_{};
    // The counters of frame N - kFrameCount: [0] [1] [2] the row sets' claimed records, [3] views that did not fit, [4]
    // clusters tested, ... [8..11] the SDSM rows' (logged every 5 s while a cluster row set runs).
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyAtlasStatsReadback_;
    std::array<std::uint64_t, render::kFrameCount> tessyAtlasStatsFrame_{};
    std::array<std::uint32_t, kTessyAtlasCounterBytes / 4u> tessyAtlasStats_{};
};
