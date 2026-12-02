#pragma once

// Architecture plan R19.8a (12.0, p. 6): the casters' merged geometry as a type of its own, out of GpuScene -- the mega
// VB/IB (every caster mesh group's vertices and LOD index buffers concatenated: VSM's single-draw page render, the
// local views' compaction, Tessy), its layout and copy list, the per-(group, LOD) ranges into it and their ring, and
// Tessy's cluster tables, which index it. The state stays open (`mega_.x_`) while the methods that read it are
// GpuScene's (R19.8a diff 2 moves them).

#include <cstdint>
#include <unordered_map>
#include <vector>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h"         // render::FrameRing
#include "rendering/shadows/TessyClusterTables.h" // R19.2a: Tessy's cluster tables
#include "rhi/ResourceDeclarations.h"             // GpuResource

class Mesh;

class CasterMegaBuffer
{
public:
    using Ring = render::FrameRing;

    // Rung 2 mega-buffer: all group meshes concatenated into one VB/IB (see EnsureMegaBuffer).
    // megaWanted_ = layout is uniform + within limits (set in Rebuild); megaBuilt_ = the one-time
    // GPU copy has run (one-shot, success or fail); megaReady_ = built + usable.
    // Step 6b part 2: on the wrapper. The old ComPtr was Reset() on a level change, which
    // freed the buffer WITHOUT unregistering it — a measured leak (net climbed 2->5).
    GpuResource megaVB_;
    GpuResource megaIB_;
    std::vector<std::uint32_t> baseVertex_;   // per group: its MESH's vertex offset into megaVB_ (B3: submesh groups share it)
    std::vector<std::uint32_t> startIndex_;   // per group: its MESH's index offset into megaIB_ (the group's submesh range rides in the args)
    // Per (group, lod) mega geometry, flat 4 uints/entry: {megaAbsStart, lodRelStart, indexCount,
    // baseVertex}, pre-clamped to the mesh's available LODs. numMeshGroups_ * kMaxShadowLods entries.
    std::vector<std::uint32_t> groupLodMega_;
    // groupLodMega_'s GPU home: static, region 0, written at Rebuild.
    Ring groupLodMegaBuf_;
    // B3: mega copy list per UNIQUE mesh (submesh groups share one VB slice). Per-view shadow LOD: the
    // mesh's IB slot concatenates its first `lodCount` LOD index buffers ([LOD0|LOD1|...]), so different
    // shadow views can draw different LODs of the same mesh from one mega buffer. The VB (shared across
    // LODs) is copied once; `lodCount` = mesh LOD count for static casters, 1 for GI-only (LOD0) meshes.
    // N7: `dag` = the mesh's cluster DAG index buffer follows its LODs ([LOD0|LOD1|...|DAG]).
    struct MegaCopy { const Mesh* mesh = nullptr; UINT vbBytes = 0; UINT lodCount = 1; bool dag = false; };
    std::vector<MegaCopy> megaCopy_;
    // Tessy N2: the CPU tables (tessyTables_.Build, after the mega layout) and their GPU homes (Upload, EnsureMegaBuffer).
    std::unordered_map<const Mesh*, std::uint32_t> tessyDagBase_; // N7: a mesh's DAG IB in the mega IB (indices)
    TessyClusterTables tessyTables_; // R19.2a: the cluster tables, their GPU copies, upload and SRV heap
    UINT megaVBBytes_ = 0, megaIBBytes_ = 0, megaStride_ = 0;
    DXGI_FORMAT megaIndexFormat_ = DXGI_FORMAT_R32_UINT;
    bool megaWanted_ = false, megaBuilt_ = false, megaReady_ = false;
    bool megaRebuildRequest_ = false; // UpdateForFrame's mid-session Rebuild (TakeMegaRebuildRequest)
};
