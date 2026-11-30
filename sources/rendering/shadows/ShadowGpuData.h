#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/containers/inl_vector.h"
#include "rendering/core/RenderConstants.h"
#include "rhi/ResourceDeclarations.h"
#include "rendering/renderables/InstanceTypes.h"
#include "rendering/shadows/CascadeHzb.h"       // occlusion plan S5b: the cascade light-space pyramids
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kMaxMeshGroups (the per-group override table)
#include "shaders/shared/shader_types.h"
#include "shaders/shared/tessy_cluster.h" // TessyCluster's fields, once (R5.3)
#include "shaders/shared/tessy_cluster_lod.h" // TessyClusterLod's fields, once (R5.3)
#include "shaders/shared/camera_hzb.h" // CameraHzbParams's fields, once (R5.3)

class Renderer;
class GpuIdlePoint; // R8.1: rendering/core/GpuIdlePoint.h
struct RenderGraphPassContext;
class RenderableObjectBase;
class Frustum;
class Material;
class MaterialData;
class Mesh;

// Rung 0 (Steps 1-2): the GPU-side data the future GPU-driven shadow pipeline consumes.
// All buffers are ALLOCATED + MAINTAINED here but NOT yet read by any pass (add-dormant).
//
// Three logical buffers, each an upload-heap ring of render::kFrameCount regions
// (the LightManager spot/point pattern — persistently mapped, CPU-written, no barriers,
// so nothing perturbs the D3D12 validation / GBV surface). Ring-buffering by frame index
// is the WAR guard: frame N writes region N % kFrameCount, and BeginFrame has fenced that
// slot's prior user before it is reused.
//
//  1. Per-caster INSTANCE data (Step 1) — `render::InstancePerObject` per shadow caster,
//     addressed by caster id = enumeration index over the scene's objects. The eventual
//     indirect shadow VS (Step 5) reads world/prevWorld from here.
//  2. Per-caster BOUNDS (Step 2) — `render::CasterBounds` (world center+radius+half-extents)
//     in lockstep with (1): same caster id, same change-detection, same ring. The Step 4
//     cull compute tests these against the view frustum planes.
//  3. Per-view FRUSTUM planes (Step 2) — `render::ShadowViewFrustum` (up to 12 inward planes) for
//     every active shadow view, rewritten each frame (views move every frame). The other
//     per-view cull input for Step 4.
//
// UPDATE. Rebuild() does a full fill of the per-caster buffers at level load. Per frame
// UpdateForFrame() recomputes each caster's instance + bounds and re-uploads ONLY the
// changed ones (propagating each change across all ring regions) — a static scene does
// zero re-uploads after warmup. UpdateViewFrustums() rewrites this frame's frustum region
// from the active shadow views.
class ShadowGpuData
{
public:
    // Full (re)build of the per-caster buffers for a caster set — call at level load, under
    // GPU idle. Assigns caster ids = enumeration order over `objects` (shadow casters only).
    // `sameGeometry`: only the view capacity changed (Scene::ReconcileShadowCapacity) -- the casters and what they draw
    // are as they were, so the local shadow cache's pictures stay valid (LocalStaticVersion is kept).
    void Rebuild(Renderer* renderer,
                 const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, bool sameGeometry = false);

    // Per-frame per-caster CPU update. Recomputes instance + bounds, writes only changed
    // entries into this frame's ring region, returns the number re-uploaded (0 on a static
    // scene after warmup). Falls back to a full Rebuild if the caster set changed -- mid-session through the frame's
    // GPU-idle point (R8.1, `idle`: one wait with the frame's reconciles).
    std::uint32_t UpdateForFrame(Renderer* renderer,
                                 const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, GpuIdlePoint& idle);

    // Per-frame upload of the active shadow views' frustum planes into this frame's region.
    // `frustums[i]` may be null (inactive view slot → reject-all sentinel so the cull emits
    // zero for it). `count` is the fixed view-slot count (stable view->slot mapping for the cull).
    // Local-light plan S9e: `local[i]` (null = none) is a spot / point-face slot's light bounds and UE hull, packed
    // beside its 6 planes (render::kLocalView*Slot); a local slot without one is uploaded without them.
    void UpdateViewFrustums(Renderer* renderer, const Frustum* const* frustums, size_t count,
                            const render::LocalViewCull* const* local = nullptr);
    // Plan S9e: UE r.Shadow.RadiusThreshold for the local views' MOVABLE rows -- this frame's camera position and
    // (threshold x LODDistanceFactor)^2, 0 = off. Once per frame from Scene, before the cull records.
    void SetLocalRadiusThreshold(const Math::float3& camPos, float thresholdSq)
    {
        localCamPos_ = camPos;
        localRadiusThresholdSq_ = thresholdSq;
    }
    // One bit per cull view slot (render::kShadowViewCeiling of them, whole uint4s: shadow_cull_cs reads it as
    // uint4 gWindRigid[]).
    using ViewMask = std::array<std::uint32_t, ((render::kShadowViewCeiling + 127u) / 128u) * 4u>;
    // render::g_localShadowWindRange: the local views whose light is past the range this frame -- their wind-only
    // casters are static for them (cached, drawn rigid). Once per frame from Scene, before the cull records.
    void SetLocalWindRigid(const ViewMask& mask) { localWindRigid_ = mask; }
    // Local-light plan S7 x Tessy N4: the local views that DRAW their static rows this frame (a cache miss fills the
    // pool, an uncached view draws them itself; a hit copies them in). The atlas cluster cull skips the rest's static
    // rows -- on a still frame nearly every view hits, and those rows held three quarters of its records.
    void SetLocalStaticDrawn(const ViewMask& mask) { localStaticDrawn_ = mask; }
    // Local-light shadow plan S9: how many cull views this frame actually uses -- VSM's whole prefix
    // (render::kVsmShadowViews) and, past it, up to the last occupied extra spot / point-face slot. The
    // clear and the cull walk only these (each view costs its row of args plus one frustum test per
    // caster); a slot past it is never drawn from. Clamped to [kVsmShadowViews, the rows the last Rebuild made].
    // Plan S9e: BuiltViewCount() -- render::MaxShadowViews() at that Rebuild; a capacity growth rebuilds.
    void SetActiveViewCount(std::uint32_t views);
    std::uint32_t ActiveViewCount() const { return activeViews_; }
    std::uint32_t BuiltViewCount() const { return builtViews_; }

    // Rung 0 / Step 4: record the GPU cull for this frame — a clear dispatch (init the per-
    // (view, mesh-group) indirect args) + a cull dispatch (frustum-test every caster into the
    // visible list + InstanceCounts). Writes the current frame's ring region. Produces the
    // indirect args; NOTHING draws from them yet. Call from a render-graph pass before shadows.
    // pass-flow S7a: this frame's cull decisions and the ABSOLUTE indices of the barrier points
    // they were declared under. Produced by PrepareCullPass (which runs in the AddPass2 builder,
    // serially, before any recording) and handed straight to RecordCull, so the two cannot
    // disagree — which is what the two `Will*` predicates existed to prevent by hand.
    //
    // `giCasterIdx` is the FILTERED caster list, not a re-derivable hint: the declaration walk and
    // the record walk have to skip exactly the same entries, and the only way to guarantee that is
    // for the record to iterate what the declaration produced.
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
        // Local-light plan S6a: the atlas local views' rows are compacted after the cull (localArgs_ / localCounts_)
        // for one ExecuteIndirect per view; `localViews` = how many views from render::kShadowViewCascades.
        bool localCompact = false;
        std::uint32_t localViews = 0;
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
        tc::inl_vector<std::uint16_t, vsm::kMaxMeshGroups> giCasterIdx;
    };
    // NOT const: it commits this frame's cross-frame state — the one-shot validation snapshot and
    // the readback buffer — the way an AddPass2 builder is supposed to, instead of leaving it to
    // the record body where an inner allocation failure could skip a point that was declared.
    CullDecisions PrepareCullPass(RenderGraphPassContext& ctx);
    void RecordCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullDecisions& dec);

    // Occlusion plan S5b: the POST cull (Main_ShadowCullPost, after Main_CsmHzb rebuilt the
    // cascade pyramids from pass A's tiles): the deferred casters against THIS frame's pyramids
    // -> pass-B args + visible list, consumed by Main_CSMPost. Same builder/record contract as
    // the main cull. `stats` = this frame's counters are copied out for the readout.
    struct CullPostDecisions
    {
        bool active = false;
        bool stats = false;
        std::uint32_t base = 0;     // pass-B args/list + deferred -> UAV (already, from the main cull)
        std::uint32_t consume = 0;  // args -> INDIRECT_ARGUMENT, list -> vertex stream, counters -> COPY_SOURCE
        std::uint32_t restore = 0;  // counters -> UAV (their canonical)
    };
    CullPostDecisions PrepareCullPostPass(RenderGraphPassContext& ctx);
    void RecordCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullPostDecisions& dec);

    // ---- S15 (SDSM): the DIRECTIONAL re-cull -------------------------------------------------
    // In SDSM the four directional view slots have no CPU frustum at all -- their boxes are
    // computed by Main_SdsmAnalyze, after the G-buffer. The main cull (which has to stay at the
    // head of the frame, because the camera row feeds the indirect G-buffer) therefore fills rows
    // 0..3 with the Legacy cascade frusta, and this pass OVERWRITES them: the SAME clear and cull
    // shaders, dispatched with `gNumViews = kMaxPartitions` and the SDSM plane buffer at t1, so
    // rows 0..3 are re-seeded and re-filled before anything reads them.
    //
    // No shader edit was needed for this and that is the point: the clear's loop covers
    // [0, gNumViews) rows and the cull's loop [0, gNumViews) views, so a smaller gNumViews IS the
    // sub-range. Legacy and VSM pass the same CB they always did and are byte-identical.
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
    DirectionalCullDecisions PrepareDirectionalCullPass(RenderGraphPassContext& ctx,
                                                        D3D12_CPU_DESCRIPTOR_HANDLE planeSrv,
                                                        std::uint32_t views,
                                                        D3D12_GPU_VIRTUAL_ADDRESS hzbCB,
                                                        bool hzb);
    void RecordDirectionalCull(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                               const DirectionalCullDecisions& dec);
    // Tessy (tessy.sdsm): partition p's surviving meshlets as one DispatchMesh into the bound tile, with the partition's
    // GPU-written view CB -- after RecordIndirectShadowDraws drew the rest of pass A. Nothing when the SDSM cull did not
    // take its clusters this frame.
    void RecordTessySunDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t partition,
                            D3D12_GPU_VIRTUAL_ADDRESS viewCB);
    const char* TessySunVerdict() const { return tessySunVerdict_; }
    // The SDSM twin of PrepareCullPostPass: the deferred casters retested against THIS frame's
    // pyramids. Identical machinery; the only difference is that the matrices come from the
    // GPU-written CB rather than from CascadeHzb's CPU history.
    CullPostDecisions PrepareSdsmCullPostPass(RenderGraphPassContext& ctx, D3D12_GPU_VIRTUAL_ADDRESS hzbCB);
    void RecordSdsmCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                            const CullPostDecisions& dec, D3D12_GPU_VIRTUAL_ADDRESS hzbCB);
    // S15 readout: GPU-instanced casters the GI fold did NOT take this frame. In Legacy they are
    // drawn by Pass_CSM's CPU tail with the cascade's matrix; in SDSM there is no CPU matrix to
    // draw them with, so they cannot cast at all -- and this is the number that says whether that
    // matters on this level. Counted over the object list, cheap (a handful of GI objects).
    std::uint32_t CountCpuTailCasters(const std::vector<std::unique_ptr<RenderableObjectBase>>& objects) const;
    // Decided by PrepareCullPass; the S5b passes' builders read it (builders run serially, in
    // schedule order, so the cull's decision is final by the time they ask).
    bool CascadeHzbCullThisFrame() const { return hzbCullThisFrame_; }

    // ---- Occlusion plan S4: the camera's indirect G-buffer -------------------------------------
    // The registry already holds every shadow caster's record (world, material params per submesh
    // slot since S4, wind) and bounds; the same cull tests them against the CAMERA frustum (slot
    // kMaxShadowViews of the frustum ring) into the camera's own args + visible list, and
    // Main_GBuffer's indirect pass draws one ExecuteIndirect per (group, camera LOD) with the
    // group's material bound by the CPU. An object is ELIGIBLE when every one of its submesh
    // slots has the indirect PSO and the same MaterialData as its group's first object (decided
    // at Rebuild, stamped on the object); the camera prepare drops eligible objects from the CPU
    // buckets on the frames this runs, so nothing draws twice. Per frame the cull also honours
    // the camera occlusion verdict (S3a) and the chunk mask (S1) through per-caster flags, and
    // draws a crossfading caster in BOTH LOD buckets (the CPU path's two draws).
    // Once per frame from Scene, BEFORE PrepareViews: run the indirect G-buffer this frame?
    void SetGBufferIndirect(bool on) { gbufferIndirectFrame_ = on; }
    bool GBufferIndirectThisFrame() const { return gbufferIndirectFrame_; }
    // The registry has eligible objects and the camera rings: what Scene asks before switching on.
    bool GBufferIndirectReady() const;
    std::uint32_t GBufferIndirectEligibleCasters() const { return eligibleCasterCount_; }
    // The Main_GBuffer indirect pass body: the render targets are bound by the caller; one
    // ExecuteIndirect per virtual group in [vgBegin, vgEnd) with camera candidates, the group's
    // PSO/textures/surface params bound here. The pass fans the range out over worker lists.
    // Returns false when nothing could be recorded.
    // S5: `passB` draws the post cull's pair (the bad guesses of the main cull) instead of pass A's.
    bool RecordIndirectGBufferDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                    D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe,
                                    std::uint32_t vgBegin, std::uint32_t vgEnd, bool passB = false);
    std::uint32_t VirtualGroupCount() const { return numVirtualGroups_; }
    // Texture streaming plan A6, the merged path: with raster.bindless the groups whose PSO is the
    // GBUFFER_BINDLESS permutation draw with ONE ExecuteIndirect per PSO from 64-byte commands
    // ({VBV, IBV, CBV(b2), CONSTANT(b0) = LOD, DRAW_INDEXED}). The CPU writes the static part of
    // every command per frame in PSO-sorted order (FillGBufferCommandsForFrame, from PrepareCullPass),
    // and a kernel pairs it with the cull's draw counts (RecordGBufferCommandExpand, after the camera
    // cull for pass A and after the camera post cull for pass B). Groups the merged path cannot take
    // (table PSOs, textureless materials) keep the per-group ExecuteIndirect.
    bool FillGBufferCommandsForFrame(Renderer* renderer);
    void RecordGBufferCommandExpand(Renderer* renderer, ID3D12GraphicsCommandList* cl, bool passB);
    // NO `InvalidateGroupMaterials()` HERE ANY MORE, and do not bring it back. It set a flag that
    // made the next UpdateForFrame run Rebuild -- which clears `megaReady_` with nothing to put it
    // back, dropping the VSM page render onto its per-page loop for the rest of the session. Its
    // one caller (the material hot reload in Scene::Render) now goes through
    // `Scene::RebuildShadowCasters`, which pairs the Rebuild with EnsureMegaBuffer on a GPU-idle
    // upload batch. Anything else that needs the group registry refreshed wants that pair too.

    // ---- Occlusion plan S5: the camera's two-pass HZB occlusion ---------------------------------
    // Mirrors CameraHzbCB (b2 of shadow_cull_cs.hlsl, b1 of cam_cull_post_cs.hlsl).
    struct CameraHzbParams
    {
        // shaders/shared/camera_hzb.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float4x4 = shader_shared::float4x4;
        using int4 = shader_shared::int4;
        using uint = shader_shared::uint;
        using uint2 = shader_shared::uint2;
        CAMERA_HZB_FIELDS
    };
    static_assert(sizeof(CameraHzbParams) == 288, "CameraHzbCB layout");
    // Once per frame from SceneRenderer::DecideFrame, before the graph is built: the matrices,
    // the validity of the previous pyramid and the two pyramids' resources (prev = the previous
    // frame slot's, current = this frame's, rebuilt after pass A by Main_HzbA).
    void SetCameraHzb(const CameraHzbParams& params, ID3D12Resource* prevHzb, D3D12_CPU_DESCRIPTOR_HANDLE prevHzbSrv,
                      ID3D12Resource* curHzb, D3D12_CPU_DESCRIPTOR_HANDLE curHzbSrv);
    // Decided by PrepareCullPass: the main cull deferred against the previous pyramid this frame,
    // so Main_HzbA / Main_CamCullPost / Main_GBufferB run.
    bool CamHzbThisFrame() const { return camHzbThisFrame_; }
    struct CamCullPostDecisions
    {
        bool active = false;
        bool stats = false;
        std::uint32_t base = 0;     // pyramid readable, the pair + deferred list UAV
        std::uint32_t consume = 0;  // args -> INDIRECT_ARGUMENT, list -> vertex stream, counters -> COPY_SOURCE
        std::uint32_t restore = 0;  // counters -> UAV
        // Tessy N5: the camera clusters' post pass runs too (the cluster buffers UAV at base, back at consume).
        bool tessy = false;
        float tessyWind0[4] = {}; // the frame's wind, the clusters' sway pad (filled by the pass builder, as the cull's)
        float tessyWind1[4] = {};
    };
    CamCullPostDecisions PrepareCamCullPostPass(RenderGraphPassContext& ctx);
    void RecordCamCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CamCullPostDecisions& dec);
    // The readout: this frame's deferred (weighted) and pass-B entries of frame N - kFrameCount.
    std::uint32_t CamHzbDeferred() const { return hzbStats_[9]; }
    std::uint32_t CamHzbDrawnB() const { return hzbStats_[10]; }
    render::CascadeHzb& CascadeHzbRef() { return cascadeHzb_; }
    // Once per frame from Scene, after UpdateCascades and UpdateViewFrustums: this frame's
    // cascade light view-projections (forward-Z), whether the knob + mode want the test, and
    // the tile content size the pyramids are built over. Creates the pyramids on first use.
    void SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber,
                            bool wantOn, UINT contentRes);
    // S15: the SDSM twin. Same pyramids, same residency, same PrevValid bookkeeping -- but the
    // matrices are the analyze pass's, not the CPU's. Returns what the analyze has to put in the
    // CascadeHzbCB block it writes, so the two cannot disagree about whether the test is on.
    struct SdsmHzbState
    {
        bool on = false;                 // the pyramids exist and the test should run this frame
        std::uint32_t prevValid[4] = { 0u, 0u, 0u, 0u };
        std::int32_t viewRect[4] = { 0, 0, 0, 0 };
        std::uint32_t hzbSize[2] = { 0u, 0u };
    };
    SdsmHzbState SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber, bool wantOn, UINT contentRes);
    // The counters of frame N - kFrameCount, mapped when its fence has passed: per cascade,
    // casters the main cull deferred and casters pass B drew (the cut = the difference).
    void PollHzbStats(Renderer* renderer);
    void PollTessyAtlasStats(Renderer* renderer); // Tessy N4: the atlas cull's counters, the same way
    // Those counters as last polled: [0] main rows', [1] S7 static rows', [2] the camera's (the cluster view, N5's
    // G-buffer pass A) meshlet records, [3] views (or camera runs) that did not fit, [4] clusters tested, [5] the camera
    // clusters last frame's pyramid hid (N5: deferred to pass B), [6] / [7] the camera runs' triangles / DAG clusters
    // written in pass A (N7d); [8] the SDSM partitions' meshlet records, [9] their runs that did not fit, [10] their
    // clusters tested, [11] their triangles (tessy.sdsm); the row set's cap.
    const std::array<std::uint32_t, 84>& TessyAtlasStats() const { return tessyAtlasStats_; }
    static constexpr std::uint32_t TessyAtlasRowSetCap() { return kTessyAtlasRowSetCap; }
    // The cluster view: on this frame (PrepareCullPass decided it), and its verdict ("on (clusters)", or why not).
    bool TessyViewThisFrame() const { return tessyViewFrame_; }
    const char* TessyViewVerdict() const { return tessyViewVerdict_; }
    // Tessy N5: the camera's G-buffer by clusters this frame, its verdict, and of the merged runs how many have a mesh
    // shader twin (the rest stay classic).
    bool TessyGBufferThisFrame() const { return tessyGbufFrame_; }
    const char* TessyGBufferVerdict() const { return tessyGbufVerdict_; }
    bool TessyCameraDagThisFrame() const { return tessyCamDagFrame_; } // N7d: the camera's runs took the DAG's cut
    // The camera's eye (xyz) and DAG threshold (w: pixels per unit at distance 1 over tessy.lodPixelError), every frame --
    // the cut the VSM clipmap pages take under tessy.vsmCameraCut (the SDSM partitions' under tessy.sunCut).
    const float* TessyDagCamThisFrame() const { return tessyDagCamFrame_; }
    std::uint32_t TessyGBufferRuns() const { return tessyGbufTwins_; }
    std::uint32_t TessyGBufferRunsTotal() const { return static_cast<std::uint32_t>(cmdRuns_.size()); }
    // Draws the camera row's records in colour into the bound scene colour + depth (Main_DebugDraw). `viewCB` = the
    // camera's G-buffer PerView (BuildGBufferViewCB). False when the view is off this frame.
    bool RecordTessyView(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB);
    std::uint32_t HzbDeferred(unsigned c) const { return c < render::CascadeHzb::kCascades ? hzbStats_[c] : 0u; }
    std::uint32_t HzbDrawnB(unsigned c) const { return c < render::CascadeHzb::kCascades ? hzbStats_[render::CascadeHzb::kCascades + c] : 0u; }

    // Step 4 (temporary): once, a few frames after the cull first runs, read back the GPU
    // InstanceCounts and compare per-view totals against a CPU frustum cull of the same
    // snapshot; log PASS/FAIL. Pure CPU + deferred (uses the natural per-frame fence), so no
    // mid-frame stall. Call once per frame (main thread) from Scene::Render.
    void PollValidation(Renderer* renderer);

    // Step 6: true when the indirect shadow draw path can run (PSO + buffers + group meshes
    // ready, casters present). The shadow passes gate the ExecuteIndirect path on this.
    bool IndirectDrawReady() const;

    // Step 6: record the indirect depth-only shadow draws for ONE shadow view slot into the
    // currently-bound depth target (the caller set the viewport via Bind*ShadowTarget). Binds
    // the indirect PSO + instance SRV (t0) + visible-list per-instance vertex stream (slot 1) +
    // b1 viewCB, then one ExecuteIndirect per mesh-group (empty groups draw 0 instances).
    // `viewSlot` indexes the args/frustum layout (cascade i | 4+spot | 12+point-face). Returns
    // false (drew nothing) if not ready. Thread-safe for the parallel per-view shadow CLs.
    // S5b: `passB` draws the post cull's args/list (cascade rows only) instead of the main cull's.
    // S15 needs no parameter here: an SDSM partition IS a view slot (its atlas tile and its args
    // row carry the same index a cascade's do), and its projection arrives as `viewCB` like any
    // other -- from a GPU-written block rather than a CPU upload, which this function cannot tell
    // apart and does not need to.
    // Local-light plan S7: `staticRows` draws a local view's STATIC casters (the cull's split rows, LocalSplitFrame());
    // the default rows then hold only the movable ones. Off a split frame the default rows hold everything.
    // Plan S4: `linearDepth` binds the atlas PSO's linear-depth twin (Material::LinearDepthVariant) -- a spot or point-face
    // view whose viewCB BuildSpotShadowViewCB / BuildPointShadowViewCB built for it.
    bool RecordIndirectShadowDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                   std::uint32_t viewSlot, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                   bool passB = false, bool staticRows = false, bool linearDepth = false);
    // S7: this frame the cull put the local views' static casters into their own rows (decided by PrepareCullPass on
    // the main thread: the cache on, S6a's compaction on, not the validation-readback frame).
    bool LocalSplitFrame() const { return localSplitFrame_; }
    // S7: bumped whenever the static caster set changes (a rebuild, a caster changing side) -- the cache's staleness key.
    std::uint32_t LocalStaticVersion() const { return localStaticVersion_; }
    // Local-light plan S7, the direct read: the casters movable for EVERY local light this frame -- IsDynamicCaster, moved
    // within kFrameCount + 1 frames, GI (the wind-only ones are static for the lights past render::g_localShadowWindRange,
    // the only lights read directly). Once per frame from Scene, after UpdateForFrame. LocalMovableTouches: one of them
    // reaches into the sphere (its box against it, UE AffectsBounds) -- the light needs its movable pass. GI instances
    // have no CPU bounds, so any GI caster answers yes.
    void CollectLocalMovables();
    bool LocalMovableTouches(const Math::float3& centre, float radius) const;

    // Drop CPU-side state on level unload; RETAINS the GPU buffers + SRVs (the LightManager
    // lesson: a pass may reference an SRV while frames are in flight). Next Rebuild reuses them.
    void Reset();

    std::uint32_t CasterCount() const { return count_; }
    // The caster count actually populated in the unified buffers + visited by the cull THIS frame:
    // count_ (static + GI) when GI folding is active, else staticCount_ (GI region left stale). The
    // VSM per-page cull must use this so it never tests the un-scattered GI bounds when GI is off.
    std::uint32_t ActiveCasterCount() const { return IsGiIndirectActive() ? count_ : staticCount_; }

    // GI→VSM (Step 4): is the GI folding path active THIS frame — the runtime flag is on, there are
    // folded GI casters, and the scatter PSO is ready? When true, RecordCull scatters + culls all
    // count_ casters (GI included); when false it culls only the static Nstatic (GI stays dormant).
    bool IsGiIndirectActive() const;
    // True when `obj` is a GI object folded into the indirect path AND that path is active this frame
    // (IsGiIndirectActive). The Legacy shadow passes skip such objects in their CPU RenderShadow tail
    // (the indirect path draws them); everything else — flag off, over-cap, PSO failure — keeps the tail.
    bool IsGiFoldedActive(const RenderableObjectBase* obj) const;
    // Casters re-uploaded by the last UpdateForFrame (movers this frame + recent movers still
    // propagating across ring regions). >0 means shadow content changed -> VSM must re-render even
    // if the camera is still (drives SceneRenderer's skip-when-still gate).
    std::uint32_t MoverCount() const { return lastMoverCount_; }
    // W5: true when any caster carries windStrength > 0. Such a caster animates purely in the VERTEX
    // shader — its transform never changes, so MoverCount() stays 0 and every "nothing moved, reuse
    // last frame" gate (the VSM still-frame skip, the VSM per-page cache) would freeze its shadow
    // while the gbuffer tree keeps swaying. Those gates must consult this too.
    bool HasWindCasters() const { return hasWindCasters_; }
    // How far and how fast a swaying caster's vertex can stand off / move from its rest pose under this wind: wind.hlsli
    // WindOffset's terms at their maxima (the bend, the leaf streaming, the flutter, the grove's +25 % amplitude and -20 %
    // stiffness; the gust at the top of its envelope and its own drift), over every swaying caster (Rebuild), times 1.5 for
    // the arc's re-normalisation. Metres and metres a second; 0 without one. vsm.windSliceTexels reads them.
    float WindOffsetBound(float swayAmp, float gustMax) const { return 1.5f * windOffsetK_ * swayAmp * gustMax; }
    float WindSpeedBound(float swayAmp, float swayFreq, float gustMax, float gustRate) const
    {
        return 1.5f * windSpeedK_ * swayAmp * gustMax * swayFreq + WindOffsetBound(swayAmp, 1.0f) * gustRate;
    }
    // A GPU-idle editor rebuild can replace masked-material SRVs without moving any caster.
    // Preserve that content-change signal through the next UpdateForFrame so VSM does not keep
    // cached pages rendered with the old alpha mask.
    void ForceContentRefreshNextFrame() { forceContentRefresh_ = true; }
    std::uint32_t ViewFrustumCount() const { return viewFrustumCount_; }
    std::uint32_t MeshGroupCount() const { return numMeshGroups_; }

    // The shadow LOD curve the current caster tables were built with. Scene compares both values to
    // the live globals each frame and triggers a GPU-idle rebuild on a change.
    int BuiltShadowLod() const { return builtShadowLod_; }
    int BuiltShadowLodTierStride() const { return builtShadowLodTierStride_; }
    // Part of the same snapshot: it changes the per-view LOD table, so a change needs the same
    // GPU-idle rebuild. Without this the toggle is inert at runtime and reads as a no-op knob.
    bool BuiltShadowLodBiasNearTier() const { return builtShadowLodBiasNearTier_; }
    // So is this: the clipmap's tier curve means metres (tier 0 holds receivers within 4 m), and what a level holds is its number less the resolution's bias.
    int BuiltClipmapTierShift() const { return builtClipmapTierShift_; }
    static int ClipmapTierShift();
    // Chunked-terrain LOD: per-group ABSOLUTE LOD override (-1 = none), refreshed EVERY FRAME in
    // UpdateForFrame from each chunked object's ChunkCameraLods() — the camera tier per chunk. No
    // rebuild involved: the mega buffer holds every LOD and gGroupLodMega carries every (group,lod)
    // range, so matching the caster to the drawn LOD is per-frame CB data. Consumed by the VSM
    // setup pass (as an SRV, region `frameIndex` — it is rewritten every frame); the Legacy
    // per-view loop reads the object array directly (RenderableObject::RenderShadow).
    D3D12_CPU_DESCRIPTOR_HANDLE GroupLodOverrideSrv(UINT frameIndex) const;
    // Groups [0, StaticGroupCount()) are static submesh groups (biased to BuiltShadowLod()); groups
    // at/after it are GI whole-buffer groups (always LOD0). The per-group fallback binds accordingly.
    std::uint32_t StaticGroupCount() const { return numStaticGroups_; }

    // SRVs for ring region `frameIndex` (0..kFrameCount-1); {0} if not built. For the future
    // cull compute (Step 4) / indirect VS (Step 5); unused in Steps 1-2.
    D3D12_CPU_DESCRIPTOR_HANDLE InstanceSrv(UINT frameIndex) const;
    D3D12_CPU_DESCRIPTOR_HANDLE BoundsSrv(UINT frameIndex) const;
    D3D12_CPU_DESCRIPTOR_HANDLE ViewFrustumSrv(UINT frameIndex) const;
    // Per-caster mesh-group id SRV (static, region 0). Used by the VSM per-page cull to bucket each
    // visible caster into its mesh-group's draw slice. {0} until Rebuild.
    D3D12_CPU_DESCRIPTOR_HANDLE CasterGroupSrv() const;
    // Per-caster dynamic flag SRV (static, region 0; 1 = animating). The VSM page-cache marks a page
    // dirty when a dynamic caster overlaps it. {0} until Rebuild.
    // Per FRAME now: the dynamic bit is republished each frame so a caster that MOVED this frame
    // reads as dynamic, which is what lets the page cache dirty only ITS pages (Step 4 of
    // docs/vsm_page_caching_plan.md) instead of forcing the whole pool.
    D3D12_CPU_DESCRIPTOR_HANDLE CasterMetaSrv(UINT frameIndex) const;
    // The meta word's layout (vsm_addressing.hlsli VSM_CASTER_META_*): bit 0 = dynamic, bit 1 = the object sways in the
    // wind (its pages are the only ones the wind dirties), bits 2.. = the object's slot count, on its first slot only.
    static constexpr std::uint32_t kCasterMetaDynamic = 1u;
    static constexpr std::uint32_t kCasterMetaWind = 2u;
    static constexpr std::uint32_t kCasterMetaSlotShift = 2u;
    // Per-group {visible-list base, index count, start index, 0}. The VSM scatter cull reads .x as
    // the group's global base inside every page's visible-list slice.
    D3D12_CPU_DESCRIPTOR_HANDLE PerGroupSrv() const;

    // GI→VSM (Step 2): SRVs onto the DEFAULT-heap "unified" instance/bounds buffers for ring region
    // `frameIndex`. RecordCull copies the upload ring's region into these each frame (a compute
    // shader will also scatter GI casters into them in Step 4), so the cull reads UnifiedBoundsSrv
    // and the indirect VS reads UnifiedInstanceSrv at t0. {0} until Rebuild allocates them.
    D3D12_CPU_DESCRIPTOR_HANDLE UnifiedInstanceSrv(UINT frameIndex) const;
    D3D12_CPU_DESCRIPTOR_HANDLE UnifiedBoundsSrv(UINT frameIndex) const;
    // GI→VSM (Step 4): UAVs onto the same unified buffers for the GI-scatter compute write.
    D3D12_CPU_DESCRIPTOR_HANDLE UnifiedInstanceUav(UINT frameIndex) const;
    D3D12_CPU_DESCRIPTOR_HANDLE UnifiedBoundsUav(UINT frameIndex) const;
    // The instance/bounds SRV a reader should bind: the unified copy when built (Step 2), else the
    // upload ring (fallback if allocation failed). Both back a verbatim per-caster stream, so
    // callers are agnostic to which one is used.
    D3D12_CPU_DESCRIPTOR_HANDLE InstanceReadSrv(UINT frameIndex) const;
    D3D12_CPU_DESCRIPTOR_HANDLE BoundsReadSrv(UINT frameIndex) const;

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

    // The depth-only indirect shadow PSO (Step 5); the ExecuteIndirect draws bind it in Step 6.
    // Null until the shader resources are created (first RecordCull). C2: when the caster set
    // contains masked (alphaMode=MASK) groups, this returns the SHADOW_MASKED variant instead —
    // one PSO for the whole set (opaque groups early-out in the PS), so the single-ExecuteIndirect
    // structure of both consumers (per-view CSM + VSM per-page) is preserved.
    Material* IndirectShadowMaterial() const; // defined in the .cpp (needs Material's definition)

    // S15: the gate the mode's passes ask. SDSM draws with the LEGACY atlas PSOs.
    bool SdsmDrawReady() const;

    // Same selection rule, but the VSM_PAGE permutations: ONE ExecuteIndirect over every pool page
    // instead of the per-page CPU loop. Null when those PSOs failed to build, which is the signal
    // for VirtualShadowMap::RecordPageRender to stay on the loop. Never used by the Legacy path.
    Material* IndirectShadowPageMaterial() const;
    // Tessy N3: the VSM_TESSY twin of the page PSO above (the same masked/opaque choice) -- the surviving clusters of
    // tessy_vsm_cull_cs, DrawInstanced(128 * 3, N) with no input assembler. Built at Init with the others whatever
    // tessy.vsm says, so switching it on never waits for a compile (plan 4.7). Null when it failed: the page render
    // then stays classic.
    Material* IndirectShadowTessyMaterial() const;
    // Tessy N6: its MESH SHADER twin (MSMain of the same permutation: each cluster's vertices once, DispatchMesh).
    // Null without a mesh shader tier or when it failed: `tessy.raster` 1 then draws through the VS path above.
    Material* IndirectShadowTessyMeshMaterial() const;

    // Same shader as IndirectShadowMaterial but with the VSM POOL's DSV format (D32_FLOAT — the
    // pool is 32-bit so the receiver-plane bias can run with a ~zero constant; the Legacy atlases
    // stay D16). Used ONLY by the VSM per-page LOOP fallback, which draws into the pool with the
    // non-VSM_PAGE shader — one PSO cannot serve two depth formats.
    Material* IndirectShadowPoolMaterial() const;

    // Barrier plan step 4/5: create the cull + indirect-draw PSOs once per frame BEFORE the
    // graph runs. RecordCull used to do this itself, which meant PrepareCullPass ran while
    // giScatterMat_ still did not exist: IsGiIndirectActive() read false, the GI buffers went
    // unregistered, and then the body created the material and transitioned them anyway.
    // The comparator caught exactly that as two MISSING lines.
    void EnsureShaderResources(Renderer* renderer);

    // C2: masked-shadow bindings for the indirect draw call sites. When active, srvTable[0] must
    // carry {instances, casterGroup, groupMask} and srvTable[3] the masked albedo table.
    static constexpr std::uint32_t kMaxMaskedGroups = 16; // matches gMaskAlbedo[16] in shadow_indirect_csm.hlsl
    bool MaskedShadowsActive() const;
    // A6: the masked PSOs are GBUFFER_BINDLESS permutations: GroupMask.x is the albedo's slot in the
    // shared heap (rewritten into region f every frame, RefreshGroupMaskForFrame), there is no
    // albedo table and no 16-group cap. Call sites stage srvTable[3] only when this is false.
    bool MaskedShadowsBindless() const;
    void RefreshGroupMaskForFrame(Renderer* renderer);
    D3D12_CPU_DESCRIPTOR_HANDLE GroupMaskSrv() const { return groupMask_.Srv(groupMaskRegion_); }
    const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kMaxMaskedGroups>& MaskedAlbedoSrvs() const { return maskedAlbedoSrvs_; }
    std::uint32_t MaskedAlbedoCount() const { return maskedAlbedoCount_; }

    // Rung 2 / Step 22: mesh-group id -> Mesh* (VB/IB for the per-page indirect draws, reusing this
    // frame's per-view cull output). Empty until Rebuild.
    const std::vector<const Mesh*>& GroupMeshes() const { return groupMesh_; }

    // Rung 2 mega-buffer (VSM per-page draws): all caster mesh groups concatenated into ONE VB + ONE
    // IB, so the per-page render binds geometry ONCE and issues a single ExecuteIndirect(maxCount=
    // groups) per page instead of a bind + draw per (page, mesh-group) — ~4x fewer CPU calls, same
    // frame, no latency. Ready only when every group shares a vertex stride + R32 index format (the
    // common MeshManager/PNTUV case); otherwise the VSM path falls back to per-group binding. The
    // per-group offsets are in vertices / indices (added into the draw args by the setup shader).
    void EnsureMegaBuffer(Renderer* renderer, ID3D12GraphicsCommandList* cl); // one-time build on `cl`
    bool MegaReady() const { return megaReady_; }
    // True once after UpdateForFrame rebuilt a changed caster set mid-session (an editor setEnabled / spawn): that
    // Rebuild drops the mega buffers, and only an upload batch on the idle GPU (Scene) can make them again.
    bool TakeMegaRebuildRequest()
    {
        const bool wanted = megaRebuildRequest_ && megaWanted_ && !megaBuilt_;
        megaRebuildRequest_ = false;
        return wanted;
    }
    ID3D12Resource* MegaVertexBuffer() const { return megaVB_.Get(); }
    ID3D12Resource* MegaIndexBuffer() const { return megaIB_.Get(); }
    UINT MegaVertexBytes() const { return megaVBBytes_; }
    UINT MegaIndexBytes() const { return megaIBBytes_; }
    UINT MegaStride() const { return megaStride_; }
    DXGI_FORMAT MegaIndexFormat() const { return megaIndexFormat_; }
    std::uint32_t GroupBaseVertex(std::uint32_t g) const { return g < baseVertex_.size() ? baseVertex_[g] : 0u; }
    std::uint32_t GroupStartIndex(std::uint32_t g) const { return g < startIndex_.size() ? startIndex_[g] : 0u; }
    // Per-view LOD for the VSM setup CB (44 views, fixed) — see viewLod_.
    const std::vector<std::uint32_t>& ViewLod() const { return viewLod_; }
    // Per-(group,lod) mega ranges as an SRV (static, region 0). A CB array would cap the group
    // count at the CB's compile-time size; this is sized by numMeshGroups_ (see groupLodMega_).
    D3D12_CPU_DESCRIPTOR_HANDLE GroupLodMegaSrv() const;
    // Shadow LOD to bind a mesh's own index buffer at, for the per-page/per-view geometry FALLBACK
    // (mega off) and the Legacy per-view path. `cullView` indexes the cull-view layout; clamp per mesh
    // at the call site via Mesh::ClampExplicitLod. Returns 0 if out of range.
    std::uint32_t ViewLodAt(std::uint32_t cullView) const { return cullView < viewLod_.size() ? viewLod_[cullView] : 0u; }
    // S3.6: per VIRTUAL group (group * kMaxShadowLods + receiverLod). Per-frame: the .x base moves
    // as instances migrate between LODs. {base, indexCount, lodRelStartIndex, casterCount}.
    D3D12_CPU_DESCRIPTOR_HANDLE PerGroupVgSrv(UINT frameIndex) const;

    // ---- Tessy N2 (docs/tessy_plan.md): the cluster tables ---------------------------------------
    // Built by every Rebuild beside the mega layout (a cluster's index range is mega-absolute) and put on
    // the GPU by EnsureMegaBuffer, WHATEVER the tessy.* knobs say: a switch allocates nothing and waits
    // for nothing (plan 4.7). A group whose mesh has no clusters (a v3 .mesh.bin) gets an empty range
    // and stays on the classic path in the same frame (plan 4.8). Mirrors tessy_common.hlsli.
    struct TessyCluster
    {
        // shaders/shared/tessy_cluster.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float3 = shader_shared::float3;
        using uint = shader_shared::uint;
        using uint3 = shader_shared::uint3;
        TESSY_CLUSTER_FIELDS
    };
    static_assert(sizeof(TessyCluster) == 64, "TessyCluster layout");
    // N6: one meshlet -- {its unique vertices in TessyClusterVerts (mesh-local), how many (<= Mesh::kMeshletMaxVerts, 64),
    // its triangles in TessyClusterTris (one uint each: three 8-bit places in that vertex list), how many}.
    struct TessyMeshlet { std::uint32_t vertOffset, vertCount, triOffset, triCount; };
    // N7: Mesh::ClusterLod's layout (this header only forward-declares Mesh) -- tessy_vsm_cull_cs.hlsl's ClusterLod.
    struct TessyClusterLod
    {
        // shaders/shared/tessy_cluster_lod.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float4 = shader_shared::float4;
        using uint = shader_shared::uint;
        TESSY_CLUSTER_LOD_FIELDS
    };
    static_assert(sizeof(TessyClusterLod) == 48, "TessyClusterLod layout");
    // The tables, the mega buffers they index and their SRVs exist (a level with clusters, mega ready).
    bool TessyReady() const { return tessyReady_ && megaReady_; }
    D3D12_CPU_DESCRIPTOR_HANDLE TessyClusterSrv() const { return TessySrv(0); }      // StructuredBuffer<TessyCluster>
    D3D12_CPU_DESCRIPTOR_HANDLE TessyVgSrv() const { return TessySrv(1); }           // StructuredBuffer<uint2> per virtual group
    D3D12_CPU_DESCRIPTOR_HANDLE MegaVertexRawSrv() const { return TessySrv(2); }     // ByteAddressBuffer
    D3D12_CPU_DESCRIPTOR_HANDLE MegaIndexSrv() const { return TessySrv(3); }         // StructuredBuffer<uint>
    D3D12_CPU_DESCRIPTOR_HANDLE TessyClusterVertsSrv() const { return TessySrv(4); } // StructuredBuffer<uint> (N6)
    D3D12_CPU_DESCRIPTOR_HANDLE TessyClusterTrisSrv() const { return TessySrv(5); }  // StructuredBuffer<uint> (N6)
    D3D12_CPU_DESCRIPTOR_HANDLE TessyMeshletSrv() const { return TessySrv(6); }      // StructuredBuffer<uint4> (N6)
    // N7: the cluster DAG. Per cluster of the table (zero for a discrete LOD's) its Mesh::ClusterLod; per mesh group
    // {first DAG cluster, count, first level, levels} (count 0: no DAG); per level {first cluster, count, min lodError,
    // max parentError} (the errors as float bits) -- the clusters of a level are contiguous and the levels in order.
    D3D12_CPU_DESCRIPTOR_HANDLE TessyClusterLodSrv() const { return TessySrv(7); }   // StructuredBuffer<ClusterLod>
    D3D12_CPU_DESCRIPTOR_HANDLE TessyDagGroupSrv() const { return TessySrv(8); }     // StructuredBuffer<uint4> per mesh group
    D3D12_CPU_DESCRIPTOR_HANDLE TessyDagLevelSrv() const { return TessySrv(9); }     // StructuredBuffer<uint4>
    D3D12_CPU_DESCRIPTOR_HANDLE TessyDagSphereSrv() const { return TessySrv(10); }   // StructuredBuffer<float4> per mesh group
    std::uint32_t TessyDagGroups() const { return tessyDagGroups_; }
    std::uint32_t TessyDagClusters() const { return tessyDagClusters_; }
    std::uint32_t TessyClusterCount() const { return static_cast<std::uint32_t>(tessyClusterCpu_.size()); }
    // Static caster groups drawn through clusters / all static caster groups (the "who is on which path" counter).
    std::uint32_t TessyGroupsWithClusters() const { return tessyGroupsWith_; }
    std::uint32_t TessyGroupsTotal() const { return tessyGroupsTotal_; }
    std::uint64_t TessyBytes() const { return tessyBytes_; }

private:
    // The unified instance buffer's read (and resting) state: the shadow / G-buffer vertex shaders and the culls read it, and
    // the indirect G-buffer's pixel shader its material values (gbuffer_indirect.hlsl, 2026-10-23). A member since R8.3: the
    // cull (ShadowGpuData_Cull.cpp) and the rebuild (ShadowGpuData.cpp) both read it.
    static constexpr D3D12_RESOURCE_STATES kInstancesReadState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    // One upload-heap structured buffer of kFrameCount regions x `capacity` elements of
    // `stride` bytes, persistently mapped, with one SRV per region. The shared boilerplate
    // behind all three logical buffers above.
    struct Ring
    {
        GpuResource                                   buffer; // step 6b: self-unregistering
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>  srvHeap;
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::kFrameCount> srvHandles{};
        std::uint8_t* mapped = nullptr; // persistent map, region f at mapped + f*capacity*stride
        size_t        capacity = 0;     // elements per region
        UINT          stride = 0;

        bool Valid() const { return mapped != nullptr; }
        std::uint8_t* Region(UINT f) const;              // base of region f, or null
        D3D12_CPU_DESCRIPTOR_HANDLE Srv(UINT f) const;
    };

    // Ensure `ring` holds >= `elements` per region of `stride` bytes; (re)allocate + rebuild
    // its per-region SRVs on growth. Returns false on allocation failure.
    static bool EnsureRing(Renderer* renderer, Ring& ring, size_t elements, UINT stride,
                           const wchar_t* name);
    static void ReleaseRing(Renderer* renderer, Ring& ring);

    // A DEFAULT-heap UAV buffer of kFrameCount regions of `regionBytes` each (the GPU cull
    // writes these, so they are GPU-local + UAV, not CPU-mapped like Ring). No descriptors
    // here — the cull (Step 4) creates the UAVs, ExecuteIndirect (Step 6) reads by address.
    struct UavRing
    {
        GpuResource buffer; // step 6b: self-unregistering
        size_t regionBytes = 0; // bytes per region; region f base offset = f * regionBytes

        bool Valid() const { return static_cast<bool>(buffer); } // GpuResource: explicit operator bool
    };

    // Ensure `ring` holds >= `regionBytes` per region; (re)allocate on growth. Registers the
    // resource state (COMMON) with the tracker. Returns false on allocation failure.
    // `canonical` = the state the FRAME LEAVES this buffer in (barrier plan step 6b). It differs
    // per buffer even though one helper creates them all, so the caller states it.
    static bool EnsureUavRing(Renderer* renderer, UavRing& ring, size_t regionBytes,
                              D3D12_RESOURCE_STATES canonical,
                              const wchar_t* name);
    static void ReleaseUavRing(Renderer* renderer, UavRing& ring);

    static bool IsCaster(const RenderableObjectBase* obj);
    // GI→VSM (Step 3): a GPU-instanced caster eligible to be folded into the caster set (casts
    // shadow, has a valid per-instance transform SRV + count + mesh). Distinct from IsCaster,
    // which excludes GPU-instanced casters.
    static bool IsGiFoldable(const RenderableObjectBase* obj);
    static void FillInstance(const RenderableObjectBase* obj, render::InstancePerObject& out);
    // S4: the record of caster slot `ordinal` (a submesh) with THAT submesh's material slot params
    // (GBufferRenderable::FillInstanceDataForSlot); other objects fall back to FillInstance.
    static void FillInstanceSlot(const RenderableObjectBase* obj, size_t ordinal, render::InstancePerObject& out);
    // The material slot a mesh's submesh `ordinal` draws with, clamped to the object's slot count
    // (the CPU per-submesh loop's rule).
    static std::uint32_t MaterialSlotOf(const Mesh* mesh, size_t ordinal, size_t slotCount);
    // The caster's world AABB, verbatim — deliberately NOT padded for the wind sway (see the
    // definition for the rationale and the measured cost of padding).
    static void FillBounds(const RenderableObjectBase* obj, render::CasterBounds& out);

public:
    // Per-caster shadow LOD (the caster==receiver contract, per INSTANCE): refresh casterLod_ (one
    // entry per caster slot; the VSM scatter buckets instances by it) and groupLodOverride_ (chunk
    // EXACT, brute-fallback only) from the camera. Scene calls it every frame AFTER PrepareViews
    // (whose SelectLods picked the receiver tiers) — earlier and the caster would lag the receiver
    // by one frame at every LOD transition. Takes the renderer because it UPLOADS: the tables land
    // in this frame's ring regions, and Scene calls this after UpdateForFrame, so there is no later
    // per-frame hook to defer to.
    // S3.6: per-frame virtual-group bucketing + visible-list bases (see the .cpp).
    void RefreshVirtualGroups(Renderer* renderer);
    // S4: `cameraOcclusionValid` = Scene::ApplyOcclusion ran this frame, so each object's
    // CameraOccluded() is this frame's verdict (false = the history is off; the flag is stale).
    // `frameNumber` = the stamp the camera prepare put on the objects its frustum kept.
    void RefreshCasterLods(Renderer* renderer,
                           const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
                           const Math::float3& cameraPos, bool cameraOcclusionValid,
                           std::uint64_t frameNumber);
    // TRUE exactly once after a frame in which any caster's LOD changed (receiver LOD moved, or
    // a chunk crossed a tier). The page cache must flush then: a cached page holds geometry at
    // the OLD LOD, and the scatter will bucket the caster into a different virtual group, so
    // the cached content and the new args disagree. Consumed by ComputePageRenderDecisions.
    // Camera position captured by RefreshCasterLods this frame — the VSM wind falloff's
    // origin (gWindFade). Lives here because this class already receives the camera each
    // frame and VirtualShadowMap does not.
    const DirectX::XMFLOAT3& LastCameraPos() const { return lastCameraPos_; }

    bool ConsumeCasterLodsChanged()
    {
        const bool c = casterLodsChanged_;
        casterLodsChanged_ = false;
        return c;
    }
    // Per-frame SRV of the per-caster LOD table (vsm_page_scatter_cs t5).
    D3D12_CPU_DESCRIPTOR_HANDLE CasterLodSrv(UINT frameIndex) const;

private:
    // Copy casterLod_ + groupLodOverride_ into this frame's ring regions (growing as needed).
    void UploadCasterLods(Renderer* renderer);


    void RebuildCullDescriptors(Renderer* renderer);        // per-region UAVs for args/visible/counts
    void RebuildUnifiedDescriptors(Renderer* renderer);     // per-region SRVs for the unified instance/bounds buffers
    void EnsureReadback(Renderer* renderer, size_t bytes);  // validation readback buffer (READBACK heap)

    Ring instances_;     // per-caster InstancePerObject
    Ring bounds_;        // per-caster CasterBounds
    Ring viewFrustums_;  // per-view ShadowViewFrustum
    Ring viewDag_;       // Tessy N7e: per view {eye, texels per unit at distance 1 / tessy.lodShadowTexels} (0 = no DAG cut)
    Ring viewRect_;      // Tessy: per view TessyViewRectGpu (tessy_atlas_cull_cs ViewRects: tessy.clusterCull on the lamps)
    Ring casterGroup_;   // per-caster mesh-group id (uint); static, region 0 only
    Ring casterMeta_;    // per-caster meta (uint: bit0=dynamic, bits1+=object slot count on its FIRST slot); static, region 0 only
    Ring perGroup_;      // per-group {base, indexCount, startIndex, 0} (uint4); static, region 0 only
    // S3.6: the caster==receiver LOD contract for the Legacy/Rung-0 path. A caster's LOD comes from
    // its RECEIVER (casterLod_), exactly as UE takes it from CurrentView.PrimitivesLODMask, so it is
    // the SAME for every shadow view — which is why the bucketing is done once on the CPU here
    // rather than per view in a scatter (VSM needs the latter only because it kept a per-level floor).
    Ring perGroupVg_;                        // per virtual group, PER FRAME
    std::uint32_t numVirtualGroups_ = 0;     // numMeshGroups_ * render::kMaxShadowLods
    std::vector<std::uint32_t> casterGroupCpu_; // caster -> REAL group id (Rebuild's mapping, kept)
    std::vector<std::uint32_t> vgCasterCount_;  // per virtual group, this frame (0 => skip the draw)
                         // static, region 0. Seeds the cull-clear args with each view's LOD (Legacy + Rung0).

    UavRing indirectArgs_;   // per (view, mesh-group) D3D12_DRAW_INDEXED_ARGUMENTS
    UavRing visibleList_;    // per (view, mesh-group) visible caster ids (uint32)
    UavRing indirectCounts_; // per view draw count (uint32)
    // Local-light plan S6a: per atlas local view (slot - kShadowViewCascades) its non-empty records, pointed at the
    // mega VB/IB, and their count (both rest INDIRECT_ARGUMENT). Decided per frame by PrepareCullPass (main thread).
    UavRing localArgs_;
    UavRing localCounts_;
    std::shared_ptr<Material> localCompactMat_;   // shadow_args_compact_cs.hlsl
    bool localCompactFrame_ = false;
    std::uint32_t localCompactViews_ = 0;
    void RecordLocalArgsCompact(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t views, bool staticRows);
    // Local-light plan S7: on a split frame the cull writes a local view's STATIC casters here (row = slot -
    // kShadowViewCascades, the same layout as the main pair), compacted like the main rows into localStatic*.
    UavRing staticArgs_;
    UavRing staticVisibleList_;
    UavRing localStaticArgs_;
    UavRing localStaticCounts_;
    bool localSplitFrame_ = false;
    // ---- Tessy N4 (docs/tessy_plan.md): the atlas views' clusters ----
    // Fixed sizes, one region a frame (the ring's rule), created with the cluster tables (UploadTessyTables_): the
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
    static constexpr std::uint32_t kTessyCameraRowSet = 2u;
    static constexpr std::uint32_t kTessySunRowSet = 3u;
    // A partition's virtual groups are shared out over this many 256-thread groups (vg % split), each with its own run and
    // its own DispatchMesh: one 1024-thread group a partition left the GPU nearly idle -- 0.05 ms of cull on the grove for
    // 6 k tests, as much as the clusters saved the draw.
    static constexpr std::uint32_t kTessySunSplit = 16u;
    // (a partition is a cascade tile: render::sdsm::kMaxPartitions == CascadeHzb::kCascades)
    static_assert(render::CascadeHzb::kCascades * kTessySunSplit <= render::kShadowViewCeiling, "the SDSM runs fit the row set");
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
    GpuResource tessyAtlasVisible_;
    GpuResource tessyAtlasInfo_;
    GpuResource tessyAtlasArgs_;
    GpuResource tessyAtlasCounter_;
    // per frame: 4 UAVs, 2 SRVs, N5's deferred UAV + SRV, the SDSM counters' UAV (the clear's range)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyAtlasHeap_;
    static constexpr UINT kTessyAtlasDescriptorsPerFrame = 9u;
    UINT tessyAtlasIncr_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE TessyAtlasDescriptor(UINT frame, UINT slot) const;
    std::shared_ptr<Material> tessyAtlasCullMat_;       // tessy_atlas_cull_cs.hlsl
    std::shared_ptr<Material> tessyCameraCullMat_;      // ...TESSY_CULL_THREADS=1024: the camera row (N5, the cluster view)
    std::shared_ptr<Material> tessyCameraPostMat_;      // tessy_camera_post_cs.hlsl: N5's pass B retest
    // N5: the clusters the camera row's cull deferred (last frame's pyramid hid them), {caster, cluster, camId, base
    // vertex} or dead; one region a frame. Main_ShadowCull writes it (UAV), Main_CamCullPost reads it (NON_PIXEL).
    static constexpr std::uint32_t kTessyCamDeferCap = 65536u;
    GpuResource tessyCamDeferred_;
    bool tessyCamHzbFrame_ = false;                     // PrepareCullPass's decision: Main_CamCullPost / GBufferB read it
    bool tessyCamDagFrame_ = false;                     // N7d: PrepareCullPass's decision (the readouts, the sun's cut)
    float tessyDagCamFrame_[4] = {};                    // ...and its camera + threshold (CullDecisions::tessyDagCam)
    bool tessyCamDagLogged_ = false;                    // ...as last logged (an event on each change)
    bool tessyAtlasDagLogged_ = false;                  // N7e: the atlases' DAG cut as last logged
    std::shared_ptr<Material> tessyAtlasMeshMat_;       // shadow_indirect_csm.hlsl TESSY_ATLAS_MS (+ linear twins)
    std::shared_ptr<Material> tessyAtlasMeshMaskedMat_;
    std::shared_ptr<Material> tessyViewMat_;            // ...TESSY_VIEW: the cluster view's colour draw (Main_DebugDraw)
    std::shared_ptr<Material> tessyViewMaskedMat_;
    bool tessyAtlasFrame_ = false;                      // PrepareCullPass's decision, read by the draws (workers)
    bool tessyViewFrame_ = false;                       // ...and the cluster view's, read by Main_DebugDraw
    std::uint32_t tessyViewMode_ = 0;                   // tessy::g_debugView as this frame took it (1 clusters, 2 meshlets)
    const char* tessyAtlasLogged_ = nullptr;            // the verdict last logged (an event per change)
    bool tessySunFrame_ = false;                        // PrepareDirectionalCullPass's decision, read by Main_SdsmShadow
    bool tessyCountersCleared_ = false;                 // PrepareCullPass's: the main cull zeroes the whole counter region
    const char* tessySunVerdict_ = "off";               // tessy.sdsm's verdict (Developer Controls, get_readouts)
    const char* tessySunLogged_ = nullptr;
    const char* tessyViewLogged_ = nullptr;
    const char* tessyViewVerdict_ = "off";              // the cluster view's verdict, for Developer Controls
    std::uint64_t tessyAtlasTableFrame_ = ~0ull;        // the draw table, staged once a frame (drawTablesMutex_)
    D3D12_GPU_DESCRIPTOR_HANDLE tessyAtlasTable_{};
    D3D12_GPU_DESCRIPTOR_HANDLE TessyAtlasDrawTable(Renderer* renderer, UINT f); // stages tessyAtlasTable_ once a frame
    // ---- Tessy N5: the camera's G-buffer by clusters ----
    // Per merged run (cmdRuns_): its mesh shader twin -- the run's own desc with TESSY_GBUFFER_MS (gbuffer_indirect.hlsl);
    // null for a table PSO's run or a failed build (that run's groups stay classic). Built on the first frame after the
    // command order changes (BuildGBufferCommandOrder_), whatever tessy::g_gbuffer says (plan 4.7: no hitch to switch).
    std::vector<std::shared_ptr<Material>> tessyGbufMats_;
    bool tessyGbufMatsDirty_ = true;
    std::uint32_t tessyGbufTwins_ = 0;
    std::vector<std::uint32_t> tessyVgRunCpu_;   // per virtual group: its run's camera row, or ~0 (classic)
    Ring tessyVgRun_;                            // per frame: tessyVgRunCpu_ (the kernel's t5)
    // Per run {its first command, its commands} at [2r], [2r + 1], then the commands' virtual groups in the merged order
    // (cmdOrder_): the kernel's t13, so the camera's runs lay their records out in the classic draw's order (coplanar
    // surfaces of two meshes resolve the depth test as they did).
    std::vector<std::uint32_t> tessyRunCmdsCpu_;
    Ring tessyRunCmds_;
    Ring tessyGroupSurface_;                     // per frame, per mesh group: MaterialSurfaceParamsGpu (the twins' t13)
    bool tessyGbufFrame_ = false;                // PrepareCullPass's decision, read by the G-buffer pass (a worker)
    std::uint32_t tessyGbufRows_ = 0;            // this frame's camera runs
    std::uint32_t tessyCamSplit_ = 1;            // ...each culled by this many groups, a row each (pass A: runs x split rows)
    const char* tessyGbufVerdict_ = "off";
    const char* tessyGbufLogged_ = nullptr;
    void EnsureTessyGBufferMaterials_(Renderer* renderer);
    bool FillTessyGBufferForFrame_(Renderer* renderer); // this frame's VgRun and the groups' SurfaceParams
    void RecordTessyGBufferDraws_(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                  bool wireframe, std::uint32_t rowFirst, std::uint32_t slices);
    void EnsureTessyAtlasResources(Renderer* renderer);
    // `frustumSrv`: the SDSM row set's planes (SdsmShadows::FrustumSrv); the others read the frustum ring. `empty`: no
    // virtual group is read -- every view's run is written empty. `partitionSrv` / `sunTexels`: the SDSM row set's
    // partitions (their lightViewProj) and the tiles' content rect, for tessy.clusterCull (none: no test there).
    void RecordTessyAtlasCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullDecisions& dec, std::uint32_t rowSet,
                              D3D12_CPU_DESCRIPTOR_HANDLE frustumSrv = {}, bool empty = false,
                              D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv = {}, float sunTexels = 0.0f);
    void RecordTessySunCull_(Renderer* renderer, ID3D12GraphicsCommandList* cl, const DirectionalCullDecisions& dec, bool empty);
    // The counters of frame N - kFrameCount: [0] [1] [2] the row sets' claimed records, [3] views that did not fit, [4]
    // clusters tested, ... [8..11] the SDSM rows' (logged every 5 s while a cluster row set runs).
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyAtlasStatsReadback_;
    std::array<std::uint64_t, render::kFrameCount> tessyAtlasStatsFrame_{};
    std::array<std::uint32_t, kTessyAtlasCounterBytes / 4u> tessyAtlasStats_{};
    static_assert(kTessyAtlasCounterBytes % 16u == 0u, "the counter buffer's RAW views start on 16 bytes");
    static_assert(kTessyAtlasCounterBytes / 4u == 84u, "TessyAtlasStats() returns the whole counter buffer");
    void EnsureTessyAtlasStatsReadback(Renderer* renderer);
    std::vector<std::uint8_t> casterWindy_;      // per caster: its object sways in the wind (base strength)
    std::vector<std::uint8_t> localDynamicPrev_; // per caster: last frame's movable bit (a change = a new static set)
    std::vector<std::uint32_t> casterLodUpload_; // the uploaded CasterLod (+ S7 movable bit), built in CPU memory
    std::uint32_t localStaticVersion_ = 0;
    float atlasDagKey_ = 0.0f; // Tessy N7e: the atlases' DAG cut as last cached (texels; 0 = off) -- a change bumps the version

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

    // Occlusion plan S4 (the camera's indirect G-buffer). Per static group: the MaterialData
    // (textures + surface params) and the indirect PSO of the FIRST object that defined the group;
    // an object whose slots all match is eligible (casterEligible_, and stamped on the object).
    struct GroupGbuf
    {
        MaterialData* md = nullptr;
        Material* mat = nullptr;
        bool glassOnly = false; // a glass-only material slot: index count 0 in every draw (Rebuild)
    };
    std::vector<GroupGbuf> groupGbuf_;
    std::vector<std::uint8_t> casterEligible_;    // per caster id (static after Rebuild)
    std::vector<std::uint32_t> casterCamCpu_;     // per caster per frame: bit0 eligible, bit1 skip (occluded / chunk masked)
    std::vector<float> casterFadeCpu_;            // per caster per frame: crossfade weight (> 0: two buckets)
    std::vector<std::uint32_t> vgCamCount_;       // per virtual group: camera candidates this frame (fading counted twice)
    Ring casterCam_;                              // per frame uint, region f
    Ring casterFade_;                             // per frame float, region f
    Ring perGroupVgCam_;                          // per frame uint4 {base, indexCount, lodRelStart, count}
    UavRing camArgs_;                             // per virtual group D3D12_DRAW_INDEXED_ARGUMENTS
    UavRing camVisibleList_;                      // 2 x casters (a fading caster occupies two slots)
    // S5: the camera's deferred list (casters last frame's pyramid hid) and pass B's own pair.
    UavRing camDeferred_;
    UavRing camArgsB_;
    UavRing camVisibleListB_;
    CameraHzbParams camHzbParams_{};
    ID3D12Resource* camHzbPrev_ = nullptr;        // the previous frame slot's pyramid (NON_PIXEL at rest)
    ID3D12Resource* camHzbCur_ = nullptr;         // this frame slot's pyramid
    D3D12_CPU_DESCRIPTOR_HANDLE camHzbPrevSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE camHzbCurSrv_{};
    bool camHzbThisFrame_ = false;
    std::shared_ptr<Material> camCullPostMat_;    // cam_cull_post_cs.hlsl
    // A6 merged indirect: one command per (static group with a drawable material, LOD), ordered by
    // PSO so a run is one ExecuteIndirect. Built at Rebuild; the static part is refilled per frame.
    struct GBufferCmdRun
    {
        Material* mat = nullptr;
        MaterialData* md = nullptr; // the run's first group's material (the sampler comes from it)
        std::uint32_t first = 0;    // first command of the run
        std::uint32_t count = 0;
    };
    std::vector<std::uint32_t> cmdOrder_;         // command k -> virtual group
    std::vector<DirectX::XMUINT4> cmdGeom_;       // 2 per command: {vbVA lo, hi, size, stride} {ibVA lo, hi, size, format} (static after Rebuild)
    std::vector<GBufferCmdRun> cmdRuns_;
    Ring cmdStatic_;                              // per frame: 3 x uint4 per command (the expand kernel's input)
    UavRing camCmds_;                             // per frame: 64 B per command, pass A (rests INDIRECT_ARGUMENT)
    UavRing camCmdsB_;                            // pass B
    std::shared_ptr<Material> gbufferCmdExpandMat_; // gbuffer_indirect_expand_cs.hlsl
    bool cmdFrameReady_ = false;                  // this frame's static part is written (PrepareCullPass)
    // [passB]: decided on the main thread by the pass builders (PrepareCullPass / PrepareCamCullPostPass):
    // the expand kernel records and the draws merge. NOT set at record time -- the G-buffer passes
    // record on workers in parallel with the cull passes, so a record-time flag is a race.
    std::array<bool, 2> cmdMerge_{};
    std::uint32_t cmdCountFrame_ = 0;
    void BuildGBufferCommandOrder_();
    void RecordIndirectGBufferStats_(bool passB, std::uint32_t mergedCalls, std::uint32_t mergedCmds,
                                     std::uint32_t perGroupDraws) const;
    bool gbufferIndirectFrame_ = false;           // Scene's decision for this frame
    std::uint32_t eligibleCasterCount_ = 0;
    std::uint32_t camListCount_ = 0;              // this frame's camera candidates (sum of vgCamCount_)
    // Validation snapshot of the camera row (see PollValidation).
    std::vector<std::uint32_t> valCam_;
    std::vector<float> valFade_;
    bool valCamOn_ = false;
    std::uint32_t valCamGroups_ = 0;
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
    static constexpr UINT kHzbStatsBytes = 12 * sizeof(std::uint32_t);
    std::array<std::uint32_t, 12> valCounters_{}; // the counters at the validation frame's readback
    bool valCamHzbOn_ = false;                    // S5: the validation frame deferred camera candidates
    void EnsureHzbStatsReadback(Renderer* renderer);
    bool HzbRingsValid() const
    {
        return deferredList_.Valid() && deferredCount_.Valid() && indirectArgsB_.Valid() && visibleListB_.Valid();
    }

    // GI→VSM (Step 2/4): DEFAULT-heap mirrors of instances_/bounds_ (kFrameCount regions x count_).
    // RecordCull copies the upload ring's static region into these each frame and (Step 4) scatters
    // the GI casters' region via a compute UAV write, so the cull + indirect VS read GPU-local copies
    // that a compute shader can also write. One CPU (non-shader-visible) heap holds per-region
    // descriptors: [0..k)=instance SRV, [k..2k)=bounds SRV, [2k..3k)=instance UAV, [3k..4k)=bounds UAV.
    UavRing instancesUnified_;
    UavRing boundsUnified_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> unifiedSrvHeap_;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 4 * render::kFrameCount> unifiedDescr_{};

    // Non-shader-visible UAVs for the cull outputs, one per ring region:
    // [0..kFrameCount)=args (RAW), [kFrameCount..2k)=visibleList, [2k..3k)=counts,
    // S5b: [3k..4k)=deferredList, [4k..5k)=deferredCount, [5k..6k)=argsB (RAW), [6k..7k)=visibleListB,
    // S4: [7k..8k)=camArgs (RAW), [8k..9k)=camVisibleList,
    // S5: [9k..10k)=camDeferred, [10k..11k)=camArgsB (RAW), [11k..12k)=camVisibleListB.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> cullUavHeap_;
    // A6: 12 = camCmds_ RAW, 13 = camCmdsB_ RAW; S6a: 14 localArgs_, 15 localCounts_; S7: 16 staticArgs_ RAW,
    // 17 staticVisibleList_, 18 localStaticArgs_, 19 localStaticCounts_.
    static constexpr std::size_t kCullUavSets = 20;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kCullUavSets * render::kFrameCount> cullUav_{};

    std::shared_ptr<Material> cullClearMat_;     // shadow_cull_clear_cs.hlsl
    std::shared_ptr<Material> cullMat_;          // shadow_cull_cs.hlsl
    std::shared_ptr<Material> indirectShadowMat_; // shadow_indirect_csm.hlsl (Step 5; used in Step 6)
    std::shared_ptr<Material> indirectShadowMaskedMat_; // C2: SHADOW_MASKED=1 variant (alpha-tested groups)
    // VSM single-draw page render: VSM_PAGE=1 permutations (page id unpacked from the caster id,
    // projection from an SRV, page borders via SV_ClipDistance). Optional — a failure just keeps the
    // per-page loop. Used ONLY by VirtualShadowMap::RecordPageRender, never by the Legacy path.
    std::shared_ptr<Material> indirectShadowPageMat_;
    std::shared_ptr<Material> indirectShadowPageMaskedMat_;
    std::shared_ptr<Material> indirectShadowTessyMat_;       // Tessy N3: VSM_TESSY
    std::shared_ptr<Material> indirectShadowTessyMaskedMat_;
    std::shared_ptr<Material> indirectShadowTessyMeshMat_;       // Tessy N6: VSM_TESSY_MS, MSMain
    std::shared_ptr<Material> indirectShadowTessyMeshMaskedMat_;

    // Pool-format (D32) twins of the plain/masked pair, for the VSM per-page LOOP fallback only.
    std::shared_ptr<Material> indirectShadowPoolMat_;
    std::shared_ptr<Material> indirectShadowPoolMaskedMat_;
    std::shared_ptr<Material> giScatterMat_;     // shadow_gi_scatter_cs.hlsl (Step 4)
    bool shaderResourcesTried_ = false;          // one-shot creation attempt (avoid re-log on failure)

    // C2: per-group mask data — groupMask_ holds uint2 {albedo slot (~0 = opaque), asuint(cutoff)}
    // per mesh-group (region 0, static after Rebuild); maskedAlbedoSrvs_ are the masked groups'
    // albedo SRV CPU handles, staged into the masked PSO's t3 table by the draw call sites. The
    // handles point into MaterialData-owned descriptors — Rebuild refreshes them, Reset drops them
    // (they dangle across a level unload, same contract as groupMesh_).
    Ring groupMask_;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kMaxMaskedGroups> maskedAlbedoSrvs_{};
    std::uint32_t maskedAlbedoCount_ = 0;
    // RecordIndirectShadowDraws' SRV tables (instances + caster groups + group mask, the albedo table), staged into the
    // frame's descriptor ring ONCE a frame and shared by every shadow view: they are the same for all of them. Staged
    // per view, 128 shadowed points + 32 spots (814 views) took ~2.4k of the ring's 4096 and overflowed it -- a crash
    // the moment a level switched its lamps on (owner, 2026-10-27). Keyed by the renderer's total frame number (the
    // ring is reset per frame) and by `drawTablesGeneration_`, which Rebuild and Reset bump. Views record in parallel.
    std::mutex drawTablesMutex_;
    std::uint64_t drawTablesFrame_ = ~0ull;
    std::uint64_t drawTablesStagedGeneration_ = ~0ull;
    std::uint64_t drawTablesGeneration_ = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE drawTable0_{};
    D3D12_GPU_DESCRIPTOR_HANDLE drawTable3_{};
    bool hasMaskedGroups_ = false;
    // A6: the per-group mask as built (x = table slot), the masked groups' MaterialData (null =
    // opaque) and the region GroupMaskSrv() serves: 0 = the static table-path copy, f = this
    // frame's bindless copy (x = heap index).
    std::vector<DirectX::XMUINT2> groupMaskCpu_;
    std::vector<const MaterialData*> groupMaskMd_;
    std::uint32_t maskedGroupCount_ = 0; // every masked group, cap or not
    UINT groupMaskRegion_ = 0;
    bool hasWindCasters_ = false; // W5: any caster with windStrength > 0 (see HasWindCasters)
    float windSpeedK_ = 0.0f;     // WindSpeedBound's / WindOffsetBound's per-caster factors, the largest (Rebuild)
    float windOffsetK_ = 0.0f;
    void NoteWindCaster(float windStrength, float trunkStiff);

    std::uint32_t count_ = 0;            // live caster count (TOTAL: static + folded GI instances)
    std::uint32_t staticCount_ = 0;      // CPU static casters (id range [0, staticCount_)); GI ids follow
    std::uint32_t lastMoverCount_ = 0;   // casters re-uploaded last UpdateForFrame (VSM skip gate)
    // UpdateForFrame's walk: every caster with its first id, so the casters can be updated side by side.
    struct CasterWalk
    {
        const RenderableObjectBase* object;
        std::uint32_t firstId;
        std::uint32_t slots;
    };
    std::vector<CasterWalk> casterWalk_;
    // Rebuild's meta, kept so UpdateForFrame can re-publish it with this frame's mover bits ORed in.
    std::vector<std::uint32_t> cpuCasterMeta_;
    bool          forceContentRefresh_ = false; // editor rebuild changed material/geometry content
    std::uint32_t viewFrustumCount_ = 0; // fixed shadow-view slot count
    std::uint32_t activeViews_ = render::kVsmShadowViews; // S9: the views the clear / cull walk this frame
    std::uint32_t builtViews_ = 0; // S9e: render::MaxShadowViews() when the per-view rows were last made (Rebuild)
    std::uint32_t numMeshGroups_ = 0;    // distinct caster meshes (indirect-buffer sizing)

    std::vector<const Mesh*> groupMesh_; // mesh-group id -> Mesh* (VB/IB for the indirect draws)

    // GI→VSM (Step 3): one entry per folded GPU-instanced caster. The scatter compute (Step 4)
    // walks this to write each GI object's instances into the unified buffers' GI id sub-range
    // [giBase, giBase+count). aabbCenter/aabbExtent are the mesh-LOCAL AABB (world AABB per instance
    // is derived on the GPU). `obj` is refreshed every Rebuild (lifetime = the scene's object list).
    struct GiCaster
    {
        RenderableObjectBase* obj = nullptr;
        std::uint32_t         giBase = 0;   // first caster id of this object's instances
        std::uint32_t         count = 0;    // instance count
        DirectX::XMFLOAT4     aabbCenter{}; // mesh-local AABB center
        DirectX::XMFLOAT4     aabbExtent{}; // mesh-local AABB half-extents
    };
    std::vector<GiCaster> giCasters_;
    std::uint32_t         giFoldableInstances_ = 0; // Σ instance counts of ALL foldable GI (pre-cap); change-detector for UpdateForFrame

    // Rung 2 mega-buffer: all group meshes concatenated into one VB/IB (see EnsureMegaBuffer).
    // megaWanted_ = layout is uniform + within limits (set in Rebuild); megaBuilt_ = the one-time
    // GPU copy has run (one-shot, success or fail); megaReady_ = built + usable.
    // Step 6b part 2: on the wrapper. The old ComPtr was Reset() on a level change, which
    // freed the buffer WITHOUT unregistering it — a measured leak (net climbed 2->5).
    GpuResource megaVB_;
    GpuResource megaIB_;
    std::vector<std::uint32_t> baseVertex_;   // per group: its MESH's vertex offset into megaVB_ (B3: submesh groups share it)
    std::vector<std::uint32_t> startIndex_;   // per group: its MESH's index offset into megaIB_ (the group's submesh range rides in the args)
    // Per-view shadow LOD (cull-view layout: [cascades | spots | point-faces | clipmap]); = the view's
    // tier base LOD (tier / g_shadowLodTierStride) + g_shadowLodBias, UNclamped per mesh (the mega
    // table clamps per mesh). Consumed by the VSM setup CB + the Legacy per-view index-buffer bind.
    std::vector<std::uint32_t> viewLod_;
    // Per (group, lod) mega geometry, flat 4 uints/entry: {megaAbsStart, lodRelStart, indexCount,
    // baseVertex}, pre-clamped to the mesh's available LODs. numMeshGroups_ * kMaxShadowLods entries.
    std::vector<std::uint32_t> groupLodMega_;
    // Chunked-terrain LOD: per-group ABSOLUTE LOD override (-1 = none), refreshed every frame from
    // the chunked objects' camera tiers (see RefreshCasterLods). Consumed ONLY by the setup
    // shader's brute-force fallback since the per-instance table below took over the scatter path.
    std::vector<std::int32_t> groupLodOverride_;
    // Per caster SLOT: the receiver's LOD this frame (bit 7 = chunk EXACT; see LodSelect.h's
    // encoding contract). vsm_page_scatter_cs buckets every instance into a virtual draw group by
    // it — the per-instance caster==receiver contract.
    std::vector<std::uint32_t> casterLod_;
    std::vector<std::uint32_t> casterLodPrev_; // last frame's table (change detection)
    bool casterLodsChanged_ = false;           // see ConsumeCasterLodsChanged
    DirectX::XMFLOAT3 lastCameraPos_{};        // see LastCameraPos
    // GPU homes for the tables above. Mega is static (region 0, written at Rebuild); the override
    // and per-caster tables are per-frame (region f, rewritten by RefreshCasterLods).
    Ring groupLodMegaBuf_;
    Ring groupLodOverrideBuf_;
    Ring casterLodBuf_;
    // mesh -> its FIRST caster group (snapshot of Rebuild's meshToGroup), so the per-frame override
    // refresh can map a chunked mesh's slot ordinal to its group id without re-deriving the layout.
    std::unordered_map<const Mesh*, std::uint32_t> meshFirstGroup_;
    // B3: mega copy list per UNIQUE mesh (submesh groups share one VB slice). Per-view shadow LOD: the
    // mesh's IB slot concatenates its first `lodCount` LOD index buffers ([LOD0|LOD1|...]), so different
    // shadow views can draw different LODs of the same mesh from one mega buffer. The VB (shared across
    // LODs) is copied once; `lodCount` = mesh LOD count for static casters, 1 for GI-only (LOD0) meshes.
    // N7: `dag` = the mesh's cluster DAG index buffer follows its LODs ([LOD0|LOD1|...|DAG]).
    struct MegaCopy { const Mesh* mesh = nullptr; UINT vbBytes = 0; UINT lodCount = 1; bool dag = false; };
    std::vector<MegaCopy> megaCopy_;
    // Tessy N2: the CPU tables (BuildTessyTables_, after the mega layout) and their GPU homes (EnsureMegaBuffer).
    void BuildTessyTables_(const std::unordered_map<const Mesh*, std::string>& meshPath);
    void UploadTessyTables_(Renderer* renderer, ID3D12GraphicsCommandList* cl);
    D3D12_CPU_DESCRIPTOR_HANDLE TessySrv(UINT slot) const;
    std::vector<TessyCluster> tessyClusterCpu_;
    std::vector<DirectX::XMUINT2> tessyVgCpu_;    // per virtual group {first cluster, count}
    std::vector<TessyMeshlet> tessyMeshletsCpu_;  // N6: the clusters' meshlets (Mesh::ClusterLocalTables)
    std::vector<std::uint32_t> tessyVertsCpu_;    // N6: their vertex lists
    std::vector<std::uint32_t> tessyTrisCpu_;     // N6: their packed triangles
    std::vector<TessyClusterLod> tessyClusterLodCpu_; // N7: parallel to tessyClusterCpu_
    std::vector<DirectX::XMUINT4> tessyDagGroupCpu_;   // N7: per mesh group
    std::vector<DirectX::XMUINT4> tessyDagLevelCpu_;   // N7
    std::vector<DirectX::XMFLOAT4> tessyDagSphereCpu_; // N7e: per mesh group, around its DAG's spheres (object space)
    std::unordered_map<const Mesh*, std::uint32_t> tessyDagBase_; // N7: a mesh's DAG IB in the mega IB (indices)
    std::uint32_t tessyDagGroups_ = 0, tessyDagClusters_ = 0;
    GpuResource tessyClusterLod_;
    GpuResource tessyDagGroup_;
    GpuResource tessyDagLevel_;
    GpuResource tessyDagSphere_;
    GpuResource tessyClusters_;
    GpuResource tessyVg_;
    GpuResource tessyVerts_;
    GpuResource tessyTris_;
    GpuResource tessyMeshlets_;
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyUpload_;      // the copy's source; lives until the next upload
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyHeap_;  // CPU heap: clusters, vg, mega VB raw, mega IB
    UINT tessyHeapIncr_ = 0;
    bool tessyReady_ = false;
    std::uint32_t tessyGroupsWith_ = 0, tessyGroupsTotal_ = 0;
    std::uint64_t tessyBytes_ = 0;
    UINT megaVBBytes_ = 0, megaIBBytes_ = 0, megaStride_ = 0;
    DXGI_FORMAT megaIndexFormat_ = DXGI_FORMAT_R32_UINT;
    bool megaWanted_ = false, megaBuilt_ = false, megaReady_ = false;
    bool megaRebuildRequest_ = false; // UpdateForFrame's mid-session Rebuild (TakeMegaRebuildRequest)
    int builtShadowLod_ = 0; // render::g_shadowLodBias snapshot the caster geometry was built with
    bool builtShadowLodBiasNearTier_ = false; // render::g_shadowLodBiasNearTier snapshot
    int builtShadowLodTierStride_ = 1; // normalized render::g_shadowLodTierStride snapshot
    int builtClipmapTierShift_ = 0; // ClipmapTierShift() snapshot
    std::uint32_t numStaticGroups_ = 0; // count of static submesh groups (the rest are GI, always LOD0)

    std::vector<render::ShadowViewFrustum> cpuViewFrustums_; // CPU mirror (validation)
    std::vector<DirectX::XMFLOAT4> cpuViewDag_;              // Tessy N7e: viewDag_'s, built here and copied once
    // Tessy: a lamp view's atlas matrix and viewport (texels; 0 = no test), tessy_atlas_cull_cs TessyViewRect's twin. The
    // atlas draws read the size back for their mesh shader's triangle cull (RecordIndirectShadowDraws).
    struct TessyViewRectGpu { DirectX::XMFLOAT4X4 viewProj; DirectX::XMFLOAT4 size; };
    std::vector<TessyViewRectGpu> cpuViewRect_;
    ViewMask localWindRigid_{}; // SetLocalWindRigid
    ViewMask localStaticDrawn_{}; // SetLocalStaticDrawn
    std::vector<std::uint32_t> localMovables_; // CollectLocalMovables: static-region casters movable this frame
    bool localMovableGi_ = false;              // ...and whether GI casters exist (no CPU bounds: always "touches")
    Math::float3 localCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: SetLocalRadiusThreshold
    float localRadiusThresholdSq_ = 0.0f;

    // Step 4 validation: deferred readback of the args region + a snapshot to compare against.
    Microsoft::WRL::ComPtr<ID3D12Resource> valReadback_; // READBACK heap
    std::vector<render::CasterBounds>      valBounds_;
    std::vector<render::ShadowViewFrustum> valFrustums_;
    std::uint32_t valCasters_ = 0, valViews_ = 0, valGroups_ = 0;
    Math::float3 valLocalCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: the readback frame's threshold inputs
    float valLocalRadiusSq_ = 0.0f;
    std::uint32_t valGiFirst_ = 0;
    std::uint64_t valFrame_ = 0;
    int           valState_ = 0; // 0 = not started, 1 = readback pending, 2 = done

    // Authoritative current per-caster values (change-detection reference) + a per-entry
    // "frames remaining to propagate a change into all regions" counter (drives both the
    // instance and bounds writes, since bounds derive from the same transform).
    std::vector<render::InstancePerObject> cpuInstances_;
    std::vector<render::CasterBounds>      cpuBounds_;
    std::vector<std::uint8_t>              pending_;
    // Occlusion S4 fallout: this mirror feeds the INDIRECT G-BUFFER as well as the shadows, so a
    // camera record carries material fields and "the object moved" stopped being the whole change
    // signal. One version per caster id (duplicated across an object's slots, like the bounds),
    // compared in UpdateForFrame's Step 7. See GBufferRenderable::MaterialContentVersion.
    std::vector<std::uint32_t>             cpuMaterialVersion_;

    std::uint32_t logFramesRemaining_ = 5; // one-off warmup logging (see .cpp)
};
