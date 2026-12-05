#pragma once

// Architecture plan R19.5 (12.0, p. 6): the per-frame culls as a type of their own, out of ShadowGpuData (R19.0's table:
// cull*, indirectArgs*, the visible lists, local(Static)Args/Counts_, deferred*, hzb*, cascadeHzb_, the views) -- the views'
// rings and CPU mirrors, the cull outputs, the cascade HZB pass B and its stats, the UAV table, the kernels' materials,
// the frame's decisions -- and the methods that need only them. The state stays open (`cull_.x_`) while the main culls
// that bind the GPU scene (PrepareCullPass, RecordCull, the directional and SDSM culls) are GpuScene's (R19.6).

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/containers/inl_vector.h"         // tc::inl_vector (CullDecisions)
#include "core/math/Math.h"                      // Math::float3
#include "rendering/core/RenderConstants.h"      // render::kFrameCount, kShadowViewCeiling, kVsmShadowViews
#include "rendering/renderables/InstanceTypes.h" // render::ShadowViewFrustum
#include "rendering/shadows/CascadeHzb.h"        // render::CascadeHzb
#include "rendering/shadows/FrameRings.h"        // render::FrameRing / FrameUavRing
#include "shaders/shared/capacities.h"           // TC_VSM_MAX_SETUP_GROUPS (CullDecisions)

class GpuScene;
class CameraIndirectGBuffer;
class Frustum;
class Material;
class Renderer;
struct RenderGraphPassContext;

class ShadowCull
{
public:
    using Ring = render::FrameRing;
    using UavRing = render::FrameUavRing;
    using ViewMask = std::array<std::uint32_t, ((render::kShadowViewCeiling + 127u) / 128u) * 4u>;

    // R19.7: the main and the directional cull's decisions (were GpuScene's).
    struct CullDecisions
    {
        bool active = false;      // every gate RecordCull used to re-check
        bool useUnified = false;  // the DEFAULT-heap instance/bounds mirror is usable this frame
        bool giOn = false;        // GI folding runs, so the scatter fills the GI region
        bool readback = false;    // the one-shot validation readback runs on this frame
        // Occlusion plan S5b: the cascade views' casters are tested against last frame's light
        // pyramids and the hidden ones deferred (never on a validation-readback frame: the CPU
        // reference is the frustum alone). Also what the three S5b passes gate on this frame.
        bool hzb = false;
        // Occlusion plan S4: the cull also fills the camera's args + visible list this frame.
        bool gbuffer = false;
        // Occlusion plan S5: ...and tests them against last frame's camera pyramid, deferring
        // the hidden ones (the previous pyramid was valid; the three S5 passes run).
        bool camHzb = false;
        // Local-light plan S6a: the atlas local views' rows are compacted after the cull (cull_.localArgs_ / cull_.localCounts_)
        // for one ExecuteIndirect per view; `localViews` = how many views from render::kShadowViewCascades (the slots up
        // to the last one in use: what a draw may ask for). The light grid plan's «Попутная правка», item 1: the walks
        // over them (the static rows' clear, the compaction, Tessy's atlas cull) go by `localRows` ROWS, row r the local
        // view r + (r >= localGapAt ? localGap : 0) -- the extra spot slots no light uses are stepped over.
        bool localCompact = false;
        std::uint32_t localViews = 0;
        std::uint32_t localRows = 0;
        std::uint32_t localGapAt = 0;
        std::uint32_t localGap = 0;
        // Local-light plan S7: the cull splits the local views' static casters into their own rows this frame.
        bool localSplit = false;
        // Tessy N4: the atlas views' records of groups with clusters go cluster by cluster (tessy_atlas_cull_cs, before
        // the compaction; the draw is RecordIndirectShadowDraws'). Needs localCompact, a mesh shader, never the
        // validation-readback frame (the cull's args are compared with a CPU count there).
        bool tessyAtlas = false;
        bool tessyAtlasDag = false;   // N7e: ...and a group with a cluster DAG takes its cut (tessy.lod) by each view's light
        bool tessyAtlasStats = false; // its counters go to the readback at the consume point
        // The cluster view (tessy::g_debugView): the camera row's clusters as records (the same kernel, row set 2),
        // drawn in colour by Main_DebugDraw (RecordTessyView). While it is on the camera's two-pass HZB stays off.
        bool tessyView = false;
        // Tessy N5 (tessy::g_gbuffer): the camera row through the same kernel BY PSO RUN -- culled by the camera
        // frustum, its rows zeroed for the classic G-buffer, one row per merged run (`tessyCamRows` of them) -- and
        // each run's mesh shader twin draws them in pass A (RecordIndirectGBufferDraws). Never on the validation frame.
        bool tessyGBuffer = false;
        std::uint32_t tessyCamRows = 0;
        std::uint32_t tessyCamSplit = 1; // groups a run (tessy.camSplit): pass A's rows are tessyCamRows x this
        // ...and with the camera's two-pass HZB on this frame, its clusters last frame's pyramid hid go to the deferred
        // list (TessyCamDeferred) for Main_CamCullPost's retest (tessy_camera_post_cs.hlsl) and Main_GBufferB's draw.
        bool tessyCamHzb = false;
        // N7d (tessy::g_lod): the camera's runs draw a mesh group with a cluster DAG by the DAG's cut, each caster its own
        // -- the camera (LastCameraPos) and LodSelect's pixels per unit / lod.pixelError, taken by the builder. tessy.lod
        // turns the cluster G-buffer on for it.
        bool tessyCamDag = false;
        float tessyDagCam[4] = {};
        float tessyWind0[4] = {}; // the frame's wind, as the views' PerView carry it (the clusters' sway pad)
        float tessyWind1[4] = {};
        // Plan S9e: SetLocalRadiusThreshold's values, taken by the builder (the record may run on a worker).
        Math::float3 localCamPos = Math::float3(0.0f, 0.0f, 0.0f);
        float localRadiusSq = 0.0f;
        ViewMask localWindRigid{};      // SetLocalWindRigid's, likewise
        ViewMask tessyStaticViews{};    // SetLocalStaticDrawn's (Tessy N4: the static rows' cluster cull)
        std::uint32_t base = 0;         // cull outputs -> UAV
        std::uint32_t unifiedCopy = 0;  // unified instance/bounds -> COPY_DEST
        std::uint32_t giWrite = 0;      // ...-> UAV for the scatter
        std::uint32_t giRead = 0;       // each folded object's instance buffer -> NPS
        std::uint32_t giRestore = 0;    // ...and back to its owner's canonical
        std::uint32_t unifiedRead = 0;  // unified instance/bounds -> NPS for the cull + the draws
        std::uint32_t valCopy = 0;      // indirect args -> COPY_SOURCE for the readback
        std::uint32_t consume = 0;      // args -> INDIRECT_ARGUMENT, visible list -> vertex stream
        tc::inl_vector<std::uint16_t, TC_VSM_MAX_SETUP_GROUPS> giCasterIdx; // vsm::kMaxMeshGroups's capacity (R18.9)
    };

    struct DirectionalCullDecisions
    {
        bool active = false;
        std::uint32_t views = 0;                   // how many directional slots to re-cull
        D3D12_CPU_DESCRIPTOR_HANDLE planeSrv{};    // the GPU-written planes (SdsmShadows::FrustumSrv)
        // S15 + occlusion S5b: the GPU-written CascadeHzbCB (SdsmShadows::CullCbAddress). Non-zero
        // turns the two-pass occlusion cull on for the mode -- the cull defers whatever LAST
        // frame's tile pyramid hid, and the post pair below cleans up the bad guesses.
        D3D12_GPU_VIRTUAL_ADDRESS hzbCB = 0;
        bool hzb = false;
        // Tessy (tessy.sdsm): the partitions' records of groups with clusters go cluster by cluster -- the atlas kernel's
        // row set 3 against the same planes, after the re-cull; Main_SdsmShadow draws them (RecordTessySunDraw). Pass B
        // (the casters last frame's tile pyramid hid) stays classic.
        bool tessySun = false;
        bool tessySunStats = false;                // its counters go to the readback at the consume point
        bool tessySunClear = false;                // its counters need their own clear (the main cull's cleared none)
        // tessy.lod: the camera draws the DAG's cut this frame, and the partitions cut it with the camera's eye and
        // threshold (`tessyDagCam`): a caster then draws the clusters its receiver drew (the caster/receiver contract).
        bool tessySunDag = false;
        float tessyDagCam[4] = {};
        // tessy.clusterCull: the partitions' matrices (SdsmShadows::PartitionSrv) and their viewport, the tile's content
        // rect (Renderer::ShadowTileContentTexels), filled by the pass builder.
        D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv{};
        float tileTexels = 0.0f;
        float tessyWind0[4] = {};                  // the frame's wind (the clusters' sway pad), filled by the pass builder
        float tessyWind1[4] = {};
        std::uint32_t base = 0;                    // args/visible list -> UAV
        std::uint32_t consume = 0;                 // args -> INDIRECT_ARGUMENT, list -> vertex stream
    };

    struct CullPostDecisions
    {
        bool active = false;
        bool stats = false;
        std::uint32_t base = 0;     // pass-B args/list + deferred -> UAV (already, from the main cull)
        std::uint32_t consume = 0;  // args -> INDIRECT_ARGUMENT, list -> vertex stream, counters -> COPY_SOURCE
        std::uint32_t restore = 0;  // counters -> UAV (their canonical)
    };

    struct SdsmHzbState
    {
        bool on = false;                 // the pyramids exist and the test should run this frame
        std::uint32_t prevValid[4] = { 0u, 0u, 0u, 0u };
        std::int32_t viewRect[4] = { 0, 0, 0, 0 };
        std::uint32_t hzbSize[2] = { 0u, 0u };
    };

    static constexpr UINT kHzbStatsBytes = 12 * sizeof(std::uint32_t);

    // Occlusion plan S5b: the post culls' builders (Main_ShadowCullPost, its SDSM twin -- `hzbCB` the analyze pass's
    // CascadeHzbCB), the cascade pyramids' views for the frame (`indirectReady`: the shadow draws can run), the stats.
    CullPostDecisions PrepareCullPostPass(RenderGraphPassContext& ctx);
    // The SDSM twin of PrepareCullPostPass: the deferred casters retested against THIS frame's
    // pyramids. Identical machinery; the only difference is that the matrices come from the
    // GPU-written CB rather than from CascadeHzb's CPU history.
    CullPostDecisions PrepareSdsmCullPostPass(RenderGraphPassContext& ctx, D3D12_GPU_VIRTUAL_ADDRESS hzbCB);
    // Once per frame from Scene, after UpdateCascades and UpdateViewFrustums: this frame's
    // cascade light view-projections (forward-Z), whether the knob + mode want the test, and
    // the tile content size the pyramids are built over. Creates the pyramids on first use.
    void SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber, bool wantOn,
                            UINT contentRes, bool indirectReady);
    // S15: the SDSM twin. Same pyramids, same residency, same PrevValid bookkeeping -- but the
    // matrices are the analyze pass's, not the CPU's. Returns what the analyze has to put in the
    // CascadeHzbCB block it writes, so the two cannot disagree about whether the test is on.
    SdsmHzbState SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber, bool wantOn, UINT contentRes, bool indirectReady);
    void EnsureHzbStatsReadback(ID3D12Device* dev);
    void PollHzbStats(std::uint64_t now); // the counters of frame now - kFrameCount
    bool HzbRingsValid() const
    {
        return deferredList_.Valid() && deferredCount_.Valid() && indirectArgsB_.Valid() && visibleListB_.Valid();
    }

    // Tessy: a lamp view's atlas matrix and viewport (texels; 0 = no test), tessy_atlas_cull_cs TessyViewRect's twin. The
    // atlas draws read the size back for their mesh shader's triangle cull (RecordIndirectShadowDraws).
    struct TessyViewRectGpu { DirectX::XMFLOAT4X4 viewProj; DirectX::XMFLOAT4 size; };

    // A6: 12 = camGbuf_.camCmds_ RAW, 13 = camGbuf_.camCmdsB_ RAW; S6a: 14 localArgs_, 15 localCounts_; S7: 16 staticArgs_ RAW,
    // 17 staticVisibleList_, 18 localStaticArgs_, 19 localStaticCounts_.
    static constexpr std::size_t kCullUavSets = 20;
    // R19.7: the cull's kernels, rings and UAV table (the camera's rings in it), from the GPU scene's rebuild; its view
    // slots once a frame from Scene; the level unload.
    bool CreateShaders(Renderer* renderer); // false: the clear or the cull failed (the indirect path is then off)
    void AllocateFrameBuffers(Renderer* renderer, std::size_t numViews, std::size_t groups, std::size_t casters);
    void RebuildDescriptors(Renderer* renderer, const CameraIndirectGBuffer& cam);
    // Per-frame upload of the active shadow views' frustum planes into this frame's region.
    // `frustums[i]` may be null (inactive view slot → reject-all sentinel so the cull emits
    // zero for it). `count` is the fixed view-slot count (stable view->slot mapping for the cull).
    // Local-light plan S9e: `local[i]` (null = none) is a spot / point-face slot's light bounds and UE hull, packed
    // beside its 6 planes (render::kLocalView*Slot); a local slot without one is uploaded without them.
    void UpdateViewFrustums(Renderer* renderer, const Frustum* const* frustums, size_t count,
                            const render::LocalViewCull* const* local = nullptr);
    // Local-light shadow plan S9: which cull views this frame actually uses -- VSM's whole prefix
    // (render::kVsmShadowViews) and, past it, the occupied extra spot / point-face slots (render::ActiveShadowSlots:
    // by VSM the two runs of them, the atlas modes every slot up to the last). The clear and the cull walk only these
    // (each view costs its row of args plus one frustum test per caster); a slot outside them is never drawn from.
    // Clamped to [kVsmShadowViews, the rows the last Rebuild made]. Plan S9e: BuiltViewCount() --
    // render::MaxShadowViews() at that Rebuild; a capacity growth rebuilds.
    void SetActiveSlots(const render::ActiveShadowSlots& slots, std::uint32_t builtViews);
    void Reset();
    void SetLastCameraPos(const DirectX::XMFLOAT3& pos) { lastCameraPos_ = pos; } // RefreshCasterLods, every frame
    bool GiScatterReady() const;
    D3D12_CPU_DESCRIPTOR_HANDLE ViewFrustumSrv(UINT frameIndex) const { return viewFrustums_.Srv(frameIndex); }
    // The camera's post pass shares the counters, their readback and the UAV table; its draws and the scene's check
    // ask whether the kernels are up.
    void UseDeferredCount(RenderGraphPassContext& ctx, D3D12_RESOURCE_STATES state) const;
    bool PrepareHzbStatsCopy(RenderGraphPassContext& ctx); // the counters to COPY_SOURCE, the frame stamped
    void RecordHzbStatsCopy(ID3D12GraphicsCommandList* cl, UINT f);
    std::uint32_t CastersThisFrame() const { return cullCastersThisFrame_; }
    const D3D12_CPU_DESCRIPTOR_HANDLE* CullUavs() const { return cullUav_.data(); } // kCullUavSets x kFrameCount
    bool KernelsReady() const { return cullClearMat_ && cullMat_; }
    // The cull's outputs, read by the draws (RecordIndirectShadowDraws) and the atlas cluster cull.
    const UavRing& IndirectArgs() const { return indirectArgs_; }
    const UavRing& VisibleList() const { return visibleList_; }
    const UavRing& IndirectArgsB() const { return indirectArgsB_; }
    const UavRing& VisibleListB() const { return visibleListB_; }
    const UavRing& StaticVisibleList() const { return staticVisibleList_; }
    const UavRing& LocalArgs() const { return localArgs_; }
    const UavRing& LocalCounts() const { return localCounts_; }
    const UavRing& LocalStaticArgs() const { return localStaticArgs_; }
    const UavRing& LocalStaticCounts() const { return localStaticCounts_; }
    const Ring& ViewFrustums() const { return viewFrustums_; }
    const Ring& ViewDag() const { return viewDag_; }
    const Ring& ViewRect() const { return viewRect_; }
    // A lamp view's atlas texels (its mesh shader's triangle cull), 0 past the uploaded views.
    float ViewRectTexels(std::uint32_t slot) const { return slot < cpuViewRect_.size() ? cpuViewRect_[slot].size.x : 0.0f; }

    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    // NOT const: it commits this frame's cross-frame state — the one-shot validation snapshot and
    // the readback buffer — the way an AddPass2 builder is supposed to, instead of leaving it to
    // the record body where an inner allocation failure could skip a point that was declared.
    CullDecisions PrepareCullPass(GpuScene& scene, RenderGraphPassContext& ctx);
    void RecordCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullDecisions& dec);
    DirectionalCullDecisions PrepareDirectionalCullPass(GpuScene& scene, RenderGraphPassContext& ctx,
                                                        D3D12_CPU_DESCRIPTOR_HANDLE planeSrv, std::uint32_t views,
                                                        D3D12_GPU_VIRTUAL_ADDRESS hzbCB, bool hzb);
    void RecordSdsmCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                            const CullPostDecisions& dec, D3D12_GPU_VIRTUAL_ADDRESS hzbCB);
    void RecordDirectionalCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                               const DirectionalCullDecisions& dec);
    void RecordCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                        const CullPostDecisions& dec);
    // R19.7: what GpuScene forwarded here (its readouts and the frame's switches), moved verbatim.
    // Plan S9e: UE r.Shadow.RadiusThreshold for the local views' MOVABLE rows -- this frame's camera position and
    // (threshold x LODDistanceFactor)^2, 0 = off. Once per frame from Scene, before the cull records.
    void SetLocalRadiusThreshold(const Math::float3& camPos, float thresholdSq)
    {
        localCamPos_ = camPos;
        localRadiusThresholdSq_ = thresholdSq;
    }
    // render::g_localShadowWindRange: the local views whose light is past the range this frame -- their wind-only
    // casters are static for them (cached, drawn rigid). Once per frame from Scene, before the cull records.
    void SetLocalWindRigid(const ViewMask& mask) { localWindRigid_ = mask; }
    // Local-light plan S7 x Tessy N4: the local views that DRAW their static rows this frame (a cache miss fills the
    // pool, an uncached view draws them itself; a hit copies them in). The atlas cluster cull skips the rest's static
    // rows -- on a still frame nearly every view hits, and those rows held three quarters of its records.
    void SetLocalStaticDrawn(const ViewMask& mask) { localStaticDrawn_ = mask; }
    // Decided by PrepareCullPass; the S5b passes' builders read it (builders run serially, in
    // schedule order, so the cull's decision is final by the time they ask).
    bool CascadeHzbCullThisFrame() const { return hzbCullThisFrame_; }
    // The readout: this frame's deferred (weighted) and pass-B entries of frame N - kFrameCount.
    std::uint32_t CamHzbDeferred() const { return hzbStats_[9]; }
    std::uint32_t CamHzbDrawnB() const { return hzbStats_[10]; }
    render::CascadeHzb& CascadeHzbRef() { return cascadeHzb_; }
    std::uint32_t HzbDeferred(unsigned c) const { return c < render::CascadeHzb::kCascades ? hzbStats_[c] : 0u; }
    std::uint32_t HzbDrawnB(unsigned c) const { return c < render::CascadeHzb::kCascades ? hzbStats_[render::CascadeHzb::kCascades + c] : 0u; }
    std::uint32_t ViewFrustumCount() const { return viewFrustumCount_; }
    // Rung 0 (Step 3): the GPU-driven indirect-execution buffers, produced by the Step 4 cull
    // compute (UAV) and consumed by ExecuteIndirect (Step 6) / the indirect VS (Step 5).
    // DEFAULT-heap, kFrameCount-region rings; unused (no descriptors) until Step 4. Region f
    // occupies [f*RegionBytes, (f+1)*RegionBytes). Getters return null / 0 until Rebuild.
    ID3D12Resource* IndirectArgsBuffer() const { return indirectArgs_.buffer.Get(); }     // D3D12_DRAW_INDEXED_ARGUMENTS[view*group]
    ID3D12Resource* VisibleListBuffer() const { return visibleList_.buffer.Get(); }       // uint32 caster ids
    ID3D12Resource* IndirectCountsBuffer() const { return indirectCounts_.buffer.Get(); } // uint32 per-view draw count
    size_t IndirectArgsRegionBytes() const { return indirectArgs_.regionBytes; }
    size_t VisibleListRegionBytes() const { return visibleList_.regionBytes; }
    size_t IndirectCountsRegionBytes() const { return indirectCounts_.regionBytes; }
    // Camera position captured by RefreshCasterLods this frame — the VSM wind falloff's
    // origin (gWindFade). Lives here because this class already receives the camera each
    // frame and VirtualShadowMap does not.
    const DirectX::XMFLOAT3& LastCameraPos() const { return lastCameraPos_; }

private:
    Ring viewFrustums_;  // per-view ShadowViewFrustum
    Ring viewDag_;       // Tessy N7e: per view {eye, texels per unit at distance 1 / tessy.lodShadowTexels} (0 = no DAG cut)
    Ring viewRect_;      // Tessy: per view TessyViewRectGpu (tessy_atlas_cull_cs ViewRects: tessy.clusterCull on the lamps)
    UavRing indirectArgs_;   // per (view, mesh-group) D3D12_DRAW_INDEXED_ARGUMENTS
    UavRing visibleList_;    // per (view, mesh-group) visible caster ids (uint32)
    UavRing indirectCounts_; // per view draw count (uint32)
    // Local-light plan S6a: per atlas local view (slot - kShadowViewCascades) its non-empty records, pointed at the
    // mega VB/IB, and their count (both rest INDIRECT_ARGUMENT). Decided per frame by PrepareCullPass (main thread).
    UavRing localArgs_;
    UavRing localCounts_;
    // Local-light plan S7: on a split frame the cull writes a local view's STATIC casters here (row = slot -
    // kShadowViewCascades, the same layout as the main pair), compacted like the main rows into localStatic*.
    UavRing staticArgs_;
    UavRing staticVisibleList_;
    UavRing localStaticArgs_;
    UavRing localStaticCounts_;
    // Occlusion plan S5b (cascade light-space HZB cull). Per cascade: the casters the main cull
    // deferred (last frame's pyramid hid them), the 8 counters ([c] deferred, [4 + c] drawn by
    // pass B), and pass B's own args + visible list -- cascade rows only, the same per-row layout
    // as the main pair so RecordIndirectShadowDraws draws either.
    UavRing deferredList_;
    UavRing deferredCount_;
    UavRing indirectArgsB_;
    UavRing visibleListB_;
    render::CascadeHzb cascadeHzb_;
    std::shared_ptr<Material> cullPostMat_;      // shadow_cull_post_cs.hlsl
    bool hzbCullThisFrame_ = false;              // PrepareCullPass's decision, for the S5b builders
    // The cull shaders' b1, filled by PrepareCullPass -- at BUILDER time, before the Main_CsmHzb
    // builder marks this frame's pyramids built. Filling it at record time read the mark of the
    // same frame and never saw a valid previous pyramid (measured: hzbDef 0 on every frame).
    render::CascadeHzb::GpuParams hzbParams_{};
    std::uint32_t hzbPrevValidMask_ = ~0u;       // last logged mask (a state-change event)
    std::uint32_t cullCastersThisFrame_ = 0;     // the visible/deferred lists' per-view stride this frame
    Microsoft::WRL::ComPtr<ID3D12Resource> hzbStatsReadback_; // READBACK, kFrameCount x 8 uints
    std::array<std::uint64_t, render::kFrameCount> hzbStatsFrame_{};
    // [0..4) cascade deferred, [4..8) cascade pass B, [8] camera deferred entries, [9] the same
    // weighted (a fading caster twice), [10] camera pass-B entries, [11] spare.
    std::array<std::uint32_t, 12> hzbStats_{};  // last polled counters
    // Non-shader-visible UAVs for the cull outputs, one per ring region:
    // [0..kFrameCount)=args (RAW), [kFrameCount..2k)=visibleList, [2k..3k)=counts,
    // S5b: [3k..4k)=deferredList, [4k..5k)=deferredCount, [5k..6k)=argsB (RAW), [6k..7k)=visibleListB,
    // S4: [7k..8k)=camArgs (RAW), [8k..9k)=camVisibleList,
    // S5: [9k..10k)=camDeferred, [10k..11k)=camArgsB (RAW), [11k..12k)=camVisibleListB.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> cullUavHeap_;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kCullUavSets * render::kFrameCount> cullUav_{};
    std::shared_ptr<Material> cullClearMat_;     // shadow_cull_clear_cs.hlsl
    std::shared_ptr<Material> cullMat_;          // shadow_cull_cs.hlsl
    std::shared_ptr<Material> giScatterMat_;     // shadow_gi_scatter_cs.hlsl (Step 4)
    std::uint32_t viewFrustumCount_ = 0; // fixed shadow-view slot count
    render::ActiveShadowSlots activeSlots_{}; // S9: the views the clear / cull walk this frame (SetActiveSlots)
    DirectX::XMFLOAT3 lastCameraPos_{};        // see LastCameraPos
    std::vector<render::ShadowViewFrustum> cpuViewFrustums_; // CPU mirror (validation)
    std::vector<DirectX::XMFLOAT4> cpuViewDag_;              // Tessy N7e: viewDag_'s, built here and copied once
    std::vector<TessyViewRectGpu> cpuViewRect_;
    ViewMask localWindRigid_{}; // SetLocalWindRigid
    ViewMask localStaticDrawn_{}; // SetLocalStaticDrawn
    Math::float3 localCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: SetLocalRadiusThreshold
    float localRadiusThresholdSq_ = 0.0f;
};
