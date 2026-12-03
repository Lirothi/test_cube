#pragma once

// Architecture plan R19.8a (12.0, p. 6): the casters' merged geometry as a type of its own, out of GpuScene -- the mega
// VB/IB (every caster mesh group's vertices and LOD index buffers concatenated: VSM's single-draw page render, the
// local views' compaction, Tessy), its layout and copy list, the per-(group, LOD) ranges into it and their ring, and
// Tessy's cluster tables, which index it. GpuScene::Rebuild runs its stages and hands in the group meshes and counts;
// the passes read the buffers and the SRVs through GpuScene::Mega().

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h"         // render::FrameRing
#include "rendering/shadows/TessyClusterTables.h" // R19.2a: Tessy's cluster tables
#include "rhi/ResourceDeclarations.h"             // GpuResource

class Mesh;
class Renderer;

class CasterMegaBuffer
{
public:
    // Rung 2 mega-buffer (VSM per-page draws): all caster mesh groups concatenated into ONE VB + ONE
    // IB, so the per-page render binds geometry ONCE and issues a single ExecuteIndirect(maxCount=
    // groups) per page instead of a bind + draw per (page, mesh-group) — ~4x fewer CPU calls, same
    // frame, no latency. Ready only when every group shares a vertex stride + R32 index format (the
    // common MeshManager/PNTUV case); without it VSM cannot draw its pages and the level runs SDSM
    // (RenderScene::ReconcileShadowMode; review of wave 4, item 4). The per-group offsets are in
    // vertices / indices (added into the draw args by the setup shader).
    // R19.8a: true once Tessy's cluster tables went up with the buffers (GpuScene then makes the atlas's resources).
    bool EnsureMegaBuffer(Renderer* renderer, ID3D12GraphicsCommandList* cl); // one-time build on `cl`
    bool MegaReady() const { return megaReady_; }
    // Why there is no mega buffer, for the events of the roads without it: 0 = it is ready, 1 = the caster meshes are
    // not of one vertex layout (or there are none), 2 = its allocation failed, 3 = not built yet.
    int MegaOffCode() const { return megaReady_ ? 0 : !megaWanted_ ? 1 : megaBuilt_ ? 2 : 3; }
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
    // Per-(group,lod) mega ranges as an SRV (static, region 0). A CB array would cap the group
    // count at the CB's compile-time size; this is sized by the group count (see groupLodMega_).
    D3D12_CPU_DESCRIPTOR_HANDLE GroupLodMegaSrv() const;

    // ---- Tessy N2 (docs/tessy_plan.md): the cluster tables ---------------------------------------
    // Built by every Rebuild beside the mega layout (a cluster's index range is mega-absolute) and put on
    // the GPU by EnsureMegaBuffer, WHATEVER the tessy.* knobs say: a switch allocates nothing and waits
    // for nothing (plan 4.7). A group whose mesh has no clusters (a v3 .mesh.bin) gets an empty range
    // and stays on the classic path in the same frame (plan 4.8). Mirrors tessy_common.hlsli.
    // The tables, the mega buffers they index and their SRVs exist (a level with clusters, mega ready).
    bool TessyReady() const { return tessyTables_.Ready() && megaReady_; }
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
    const TessyClusterTables& Tables() const { return tessyTables_; }

    // ---- GpuScene::Rebuild's stages, in this order (R19.8a: what GpuScene owns is handed in) ----------------------
    // BuildGroupTables_'s per-(group, LOD) ranges, mesh-IB-relative ({0, lodRelStart, indexCount, 0} an entry, every
    // group and LOD, so the non-mega fallback works); BuildLayout adds the mega start (.x) and the base vertex (.w).
    void SetGroupLodRanges(std::vector<std::uint32_t>&& ranges) { groupLodMega_ = std::move(ranges); }
    // R19.6b's layout stage (GpuScene::BuildMegaLayout_ until R19.8a). `staticGroups`: the groups below it are static
    // (all LODs); `groupMesh`: mesh-group id -> its mesh.
    void BuildLayout(const std::vector<const Mesh*>& groupMesh, std::uint32_t numMeshGroups, std::uint32_t staticGroups);
    // Tessy N2: the cluster tables over the mega-absolute starts BuildLayout wrote. `glassOnly`: a static group that
    // draws nothing anyway.
    void BuildTables(const std::unordered_map<const Mesh*, std::string>& meshPath, const std::vector<const Mesh*>& groupMesh,
                     std::uint32_t numMeshGroups, std::uint32_t numStaticGroups,
                     const std::function<bool(std::uint32_t)>& glassOnly);
    // The ranges -> their SRV, written LAST because BuildLayout patches them in place.
    void UploadGroupLodRanges(Renderer* renderer, std::uint32_t numMeshGroups);
    // The ranges on the CPU: the per-frame virtual-group table and the camera's buckets read them.
    const std::vector<std::uint32_t>& GroupLodRanges() const { return groupLodMega_; }
    // UpdateForFrame rebuilt a changed caster set: `midSession` = frames were in flight (TakeMegaRebuildRequest).
    void RequestRebuild(bool midSession) { megaRebuildRequest_ = midSession; }
    // A level unload: the mesh pointers dangle; the next Rebuild frees + rebuilds the buffers.
    void Reset();

private:
    D3D12_CPU_DESCRIPTOR_HANDLE TessySrv(UINT slot) const;

    using Ring = render::FrameRing;

    // Rung 2 mega-buffer: all group meshes concatenated into one VB/IB (see EnsureMegaBuffer).
    // megaWanted_ = layout is uniform + within limits (set in Rebuild); megaBuilt_ = the one-time
    // GPU copy has run (one-shot, success or fail); megaReady_ = built + usable.
    // Step 6b part 2: on the wrapper. The old ComPtr was Reset() on a level change, which
    // freed the buffer WITHOUT unregistering it — a measured leak (net climbed 2->5).
    GpuResource megaVB_;
    GpuResource megaIB_;
    // Per (group, lod) mega geometry, flat 4 uints/entry: {megaAbsStart, lodRelStart, indexCount,
    // baseVertex}, pre-clamped to the mesh's available LODs. (mesh groups) * kMaxShadowLods entries.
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
