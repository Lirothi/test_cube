#pragma once

// Architecture plan R19.4 (12.0, p. 6): the shadow draws as a type of their own, out of ShadowGpuData (R19.0's table:
// indirectShadow*Mat_, groupMask*, masked*, drawTable*, localCompact*...) -- the draw PSOs, the per-group mask and the
// masked albedos, the once-a-frame draw tables, the frame's compaction / split / atlas decisions, the per-virtual-group
// caster counts -- and the methods that need only them. The state stays open (`draws_.x_`) while the culls that decide
// it and the draws that bind the GPU scene (PrepareCullPass, RecordIndirectShadowDraws) are GpuScene's (R19.5, R19.6).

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
    Material* IndirectShadowMaterial() const;
    Material* IndirectShadowPoolMaterial() const;      // the pool-format (D32) twins, the VSM per-page loop
    Material* IndirectShadowTessyMaterial() const;     // Tessy N3: VSM_TESSY
    Material* IndirectShadowTessyMeshMaterial() const; // Tessy N6: VSM_TESSY_MS
    Material* IndirectShadowPageMaterial() const;      // VSM single-draw page render
    bool MaskedShadowsActive() const;
    bool MaskedShadowsBindless() const;
    void RefreshGroupMaskForFrame(Renderer* renderer, std::uint32_t numMeshGroups);
    // S6a / S7: the local views' records compacted into localArgs_/localCounts_ (or the static rows' pair); `cullUav`:
    // the cull's UAV table, kCullUavSets x kFrameCount.
    void RecordLocalArgsCompact(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t views, bool staticRows,
                                std::uint32_t numVirtualGroups, D3D12_CPU_DESCRIPTOR_HANDLE groupLodMegaSrv,
                                const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav);

    static constexpr std::uint32_t kMaxMaskedGroups = 16; // matches gMaskAlbedo[16] in shadow_indirect_csm.hlsl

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
    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    bool SdsmDrawReady(const GpuScene& scene) const;
    bool IndirectDrawReady(const GpuScene& scene) const;
    bool RecordIndirectShadowDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                              std::uint32_t viewSlot, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                              bool passB, bool staticRows, bool linearDepth, GpuScene& scene);
};
