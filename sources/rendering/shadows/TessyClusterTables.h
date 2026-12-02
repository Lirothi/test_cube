#pragma once

// Architecture plan R19.2a (12.0, p. 6): Tessy's cluster tables (docs/tessy_plan.md N2, N6, N7) as a type of their own,
// out of ShadowGpuData (R19.0's table) -- the records, the CPU tables Build fills beside the mega layout, their GPU
// copies, Upload and the CPU heap of their SRVs. GpuScene holds one (`tessyTables_`) and forwards its Tessy* API.

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "rhi/ResourceDeclarations.h"           // GpuResource
#include "shaders/shared/shader_types.h"
#include "shaders/shared/tessy_cluster.h"       // TessyCluster's fields, once (R5.3)
#include "shaders/shared/tessy_cluster_lod.h"   // TessyClusterLod's fields, once (R5.3)

class Mesh;

class TessyClusterTables
{
public:
    // What Build reads of the GPU scene: Rebuild's mega layout, just written.
    struct BuildInputs
    {
        bool megaWanted;
        std::uint32_t numMeshGroups;
        std::uint32_t numStaticGroups;
        const std::vector<const Mesh*>& groupMesh;                     // mesh-group id -> Mesh*
        const std::vector<std::uint32_t>& groupLodMega;                // per virtual group, 4 uints: the mega LOD starts
        const std::unordered_map<const Mesh*, std::uint32_t>& dagBase; // N7: a mesh's DAG IB in the mega IB (indices)
        const std::function<bool(std::uint32_t)>& glassOnly;           // a static group that draws nothing anyway
    };
    // The mega buffers the tables index; their SRVs sit in the tables' heap (slots 2, 3).
    struct MegaBuffers
    {
        bool ready;
        ID3D12Resource* vb;
        UINT vbBytes;
        ID3D12Resource* ib;
        UINT ibBytes;
    };

    void Build(const std::unordered_map<const Mesh*, std::string>& meshPath, const BuildInputs& in);
    // GPU-idle (EnsureMegaBuffer's contract): the tables into DEFAULT-heap buffers, copied on `cl`, and their SRVs.
    // True when they are up -- the caller then creates what hangs off them (the atlas resources).
    bool Upload(ID3D12Device* dev, ResourceDeclarations decls, ID3D12GraphicsCommandList* cl, const MegaBuffers& mega);
    D3D12_CPU_DESCRIPTOR_HANDLE Srv(UINT slot) const;
    void Invalidate() { tessyReady_ = false; } // the mega buffers are being rebuilt: the tables follow (Upload)
    void Reset()                               // a level unload: the CPU tables go (the GPU copies stay until replaced)
    {
        tessyReady_ = false;
        tessyClusterCpu_.clear();
        tessyVgCpu_.clear();
        tessyMeshletsCpu_.clear();
        tessyVertsCpu_.clear();
        tessyTrisCpu_.clear();
        tessyGroupsWith_ = tessyGroupsTotal_ = 0;
    }
    bool Ready() const { return tessyReady_; }
    std::uint32_t DagGroups() const { return tessyDagGroups_; }
    std::uint32_t DagClusters() const { return tessyDagClusters_; }
    std::uint32_t ClusterCount() const { return static_cast<std::uint32_t>(tessyClusterCpu_.size()); }
    // Static caster groups drawn through clusters / all static caster groups (the "who is on which path" counter).
    std::uint32_t GroupsWith() const { return tessyGroupsWith_; }
    std::uint32_t GroupsTotal() const { return tessyGroupsTotal_; }
    std::uint64_t Bytes() const { return tessyBytes_; }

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

private:
    std::vector<TessyCluster> tessyClusterCpu_;
    std::vector<DirectX::XMUINT2> tessyVgCpu_;    // per virtual group {first cluster, count}
    std::vector<TessyMeshlet> tessyMeshletsCpu_;  // N6: the clusters' meshlets (Mesh::ClusterLocalTables)
    std::vector<std::uint32_t> tessyVertsCpu_;    // N6: their vertex lists
    std::vector<std::uint32_t> tessyTrisCpu_;     // N6: their packed triangles
    std::vector<TessyClusterLod> tessyClusterLodCpu_; // N7: parallel to tessyClusterCpu_
    std::vector<DirectX::XMUINT4> tessyDagGroupCpu_;   // N7: per mesh group
    std::vector<DirectX::XMUINT4> tessyDagLevelCpu_;   // N7
    std::vector<DirectX::XMFLOAT4> tessyDagSphereCpu_; // N7e: per mesh group, around its DAG's spheres (object space)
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
};
