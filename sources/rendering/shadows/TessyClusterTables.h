#pragma once

// Architecture plan R19.2a (12.0, p. 6): Tessy's cluster tables (docs/tessy_plan.md N2, N6, N7) as a type of their own,
// out of ShadowGpuData (R19.0's table) -- the records, the CPU tables BuildTessyTables_ fills beside the mega layout,
// their GPU copies, the upload and the CPU heap of their SRVs. Diff 1 of 3: the records and the state, moved verbatim;
// ShadowGpuData's methods still reach the state as `tessyTables_.tessyX_`.

#include <cstdint>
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
};
