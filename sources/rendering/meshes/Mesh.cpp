#include "rendering/meshes/Mesh.h"
#include "core/Helpers.h"
#include "rhi/UploadManager.h"
#include "rhi/GpuAlloc.h"
#include "rhi/CommandListBindState.h"
#include "rendering/core/RenderStats.h"
#include "rendering/meshes/LodSelect.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <functional>
#include <unordered_map>

using namespace DirectX;

// Flexible upload for an arbitrary format
void Mesh::CreateGPUFlexible(ID3D12Device* device,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive,
    const void* vertices, UINT vertexCount, UINT vertexStride,
    const void* indices, UINT indexCount,
    DXGI_FORMAT indexFormat)
{
    indexCount_ = indexCount;
    vertexStride_ = vertexStride;
    indexFormat_ = indexFormat;

    raycastPositions_.clear();
    raycastIndices_.clear();

    // Default single submesh spanning the whole buffer (material slot 0). CreateGPU_PNTUV may
    // replace this with a multi-material table; every other caller keeps the single submesh.
    submeshes_ = { Submesh{ 0u, indexCount, 0u } };

    bounds_.Reset();
    boundingSphereRadius_ = 0.0f;

    UploadManager up(device, uploadCmdList);

    // VB. Left in COMMON (not VERTEX_AND_CONSTANT_BUFFER): buffers decay to COMMON after every
    // ExecuteCommandLists regardless, and all readers (IA binds, RT BLAS builds, the Rung-2
    // mega-buffer copy) implicitly promote from COMMON — so COMMON is the one initial state every
    // consumer can start from without a barrier (needed by the mega-buffer's copy-source promotion).
    const UINT vbSize = vertexStride_ * vertexCount;
    vertexBuffer_ = up.CreateBufferWithData(vertices, vbSize, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COMMON, MemTag::Mesh, L"Mesh.VB");
    vertexBufferView_.BufferLocation = vertexBuffer_->GetGPUVirtualAddress();
    vertexBufferView_.StrideInBytes = vertexStride_;
    vertexBufferView_.SizeInBytes = vbSize;

    // Index buffer (supports 16/32-bit indices)
    UINT ibSize = 0;
    if (indexFormat_ == DXGI_FORMAT_R16_UINT) {
        ibSize = sizeof(uint16_t) * indexCount_;
    }
    else {
        ibSize = sizeof(uint32_t) * indexCount_;
    }

    indexBuffer_ = up.CreateBufferWithData(indices, ibSize, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COMMON, MemTag::Mesh, L"Mesh.IB"); // see VB note: COMMON + implicit promotion for every reader
    indexBufferView_.BufferLocation = indexBuffer_->GetGPUVirtualAddress();
    indexBufferView_.SizeInBytes = ibSize;
    indexBufferView_.Format = indexFormat_;

    up.StealKeepAlive(uploadKeepAlive);
}

// Batch path for the new format plus TBN generation
void Mesh::CreateGPU_PNTUV(ID3D12Device* device,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive,
    std::vector<VertexPNTUV>& verts,
    const uint32_t* indices, UINT indexCount,
    bool generateTangentSpace,
    const std::vector<Submesh>* submeshes)
{
    if (generateTangentSpace) {
        GenerateNormalsTangents(verts, indices, indexCount);
    }

    CreateGPUFlexible(device, uploadCmdList, uploadKeepAlive,
        verts.data(), (UINT)verts.size(), sizeof(VertexPNTUV),
        indices, indexCount, DXGI_FORMAT_R32_UINT);

    // Override the default single submesh with the caller's multi-material table (B2 glTF path).
    if (submeshes && !submeshes->empty()) {
        submeshes_ = *submeshes;
    }

    AABB bounds = AABB::Empty();
    for (const auto& vert : verts)
    {
        bounds.Expand(Math::float3(vert.position.x, vert.position.y, vert.position.z));
    }
    bounds_ = bounds;

    // W7.4: the wind bake stores the along-limb scale in COLOR_0.a as a fraction of the bbox
    // diagonal (0 = the mesh was never baked). Recovering it here gives the shader the metres it
    // needs to bound a leaf's streaming by the leaf's own length. It is one constant for the whole
    // mesh, so the first baked vertex is enough.
    windLeafScale_ = 0.0f;
    if (bounds_.IsValid())
    {
        const Math::float3 ext = bounds_.GetMax() - bounds_.GetMin();
        const float diagonal = std::sqrt(ext.x * ext.x + ext.y * ext.y + ext.z * ext.z);
        for (const VertexPNTUV& vert : verts)
        {
            const uint32_t a = vert.color >> 24;
            if (a != 0u)
            {
                windLeafScale_ = (static_cast<float>(a - 1u) / 254.0f) * diagonal;
                break;
            }
        }
    }

    if (bounds_.IsValid())
    {
        const Math::float3 center = bounds_.GetCenter();
        float maxRadiusSq = 0.0f;
        for (const VertexPNTUV& vert : verts)
        {
            const Math::float3 offset =
                Math::float3(vert.position.x, vert.position.y, vert.position.z) - center;
            maxRadiusSq = std::max(maxRadiusSq, offset.Dot(offset));
        }
        boundingSphereRadius_ = std::sqrt(maxRadiusSq);
    }

    if constexpr (render::kMeshRaycastCopy)
    {
        raycastPositions_.reserve(verts.size());
        for (const VertexPNTUV& vert : verts)
        {
            raycastPositions_.emplace_back(vert.position.x, vert.position.y, vert.position.z);
        }
        if (indices && indexCount >= 3)
        {
            raycastIndices_.assign(indices, indices + indexCount);
        }
    }
}

void Mesh::MarkChunkedSubmeshes(const std::vector<VertexPNTUV>& verts,
    const uint32_t* indices, UINT indexCount)
{
    // One mesh-local box per LOD0 submesh. A chunk's coarser LODs simplify only its INTERIOR
    // (meshopt_SimplifyLockBorder pins every seam vertex), so the LOD0 box bounds every LOD of the
    // same chunk and one table serves all of them.
    submeshBounds_.assign(submeshes_.size(), AABB::Empty());
    if (indices)
    {
        for (size_t s = 0; s < submeshes_.size(); ++s)
        {
            const Submesh& sub = submeshes_[s];
            const uint64_t end = static_cast<uint64_t>(sub.indexOffset) + sub.indexCount;
            if (end > indexCount) { continue; } // malformed table -> leave this slot invalid
            AABB box = AABB::Empty();
            for (uint32_t i = sub.indexOffset; i < end; ++i)
            {
                const uint32_t v = indices[i];
                if (v >= verts.size()) { continue; }
                box.Expand(Math::float3(verts[v].position.x, verts[v].position.y, verts[v].position.z));
            }
            submeshBounds_[s] = box;
        }
    }
    // Set even when a box came out invalid: the shadow path falls back to the object's bounds for
    // that one slot, which is conservative — silently reverting the WHOLE mesh to shared bounds
    // would instead hide the failure behind a performance cliff.
    chunkedSubmeshes_ = true;
}

// The editor's narrow phase (render::kMeshRaycastCopy: without the copy there are no triangles and it finds nothing).
bool Mesh::RaycastLocal(const Math::float3& origin, const Math::float3& direction,
    float* outDistance) const
{
    float bestDistance = FLT_MAX;
    if (outDistance)
    {
        *outDistance = bestDistance;
    }
    if (!HasRaycastTriangles() || direction.Dot(direction) < 1.0e-16f)
    {
        return false;
    }

    constexpr float kDeterminantEpsilon = 1.0e-8f;
    constexpr float kBarycentricEpsilon = 1.0e-6f;
    for (size_t i = 0; i + 2 < raycastIndices_.size(); i += 3)
    {
        const uint32_t i0 = raycastIndices_[i];
        const uint32_t i1 = raycastIndices_[i + 1];
        const uint32_t i2 = raycastIndices_[i + 2];
        if (i0 >= raycastPositions_.size() ||
            i1 >= raycastPositions_.size() ||
            i2 >= raycastPositions_.size())
        {
            continue;
        }

        const Math::float3& v0 = raycastPositions_[i0];
        const Math::float3 edge1 = raycastPositions_[i1] - v0;
        const Math::float3 edge2 = raycastPositions_[i2] - v0;
        const Math::float3 p = direction.Cross(edge2);
        const float determinant = edge1.Dot(p);
        if (std::fabs(determinant) < kDeterminantEpsilon)
        {
            continue;
        }

        const float inverseDeterminant = 1.0f / determinant;
        const Math::float3 fromV0 = origin - v0;
        const float u = fromV0.Dot(p) * inverseDeterminant;
        if (u < -kBarycentricEpsilon || u > 1.0f + kBarycentricEpsilon)
        {
            continue;
        }

        const Math::float3 q = fromV0.Cross(edge1);
        const float v = direction.Dot(q) * inverseDeterminant;
        if (v < -kBarycentricEpsilon || u + v > 1.0f + kBarycentricEpsilon)
        {
            continue;
        }

        const float distance = edge2.Dot(q) * inverseDeterminant;
        if (distance >= 0.0f && distance < bestDistance)
        {
            bestDistance = distance;
        }
    }

    if (bestDistance == FLT_MAX)
    {
        return false;
    }
    if (outDistance)
    {
        *outDistance = bestDistance;
    }
    return true;
}

UINT Mesh::ResolveRuntimeLod(UINT lod) const {
    if (!render::g_lodEnabled) { return 0u; }
    if (render::g_forcedLod >= 0) { return static_cast<UINT>(render::g_forcedLod); }
    return lod;
}

Mesh::LodDrawInfo Mesh::GetLodDrawInfo(UINT lod) const {
    LodDrawInfo info;
    info.vertexBufferView = vertexBufferView_; // all LODs share the base vertex buffer
    if (lod == 0 || extraLods_.empty()) {
        info.indexBufferView = indexBufferView_;
        info.indexCount = indexCount_;
        info.submeshes = &submeshes_;
        return info;
    }

    const UINT idx = std::min(lod - 1u, static_cast<UINT>(extraLods_.size()) - 1u);
    info.indexBufferView = extraLods_[idx].indexBufferView;
    info.indexCount = extraLods_[idx].indexCount;
    info.submeshes = &extraLods_[idx].submeshes;
    return info;
}

void Mesh::AddLod(ID3D12Device* device, ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive,
    const uint32_t* indices, UINT indexCount,
    const std::vector<Submesh>& submeshes,
    float geometricError) {
    if (!indices || indexCount == 0) { return; }
    UploadManager up(device, uploadCmdList);
    LodLevel lod;
    const UINT ibSize = sizeof(uint32_t) * indexCount;
    // COMMON (not INDEX_BUFFER) so every reader reaches its state via implicit promotion — mirrors
    // the base index buffer (see CreateGPUFlexible). The IA bind promotes COMMON->INDEX_BUFFER, and
    // the shadow LOD mega-buffer copy promotes COMMON->COPY_SOURCE; a resource created in
    // INDEX_BUFFER would fail that copy's implicit promotion (GPU-validation resource-state error).
    lod.indexBuffer = up.CreateBufferWithData(indices, ibSize, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COMMON, MemTag::Mesh, L"Mesh.LodIB");
    lod.indexBufferView.BufferLocation = lod.indexBuffer->GetGPUVirtualAddress();
    lod.indexBufferView.SizeInBytes = ibSize;
    lod.indexBufferView.Format = DXGI_FORMAT_R32_UINT;
    lod.indexCount = indexCount;
    lod.submeshes = submeshes.empty() ? std::vector<Submesh>{ Submesh{ 0u, indexCount, 0u } } : submeshes;
    lod.error = geometricError;
    extraLods_.push_back(std::move(lod));
    up.StealKeepAlive(uploadKeepAlive);
}

void Mesh::GetLodScreenSizes(float pixelError, float (&out)[render::kLodScreenSizes]) const
{
    // A level with no measured error (0: a pre-error bake, or foliage LOD3, which the leaf prune builds
    // without a meshopt error) takes UE's 0.75^i fallback, held below its predecessor by the coherence
    // rule -- exactly what UE does for a level it has no MaxDeviation for.
    float deviation[render::kLodScreenSizes] = {};
    const UINT count = std::min<UINT>(GetLodCount(), render::kLodScreenSizes);
    for (UINT i = 1; i < count; ++i) { deviation[i] = extraLods_[i - 1u].error; }
    render::AutoLodScreenSizes(deviation, count, boundingSphereRadius_, pixelError * lodPixelErrorScale_, out);
}

const std::vector<Mesh::Submesh>& Mesh::SubmeshesForLod(UINT lod) const {
    return *GetLodDrawInfo(ResolveRuntimeLod(lod)).submeshes;
}

const std::vector<Mesh::Cluster>& Mesh::GetClusters(UINT lod) const {
    static const std::vector<Cluster> kNone;
    if (clusters_.empty()) { return kNone; }
    const UINT l = std::min(ClampExplicitLod(lod), static_cast<UINT>(clusters_.size()) - 1u);
    return clusters_[l];
}

size_t Mesh::GetClusterCount() const {
    size_t n = 0;
    for (const std::vector<Cluster>& c : clusters_) { n += c.size(); }
    return n;
}

const Mesh::ClusterLocalTables& Mesh::GetClusterLocal(UINT lod) const {
    static const ClusterLocalTables kNone;
    if (clusterLocal_.empty()) { return kNone; }
    const UINT l = std::min(ClampExplicitLod(lod), static_cast<UINT>(clusterLocal_.size()) - 1u);
    return clusterLocal_[l];
}

void Mesh::SetClusters(std::vector<std::vector<Cluster>> perLod, const std::vector<const std::vector<uint32_t>*>& lodIndices) {
    clusters_.clear();
    clusterLocal_.clear();
    if (perLod.size() != GetLodCount() || lodIndices.size() != perLod.size()) { return; }
    std::vector<ClusterLocalTables> local(perLod.size());
    for (UINT l = 0; l < perLod.size(); ++l) {
        const std::vector<uint32_t>* idx = lodIndices[l];
        if (!idx || idx->size() != GetLodIndexCount(l) || !BuildClusterLocal(perLod[l], *idx, local[l])) { return; }
    }
    clusters_ = std::move(perLod);
    clusterLocal_ = std::move(local);
}

bool Mesh::SetDag(ID3D12Device* device, ID3D12GraphicsCommandList* uploadCmdList,
                  std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive, Dag dag) {
    dag_ = {};
    dagLocal_ = {};
    dagIndexBuffer_.Reset();
    dagIndexCount_ = 0;
    if (!device || !uploadCmdList || dag.clusters.empty() || dag.lod.size() != dag.clusters.size() || dag.indices.empty()) {
        return false;
    }
    ClusterLocalTables local;
    if (!BuildClusterLocal(dag.clusters, dag.indices, local)) { return false; } // N6's meshlets, the same builder
    UploadManager up(device, uploadCmdList);
    const UINT ibSize = static_cast<UINT>(sizeof(uint32_t) * dag.indices.size());
    // COMMON, as AddLod's: the mega IB copy promotes it to COPY_SOURCE.
    dagIndexBuffer_ = up.CreateBufferWithData(dag.indices.data(), ibSize, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COMMON, MemTag::Mesh, L"Mesh.DagIB");
    up.StealKeepAlive(uploadKeepAlive);
    if (!dagIndexBuffer_) { return false; }
    dagIndexCount_ = static_cast<UINT>(dag.indices.size());
    dag.indices.clear();
    dag.indices.shrink_to_fit(); // the GPU holds them; the meshlet tables hold what the mesh shader needs
    dag_ = std::move(dag);
    dagLocal_ = std::move(local);
    return true;
}

// Each cluster cut into meshlets: its triangles in order, a new meshlet whenever the next triangle would take the
// current one past kMeshletMaxVerts unique vertices (the builder's spatial order keeps neighbours together: a regular
// mesh's cluster makes about two meshlets, a leaf card's about four). Fails (the mesh then stays classic) unless the
// clusters cover the index buffer exactly.
bool Mesh::BuildClusterLocal(const std::vector<Cluster>& clusters, const std::vector<uint32_t>& idx, ClusterLocalTables& t) {
    t = {};
    uint64_t tris = 0;
    for (const Cluster& c : clusters) {
        if (static_cast<uint64_t>(c.firstIndex) + c.triCount * 3ull > idx.size()) { return false; }
        tris += c.triCount;
    }
    if (tris * 3u != idx.size()) { return false; }
    t.clusters.reserve(clusters.size());
    t.tris.reserve(static_cast<size_t>(tris));
    std::vector<uint32_t> seen;
    std::unordered_map<uint32_t, uint32_t> localOf;
    localOf.reserve(kMeshletMaxVerts * 2u);
    ClusterMeshlet m;
    const auto close = [&]() {
        m.vertOffset = static_cast<uint32_t>(t.verts.size());
        m.vertCount = static_cast<uint32_t>(seen.size());
        t.verts.insert(t.verts.end(), seen.begin(), seen.end());
        t.meshlets.push_back(m);
        seen.clear();
        localOf.clear();
    };
    for (const Cluster& c : clusters) {
        ClusterLocal cl;
        cl.firstMeshlet = static_cast<uint32_t>(t.meshlets.size());
        m = {};
        m.triOffset = static_cast<uint32_t>(t.tris.size());
        for (uint32_t k = 0; k < c.triCount; ++k) {
            const uint32_t* corners = &idx[c.firstIndex + k * 3u];
            uint32_t fresh = 0;
            for (uint32_t corner = 0; corner < 3; ++corner) {
                const bool repeat = (corner > 0 && corners[corner] == corners[0]) || (corner > 1 && corners[corner] == corners[1]);
                fresh += (!repeat && localOf.find(corners[corner]) == localOf.end()) ? 1u : 0u;
            }
            if (m.triCount > 0 && seen.size() + fresh > kMeshletMaxVerts) {
                close();
                m = {};
                m.triOffset = static_cast<uint32_t>(t.tris.size());
            }
            uint32_t packed = 0;
            for (uint32_t corner = 0; corner < 3; ++corner) {
                const auto ins = localOf.emplace(corners[corner], static_cast<uint32_t>(seen.size()));
                if (ins.second) { seen.push_back(corners[corner]); }
                packed |= (ins.first->second & 0xFFu) << (corner * 8u);
            }
            t.tris.push_back(packed);
            ++m.triCount;
        }
        if (m.triCount > 0) { close(); }
        cl.meshletCount = static_cast<uint32_t>(t.meshlets.size()) - cl.firstMeshlet;
        t.clusters.push_back(cl);
    }
    return true;
}

// Step 3: skip redundant IA binds when this mesh's buffers/topology already match the
// per-command-list bind cache (e.g. a sorted run of the same mesh). IA state persists on
// the command list and is unaffected by root-signature changes.
void Mesh::BindIA(ID3D12GraphicsCommandList* cmdList,
    const D3D12_VERTEX_BUFFER_VIEW& vbv, const D3D12_INDEX_BUFFER_VIEW& ibv) const {
    render::CommandListBindState& cache = render::g_clBindState;
    const bool batch = render::g_bindBatchingEnabled;
    if (!batch || cache.vb != vbv.BufferLocation) {
        cmdList->IASetVertexBuffers(0, 1, &vbv);
        if (batch) { cache.vb = vbv.BufferLocation; }
    }
    if (!batch || cache.ib != ibv.BufferLocation) {
        cmdList->IASetIndexBuffer(&ibv);
        if (batch) { cache.ib = ibv.BufferLocation; }
    }
    if (!batch || cache.topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (batch) { cache.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; }
    }
}

void Mesh::Draw(ID3D12GraphicsCommandList* cmdList, UINT lod) const {
    const LodDrawInfo info = GetLodDrawInfo(ResolveRuntimeLod(lod));
    BindIA(cmdList, info.vertexBufferView, info.indexBufferView);
    cmdList->DrawIndexedInstanced(info.indexCount, 1, 0, 0, 0);
    render::g_renderStats.AddDraw(info.indexCount, 1);
}

void Mesh::DrawSubmesh(ID3D12GraphicsCommandList* cmdList, UINT submeshOrdinal, UINT lod) const {
    const LodDrawInfo info = GetLodDrawInfo(ResolveRuntimeLod(lod));
    const std::vector<Submesh>& subs = *info.submeshes;
    if (submeshOrdinal >= subs.size()) { return; }
    const Submesh& s = subs[submeshOrdinal];
    BindIA(cmdList, info.vertexBufferView, info.indexBufferView);
    cmdList->DrawIndexedInstanced(s.indexCount, 1, s.indexOffset, 0, 0);
    render::g_renderStats.AddDraw(s.indexCount, 1);
}

void Mesh::DrawSubmeshInstanced(ID3D12GraphicsCommandList* cmdList, UINT submeshOrdinal,
    UINT instanceCount, UINT lod) const {
    const LodDrawInfo info = GetLodDrawInfo(ResolveRuntimeLod(lod));
    const std::vector<Submesh>& subs = *info.submeshes;
    if (submeshOrdinal >= subs.size()) { return; }
    const Submesh& s = subs[submeshOrdinal];
    BindIA(cmdList, info.vertexBufferView, info.indexBufferView);
    cmdList->DrawIndexedInstanced(s.indexCount, instanceCount, s.indexOffset, 0, 0);
    render::g_renderStats.AddDraw(s.indexCount, instanceCount);
}

void Mesh::DrawInstanced(ID3D12GraphicsCommandList* cmdList, UINT instanceCount, UINT lod) const {
    const LodDrawInfo info = GetLodDrawInfo(ResolveRuntimeLod(lod));
    BindIA(cmdList, info.vertexBufferView, info.indexBufferView);
    cmdList->DrawIndexedInstanced(info.indexCount, instanceCount, 0, 0, 0);
    render::g_renderStats.AddDraw(info.indexCount, instanceCount);
}

// ====== Normal and tangent generation ======
static inline XMVECTOR SafeNormalize(XMVECTOR v) {
    const float eps = 1e-6f;
    XMFLOAT3 f; XMStoreFloat3(&f, v);
    float len2 = f.x * f.x + f.y * f.y + f.z * f.z;
    if (len2 < eps) {
        return XMVectorSet(0, 1, 0, 0);
    }
    return XMVector3Normalize(v);
}

void Mesh::GenerateNormalsTangents(std::vector<VertexPNTUV>& verts,
    const uint32_t* indices, UINT indexCount)
{
    const UINT vcount = (UINT)verts.size();
    std::vector<XMFLOAT3> accN(vcount, XMFLOAT3{ 0,0,0 });
    std::vector<XMFLOAT3> accT(vcount, XMFLOAT3{ 0,0,0 });
    std::vector<XMFLOAT3> accB(vcount, XMFLOAT3{ 0,0,0 });

    // 1) Accumulate per triangle
    for (UINT i = 0; i < indexCount; i += 3) {
        uint32_t i0 = indices[i + 0];
        uint32_t i1 = indices[i + 1];
        uint32_t i2 = indices[i + 2];

        const XMFLOAT3& p0 = verts[i0].position;
        const XMFLOAT3& p1 = verts[i1].position;
        const XMFLOAT3& p2 = verts[i2].position;

        const XMFLOAT2& w0 = verts[i0].uv;
        const XMFLOAT2& w1 = verts[i1].uv;
        const XMFLOAT2& w2 = verts[i2].uv;

        XMVECTOR P0 = XMLoadFloat3(&p0);
        XMVECTOR P1 = XMLoadFloat3(&p1);
        XMVECTOR P2 = XMLoadFloat3(&p2);
        XMVECTOR e1 = XMVectorSubtract(P1, P0);
        XMVECTOR e2 = XMVectorSubtract(P2, P0);

        float du1 = w1.x - w0.x;
        float dv1 = w1.y - w0.y;
        float du2 = w2.x - w0.x;
        float dv2 = w2.y - w0.y;
        float r = (du1 * dv2 - du2 * dv1);
        if (fabsf(r) < 1e-8f) {
            r = 1.0f;
        }
        else {
            r = 1.0f / r;
        }

        XMVECTOR T = XMVectorScale(XMVectorSubtract(XMVectorScale(e1, dv2), XMVectorScale(e2, dv1)), r);
        XMVECTOR B = XMVectorScale(XMVectorSubtract(XMVectorScale(e2, du1), XMVectorScale(e1, du2)), r);
        XMVECTOR N = XMVector3Normalize(XMVector3Cross(e1, e2));

        auto add3 = [](XMFLOAT3& a, XMVECTOR v) {
            XMFLOAT3 t; XMStoreFloat3(&t, v);
            a.x += t.x; a.y += t.y; a.z += t.z;
            };
        // ANGLE-weighted normals: each face contributes in proportion to the interior angle it
        // occupies AT that vertex. The obvious alternative -- adding the same normalized face
        // normal to all three corners -- weights by TRIANGLE COUNT, so wherever a fan is denser on
        // one side (which is everywhere on an irregular or simplified mesh) the normal is pulled
        // toward whichever side happens to have more triangles rather than toward the actual
        // surface. Angle weighting is the one common scheme that does not depend on how the
        // surface was triangulated, so re-triangulating a region leaves its shading alone.
        // (Area weighting -- accumulating the UNNORMALIZED cross product, which is what
        // tools/gen_island.py does -- is the other reasonable choice; it is triangulation-dependent
        // but biased toward large faces rather than numerous ones.)
        auto cornerAngle = [](XMVECTOR at, XMVECTOR b, XMVECTOR c) {
            XMVECTOR u = XMVector3Normalize(XMVectorSubtract(b, at));
            XMVECTOR v = XMVector3Normalize(XMVectorSubtract(c, at));
            float d = XMVectorGetX(XMVector3Dot(u, v));
            d = d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d);
            return acosf(d);
            };
        const float a0 = cornerAngle(P0, P1, P2);
        const float a1 = cornerAngle(P1, P2, P0);
        const float a2 = cornerAngle(P2, P0, P1);
        // A degenerate triangle has no meaningful angles; contributing NaN here would poison every
        // vertex of its fan, so it simply does not vote.
        if (std::isfinite(a0) && std::isfinite(a1) && std::isfinite(a2)) {
            add3(accN[i0], XMVectorScale(N, a0));
            add3(accN[i1], XMVectorScale(N, a1));
            add3(accN[i2], XMVectorScale(N, a2));
        }
        add3(accT[i0], T); add3(accT[i1], T); add3(accT[i2], T);
        add3(accB[i0], B); add3(accB[i1], B); add3(accB[i2], B);
    }

    // 2) Normalize and orthogonalize; tangent.w = sign(bitangent)
    for (UINT i = 0; i < vcount; ++i) {
        XMVECTOR n = SafeNormalize(XMLoadFloat3(&accN[i]));
        XMVECTOR t = SafeNormalize(XMLoadFloat3(&accT[i]));
        XMVECTOR b = SafeNormalize(XMLoadFloat3(&accB[i]));

        // If the source data already provided a normal, prefer it
        if (verts[i].normal.x != 0 || verts[i].normal.y != 0 || verts[i].normal.z != 0) {
            n = SafeNormalize(XMLoadFloat3(&verts[i].normal));
        }

        // Gram-Schmidt: t = normalize(t - n * dot(n,t))
        XMVECTOR tGS = SafeNormalize(XMVectorSubtract(t, XMVectorScale(n, XMVectorGetX(XMVector3Dot(n, t)))));
        // handedness = sign( dot( cross(n,tGS), b ) )
        float sign = XMVectorGetX(XMVector3Dot(XMVector3Cross(n, tGS), b)) < 0.0f ? -1.0f : +1.0f;

        XMStoreFloat3(&verts[i].normal, n);
        XMFLOAT4 tan;
        XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&tan), tGS);
        tan.w = sign;
        verts[i].tangent = tan;
    }
}
