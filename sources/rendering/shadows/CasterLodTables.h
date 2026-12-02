#pragma once

// Architecture plan R19.8b (12.0, p. 6): the casters' shadow LOD tables as a type of their own, out of GpuScene -- the
// per-view LOD (the VSM setup and the Legacy per-view bind), the chunked meshes' per-group override (the setup shader's
// brute-force fallback), the per-caster-slot LOD (the caster==receiver contract, vsm_page_scatter_cs) with last frame's
// copy and the change flag the page cache flushes on, their rings, the mesh -> first group map, and the shadow LOD
// curve they were built with. The state stays open (`lods_.x_`) while the methods that read it are GpuScene's
// (R19.8b diff 2 moves them).

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "rendering/shadows/FrameRings.h" // render::FrameRing

class Mesh;

class CasterLodTables
{
public:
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
