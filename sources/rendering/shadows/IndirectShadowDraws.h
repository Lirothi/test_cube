#pragma once

// Architecture plan R19.4 (12.0, p. 6): the shadow draws as a type of their own, out of ShadowGpuData (R19.0's table:
// indirectShadow*Mat_, groupMask*, masked*, drawTable*, localCompact*...) -- the draw PSOs, the per-group mask and the
// masked albedos, the once-a-frame draw tables, the frame's compaction / split / atlas decisions, the per-virtual-group
// caster counts -- and the methods that need only them. R19.7: the draws themselves too (RecordIndirectShadowDraws, its
// gates), and the state is private -- the rebuild hands the masks in and the cull its frame's decisions through the
// methods below.

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h" // render::FrameRing

class GpuScene;
class Material;
class MaterialData;
class Renderer;

class IndirectShadowDraws
{
public:
    using Ring = render::FrameRing;

    // C2: the masked variant serves the whole caster set whenever any group is alpha-masked; the plain PSO otherwise.
    // The depth-only indirect shadow PSO (Step 5); the ExecuteIndirect draws bind it in Step 6.
    // Null until the shader resources are created (first RecordCull). C2: when the caster set
    // contains masked (alphaMode=MASK) groups, this returns the SHADOW_MASKED variant instead —
    // one PSO for the whole set (opaque groups early-out in the PS), so the single-ExecuteIndirect
    // structure of both consumers (per-view CSM + VSM per-page) is preserved.
    Material* IndirectShadowMaterial() const;
    // Same shader as IndirectShadowMaterial but with the VSM POOL's DSV format (D32_FLOAT — the
    // pool is 32-bit so the receiver-plane bias can run with a ~zero constant; the Legacy atlases
    // stay D16). Used ONLY by the VSM per-page LOOP fallback, which draws into the pool with the
    // non-VSM_PAGE shader — one PSO cannot serve two depth formats.
    Material* IndirectShadowPoolMaterial() const;      // the pool-format (D32) twins, the VSM per-page loop
    // Tessy N3: the VSM_TESSY twin of the page PSO above (the same masked/opaque choice) -- the surviving clusters of
    // tessy_vsm_cull_cs, DrawInstanced(128 * 3, N) with no input assembler. Built at Init with the others whatever
    // tessy.vsm says, so switching it on never waits for a compile (plan 4.7). Null when it failed: the page render
    // then stays classic.
    Material* IndirectShadowTessyMaterial() const;     // Tessy N3: VSM_TESSY
    // Tessy N6: its MESH SHADER twin (MSMain of the same permutation: each cluster's vertices once, DispatchMesh).
    // Null without a mesh shader tier or when it failed: `tessy.raster` 1 then draws through the VS path above.
    Material* IndirectShadowTessyMeshMaterial() const; // Tessy N6: VSM_TESSY_MS
    // Same selection rule, but the VSM_PAGE permutations: ONE ExecuteIndirect over every pool page
    // instead of the per-page CPU loop. Null when those PSOs failed to build, which is the signal
    // for VirtualShadowMap::RecordPageRender to stay on the loop. Never used by the Legacy path.
    Material* IndirectShadowPageMaterial() const;      // VSM single-draw page render
    bool MaskedShadowsActive() const;
    // A6: the masked PSOs are GBUFFER_BINDLESS permutations: GroupMask.x is the albedo's slot in the
    // shared heap (rewritten into region f every frame, RefreshGroupMaskForFrame), there is no
    // albedo table and no 16-group cap. Call sites stage srvTable[3] only when this is false.
    bool MaskedShadowsBindless() const;
    void RefreshGroupMaskForFrame(Renderer* renderer, std::uint32_t numMeshGroups);
    // S6a / S7: the local views' records compacted into localArgs_/localCounts_ (or the static rows' pair); `cullUav`:
    // the cull's UAV table, kCullUavSets x kFrameCount. `views` rows, row r the local view r + (r >= gapAt ? gap : 0).
    void RecordLocalArgsCompact(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t views, std::uint32_t gapAt,
                                std::uint32_t gap, bool staticRows, std::uint32_t numVirtualGroups,
                                D3D12_CPU_DESCRIPTOR_HANDLE groupLodMegaSrv, const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav);

    // R19.7: the shader resources, once with the GPU scene's (the args compaction, the indirect depth PSOs and their
    // twins, the atlas clusters' mesh shaders). False when the plain indirect PSO failed.
    bool CreateShaders(Renderer* renderer);
    // R19.7: the scene's rebuild hands the per-group mask in: cleared, one group at a time (the group's first object's
    // MaterialData; true = masked past kMaxMaskedGroups, so it casts solid on the table path), then sized to every
    // mesh group (the rest opaque) and uploaded to region 0.
    void BeginGroupMasks();
    bool AddGroupMask(const MaterialData* md);
    void FinishGroupMasks(Renderer* renderer, std::uint32_t numMeshGroups);
    // A level unload: the staged tables, the masks, the MaterialData-owned handles (the GPU ring stays).
    void Reset();
    void InvalidateDrawTables() { ++drawTablesGeneration_; } // a rebuild replaced what the staged tables name
    // S3.6: this frame's casters per virtual group (the scene's caster -> real group and LOD tables); 0 skips a draw.
    void CountVgCasters(const std::vector<std::uint32_t>& casterGroup, const std::vector<std::uint32_t>& casterLod,
                        std::uint32_t casters, std::uint32_t meshGroups, std::uint32_t virtualGroups);
    std::uint32_t VgCasterCount(std::uint32_t vg) const { return vg < vgCasterCount_.size() ? vgCasterCount_[vg] : 0u; }
    // The cull's decisions for the frame (PrepareCullPass, the main thread; the draws read them on workers): S6a's
    // compaction and its views, S7's static rows, Tessy N4's atlas clusters. A frame the cull skips has none.
    void ResetCullFrame() { localCompactFrame_ = false; localCompactViews_ = 0; localSplitFrame_ = false; }
    void SetLocalFrame(bool compact, std::uint32_t views, bool split)
    {
        localCompactFrame_ = compact;
        localCompactViews_ = views;
        localSplitFrame_ = split;
    }
    void SetTessyAtlasFrame(bool on) { tessyAtlasFrame_ = on; }
    bool LocalCompactReady() const;           // the compaction kernel built
    Material* TessyAtlasMeshMaterial() const; // TESSY_ATLAS_MS, the masked twin when masked shadows are on

    static constexpr std::uint32_t kMaxMaskedGroups = 16; // matches gMaskAlbedo[16] in shadow_indirect_csm.hlsl

    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    // S15: the gate the mode's passes ask. SDSM draws with the LEGACY atlas PSOs.
    bool SdsmDrawReady(const GpuScene& scene) const;
    // Step 6: true when the indirect shadow draw path can run (PSO + buffers + group meshes
    // ready, casters present). The shadow passes gate the ExecuteIndirect path on this.
    bool IndirectDrawReady(const GpuScene& scene) const;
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
    bool RecordIndirectShadowDraws(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                   std::uint32_t viewSlot, D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool passB = false,
                                   bool staticRows = false, bool linearDepth = false);
    // R19.7: what GpuScene forwarded here (its readouts and the frame's switches), moved verbatim.
    // S7: this frame the cull put the local views' static casters into their own rows (decided by PrepareCullPass on
    // the main thread: the cache on, S6a's compaction on, not the validation-readback frame).
    bool LocalSplitFrame() const { return localSplitFrame_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GroupMaskSrv() const { return groupMask_.Srv(groupMaskRegion_); }
    const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kMaxMaskedGroups>& MaskedAlbedoSrvs() const { return maskedAlbedoSrvs_; }
    std::uint32_t MaskedAlbedoCount() const { return maskedAlbedoCount_; }

private:
    std::vector<std::uint32_t> vgCasterCount_;  // per virtual group, this frame (0 => skip the draw)
    std::shared_ptr<Material> localCompactMat_;   // shadow_args_compact_cs.hlsl
    bool localCompactFrame_ = false;
    std::uint32_t localCompactViews_ = 0;
    bool localSplitFrame_ = false;
    std::shared_ptr<Material> tessyAtlasMeshMat_;       // shadow_indirect_csm.hlsl TESSY_ATLAS_MS (+ linear twins)
    std::shared_ptr<Material> tessyAtlasMeshMaskedMat_;
    bool tessyAtlasFrame_ = false;                      // PrepareCullPass's decision, read by the draws (workers)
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
};
