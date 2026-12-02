#pragma once

// Architecture plan R19.8b (12.0, p. 6): the casters' shadow LOD tables as a type of their own, out of GpuScene -- the
// per-view LOD (the VSM setup and the Legacy per-view bind), the chunked meshes' per-group override (the setup shader's
// brute-force fallback), the per-caster-slot LOD (the caster==receiver contract, vsm_page_scatter_cs) with last frame's
// copy and the change flag the page cache flushes on, their rings, the mesh -> first group map, and the shadow LOD
// curve they were built with. GpuScene::Rebuild runs its stages and GpuScene::RefreshCasterLods walks the casters
// into it; Scene and the passes read it through GpuScene::Lods().

#include <cstdint>
#include <unordered_map>
#include <vector>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h" // render::FrameRing

class Mesh;
class Renderer;

class CasterLodTables
{
public:
    // ---- GpuScene::Rebuild's stages (R19.8b: what GpuScene owns is handed in) ----------------------------------------
    // The shadow LOD curve this build bakes into the per-view table and the mega ranges (render::g_shadowLodBias, the
    // near tier's flag, the tier stride, the clipmap's tier shift).
    void SnapshotCurve();
    // BuildGroupTables_'s per-view LOD (cull-view layout): a view's tier picks a base LOD, the bias shifts it.
    void BuildViewLods();
    void SetMeshFirstGroups(const std::unordered_map<const Mesh*, std::uint32_t>& meshToGroup) { meshFirstGroup_ = meshToGroup; }
    // Neutral defaults -- no chunk override, every caster slot at EXACT LOD0: a new caster set before its first
    // refresh, and every refresh's start (GpuScene::RefreshCasterLods says why EXACT).
    void ResetLods(std::uint32_t numMeshGroups, std::uint32_t casterCount);
    // A new caster set: every cached VSM page is stale (ConsumeCasterLodsChanged).
    void MarkChanged() { casterLodsChanged_ = true; }

    // ---- The per-frame refresh: GpuScene::RefreshCasterLods walks the casters (one walk with the camera flags) -----
    const std::vector<std::uint32_t>& CasterLods() const { return casterLod_; }
    // A chunked mesh's slots [first, first + slots): each chunk's camera LOD, EXACT, and its group's override.
    void SetChunkLods(const Mesh* mesh, std::uint32_t first, std::uint32_t slots, const std::vector<std::uint8_t>& lods);
    void SetLods(std::uint32_t first, std::uint32_t slots, std::uint32_t lod)
    {
        for (std::uint32_t s = 0; s < slots; ++s) { casterLod_[first + s] = lod; }
    }
    // Change detection for the page cache: any LOD move since last frame (ConsumeCasterLodsChanged).
    void DetectChange();
    // The upload's first half: the override table into this frame's region, the per-caster table's ring sized. False =
    // nothing more to upload this frame; `casterLodRegion` (may be null) is GpuScene's to fill, with the local shadow
    // cache's bits on the table (local-light plan S7).
    struct FrameUpload { UINT frame = 0; std::uint8_t* casterLodRegion = nullptr; };
    bool BeginUpload(Renderer* renderer, FrameUpload& out);

    // ---- What Scene and the passes read ----------------------------------------------------------------------------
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
    // Shadow LOD to bind a mesh's own index buffer at, for the per-page/per-view geometry FALLBACK
    // (mega off) and the Legacy per-view path. `cullView` indexes the cull-view layout; clamp per mesh
    // at the call site via Mesh::ClampExplicitLod. Returns 0 if out of range.
    std::uint32_t ViewLodAt(std::uint32_t cullView) const { return cullView < viewLod_.size() ? viewLod_[cullView] : 0u; }
    // TRUE exactly once after a frame in which any caster's LOD changed (receiver LOD moved, or
    // a chunk crossed a tier). The page cache must flush then: a cached page holds geometry at
    // the OLD LOD, and the scatter will bucket the caster into a different virtual group, so
    // the cached content and the new args disagree. Consumed by ComputePageRenderDecisions.
    bool ConsumeCasterLodsChanged()
    {
        const bool c = casterLodsChanged_;
        casterLodsChanged_ = false;
        return c;
    }
    // Per-frame SRV of the per-caster LOD table (vsm_page_scatter_cs t5).
    D3D12_CPU_DESCRIPTOR_HANDLE CasterLodSrv(UINT frameIndex) const;

private:
    using Ring = render::FrameRing;

    // Per-view shadow LOD (cull-view layout: [cascades | spots | point-faces | clipmap]); = the view's
    // tier base LOD (tier / g_shadowLodTierStride) + g_shadowLodBias, UNclamped per mesh (the mega
    // table clamps per mesh). Consumed by the VSM setup CB + the Legacy per-view index-buffer bind.
    std::vector<std::uint32_t> viewLod_;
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
    // GPU homes for the tables above: per-frame (region f, rewritten by RefreshCasterLods). The mega ranges' static
    // ring is CasterMegaBuffer's (R19.8a).
    Ring groupLodOverrideBuf_;
    Ring casterLodBuf_;
    // mesh -> its FIRST caster group (snapshot of Rebuild's meshToGroup), so the per-frame override
    // refresh can map a chunked mesh's slot ordinal to its group id without re-deriving the layout.
    std::unordered_map<const Mesh*, std::uint32_t> meshFirstGroup_;
    int builtShadowLod_ = 0; // render::g_shadowLodBias snapshot the caster geometry was built with
    bool builtShadowLodBiasNearTier_ = false; // render::g_shadowLodBiasNearTier snapshot
    int builtShadowLodTierStride_ = 1; // normalized render::g_shadowLodTierStride snapshot
    int builtClipmapTierShift_ = 0; // ClipmapTierShift() snapshot
};
