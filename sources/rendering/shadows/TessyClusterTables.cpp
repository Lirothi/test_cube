// TessyClusterTables: Tessy's cluster tables -- Build beside the mega layout, Upload into DEFAULT-heap buffers with
// their SRVs. (Architecture plan R8.3 split them out of ShadowGpuData's definition into ShadowGpuData_Tessy.cpp;
// R19.2a made them a type of their own.)
#include "rendering/shadows/TessyClusterTables.h"

#include "core/logging/Log.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include "core/task/TaskSystem.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/math/Frustum.h"
#include "materials/MaterialData.h" // C2: per-slot alphaMask/alphaCutoff/albedo for masked shadows
#include "rendering/core/Renderer.h"
#include "rendering/core/GpuIdlePoint.h" // R8.1: UpdateForFrame's rebuild waits through the frame's one idle point
#include "rendering/core/RenderGraph.h" // PrepareCullPass takes a RenderGraphPassContext&
#include "rendering/core/ComputeDispatch.h"
#include "rhi/CommandListBindState.h" // A6: the merged draws bypass the bind cache
#include "rendering/core/RasterSettings.h"       // A6: raster.bindless gates the merged path
#include "rhi/Device.h"       // GbvEnabled: GBV takes the per-group path (id=1044)
#include "rhi/GpuAlloc.h"
#include "rhi/DeferredRelease.h"      // R16.9: an outgrown ring, the old mega buffers
#include <chrono>                                // A6: the throttled readout
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::g_shadowLodBias + ShadowTierBaseLod (per-view LOD)
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kNumCascades / kNumClipmapLevels (view tiers)
#include "rendering/lighting/LightManager.h"
#include "rendering/renderables/GBufferRenderable.h" // C2: per-slot MaterialData accessor
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/IInstanceable.h"
#include "rendering/renderables/InstanceTypes.h" // Tessy N5: MaterialSurfaceParamsGpu by mesh group
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N4: tessy::g_atlas
#include "rendering/wind/WindState.h" // W8: g_windFadeStart/End (distance-fade mover re-check)
#include "shaders/shared/shadow_cull.h" // ShadowCullCB's fields, once (R5.3)
#include "shaders/shared/tessy_atlas_cull.h" // AtlasCullCB's fields, once (R5.3)

// Tessy N2: per virtual group (group x shadow LOD) the clusters of exactly the index range the classic
// args draw -- the group's submesh in that LOD, mega-absolute (the mega block's lodBase + the cluster's
// LOD-relative start). The submesh range comes from the EXPLICIT LOD's table (GetLodDrawInfo), as the
// clusters do: SubmeshesForLod applies the runtime LOD overrides, which the clusters know nothing of.
// GI groups draw their whole LOD0. Duplicated LODs (a mesh with fewer than kMaxShadowLods) share a range.
void TessyClusterTables::Build(const std::unordered_map<const Mesh*, std::string>& meshPath, const BuildInputs& in)
{
    tessyClusterCpu_.clear();
    tessyMeshletsCpu_.clear();
    tessyVertsCpu_.clear();
    tessyTrisCpu_.clear();
    tessyVgCpu_.assign(static_cast<size_t>(in.numMeshGroups) * render::kMaxShadowLods, DirectX::XMUINT2{ 0u, 0u });
    tessyGroupsWith_ = tessyGroupsTotal_ = 0;
    tessyClusterLodCpu_.clear();
    tessyDagGroupCpu_.assign(in.numMeshGroups, DirectX::XMUINT4{ 0u, 0u, 0u, 0u });
    tessyDagSphereCpu_.assign(in.numMeshGroups, DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f });
    tessyDagLevelCpu_.clear();
    tessyDagGroups_ = tessyDagClusters_ = 0;
    if (!in.megaWanted || in.numMeshGroups == 0) { return; }
    std::vector<std::string> without; // asset paths whose groups stay classic
    for (std::uint32_t g = 0; g < in.numMeshGroups; ++g)
    {
        const Mesh* m = (g < in.groupMesh.size()) ? in.groupMesh[g] : nullptr;
        if (!m) { continue; }
        const bool isStatic = g < in.numStaticGroups;
        if (isStatic && in.glassOnly(g)) { continue; } // draws nothing anyway
        if (isStatic) { ++tessyGroupsTotal_; }
        if (!m->HasClusters())
        {
            if (isStatic)
            {
                const auto it = meshPath.find(m);
                const std::string name = (it != meshPath.end() && !it->second.empty()) ? it->second : std::string("(unnamed mesh)");
                if (std::find(without.begin(), without.end(), name) == without.end()) { without.push_back(name); }
            }
            continue;
        }
        // The submesh ordinal of a static group: a mesh's groups are consecutive from its first one.
        std::uint32_t sOrd = 0;
        if (isStatic) { while (sOrd < g && in.groupMesh[g - sOrd - 1u] == m) { ++sOrd; } }
        UINT prevLod = ~0u;
        DirectX::XMUINT2 prevRange{ 0u, 0u };
        for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
        {
            const UINT lod = isStatic ? m->ClampExplicitLod(L) : 0u;
            const size_t vg = static_cast<size_t>(g) * render::kMaxShadowLods + L;
            if (lod == prevLod) { tessyVgCpu_[vg] = prevRange; continue; }
            const size_t o = vg * 4u;
            const std::uint32_t lodBase = in.groupLodMega[o + 0] - in.groupLodMega[o + 1]; // this LOD's IB in the mega IB
            const Mesh::LodDrawInfo info = m->GetLodDrawInfo(lod);
            std::uint32_t lo = 0u, hi = info.indexCount;
            if (isStatic && info.submeshes && sOrd < info.submeshes->size())
            {
                lo = (*info.submeshes)[sOrd].indexOffset;
                hi = lo + (*info.submeshes)[sOrd].indexCount;
            }
            const std::uint32_t first = static_cast<std::uint32_t>(tessyClusterCpu_.size());
            const std::vector<Mesh::Cluster>& clusters = m->GetClusters(lod);
            const Mesh::ClusterLocalTables& local = m->GetClusterLocal(lod); // N6: parallel to `clusters`
            const bool hasLocal = local.clusters.size() == clusters.size();
            for (size_t ci = 0; ci < clusters.size(); ++ci)
            {
                const Mesh::Cluster& c = clusters[ci];
                if (c.firstIndex < lo || c.firstIndex >= hi) { continue; }
                TessyCluster t{};
                t.firstIndex = lodBase + c.firstIndex;
                t.triCount = c.triCount;
                t.windAlongMax = c.windAlongMax;
                t.windLeafMax = c.windLeafMax;
                t.center = Math::float3(c.boxCenter);
                t.extent = Math::float3(c.boxExtent);
                t.radius = c.sphere.w;
                if (hasLocal) // N6: its meshlets, their vertex lists and triangles copied per range (shared LODs share them)
                {
                    const Mesh::ClusterLocal& cl = local.clusters[ci];
                    t.firstMeshlet = static_cast<std::uint32_t>(tessyMeshletsCpu_.size());
                    t.meshletCount = cl.meshletCount;
                    for (std::uint32_t s = 0; s < cl.meshletCount; ++s)
                    {
                        const Mesh::ClusterMeshlet& m = local.meshlets[cl.firstMeshlet + s];
                        tessyMeshletsCpu_.push_back(TessyMeshlet{ static_cast<std::uint32_t>(tessyVertsCpu_.size()), m.vertCount,
                                                                  static_cast<std::uint32_t>(tessyTrisCpu_.size()), m.triCount });
                        tessyVertsCpu_.insert(tessyVertsCpu_.end(), local.verts.begin() + m.vertOffset,
                                              local.verts.begin() + m.vertOffset + m.vertCount);
                        tessyTrisCpu_.insert(tessyTrisCpu_.end(), local.tris.begin() + m.triOffset,
                                             local.tris.begin() + m.triOffset + m.triCount);
                    }
                }
                tessyClusterCpu_.push_back(t);
                tessyClusterLodCpu_.push_back(TessyClusterLod{}); // N7: a discrete LOD's cluster has no DAG record
            }
            prevLod = lod;
            prevRange = DirectX::XMUINT2{ first, static_cast<std::uint32_t>(tessyClusterCpu_.size()) - first };
            tessyVgCpu_[vg] = prevRange;
        }
        // N7: the group's submesh in the mesh's cluster DAG -- its clusters (mega-absolute, after the mesh's LODs in the
        // mega IB), their meshlets and LOD records, and its levels.
        const auto dagBase = in.dagBase.find(m);
        if (isStatic && m->HasDag() && dagBase != in.dagBase.end() && sOrd < m->GetDag().submeshes.size())
        {
            const Mesh::Dag& dag = m->GetDag();
            const Mesh::ClusterLocalTables& local = m->GetDagLocal();
            const bool hasLocal = local.clusters.size() == dag.clusters.size();
            const Mesh::DagSubmesh& ds = dag.submeshes[sOrd];
            const std::uint32_t first = static_cast<std::uint32_t>(tessyClusterCpu_.size());
            const std::uint32_t firstLevel = static_cast<std::uint32_t>(tessyDagLevelCpu_.size());
            // The asset's share of the frame's pixel error (mesh.json "lodPixelErrorScale"): every cut reads error x K over
            // the distance, so dividing the errors here is that pixel error times the share -- the camera's, the pages',
            // the atlases' and the level band's alike, the same factor on a cluster and its parent. A root's FLT_MAX stays.
            const float errorGain = 1.0f / m->GetLodPixelErrorScale();
            const auto gained = [errorGain](float e) { return e < FLT_MAX * 0.5f ? e * errorGain : e; };
            for (std::uint32_t k = 0; k < ds.levelCount; ++k)
            {
                const Mesh::DagLevel& l = dag.levels[ds.firstLevel + k];
                const float minLod = gained(l.minLodError);
                const float maxParent = gained(l.maxParentError);
                std::uint32_t lo, hi;
                std::memcpy(&lo, &minLod, 4);
                std::memcpy(&hi, &maxParent, 4);
                tessyDagLevelCpu_.push_back(DirectX::XMUINT4{ first + (l.firstCluster - ds.firstCluster), l.clusterCount, lo, hi });
            }
            for (std::uint32_t ci = ds.firstCluster; ci < ds.firstCluster + ds.clusterCount; ++ci)
            {
                const Mesh::Cluster& c = dag.clusters[ci];
                TessyCluster t{};
                t.firstIndex = dagBase->second + c.firstIndex;
                t.triCount = c.triCount;
                t.windAlongMax = c.windAlongMax;
                t.windLeafMax = c.windLeafMax;
                t.center = Math::float3(c.boxCenter);
                t.extent = Math::float3(c.boxExtent);
                t.radius = c.sphere.w;
                if (hasLocal)
                {
                    const Mesh::ClusterLocal& cl = local.clusters[ci];
                    t.firstMeshlet = static_cast<std::uint32_t>(tessyMeshletsCpu_.size());
                    t.meshletCount = cl.meshletCount;
                    for (std::uint32_t s = 0; s < cl.meshletCount; ++s)
                    {
                        const Mesh::ClusterMeshlet& ml = local.meshlets[cl.firstMeshlet + s];
                        tessyMeshletsCpu_.push_back(TessyMeshlet{ static_cast<std::uint32_t>(tessyVertsCpu_.size()), ml.vertCount,
                                                                  static_cast<std::uint32_t>(tessyTrisCpu_.size()), ml.triCount });
                        tessyVertsCpu_.insert(tessyVertsCpu_.end(), local.verts.begin() + ml.vertOffset,
                                              local.verts.begin() + ml.vertOffset + ml.vertCount);
                        tessyTrisCpu_.insert(tessyTrisCpu_.end(), local.tris.begin() + ml.triOffset,
                                             local.tris.begin() + ml.triOffset + ml.triCount);
                    }
                }
                tessyClusterCpu_.push_back(t);
                static_assert(sizeof(TessyClusterLod) == sizeof(Mesh::ClusterLod), "the mirror of Mesh::ClusterLod");
                Mesh::ClusterLod scaled = dag.lod[ci];
                scaled.lodError = gained(scaled.lodError);
                scaled.parentError = gained(scaled.parentError);
                TessyClusterLod lod{};
                std::memcpy(&lod, &scaled, sizeof(lod));
                tessyClusterLodCpu_.push_back(lod);
            }
            tessyDagGroupCpu_[g] = DirectX::XMUINT4{ first, ds.clusterCount, firstLevel, ds.levelCount };
            // N7e: a sphere around every lod and parent sphere of the submesh's DAG (the camera's level band reads the
            // distance range to it); a little over, so the band's test never cuts a cluster its own test would draw.
            {
                float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX }, hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
                const auto grow = [&](const DirectX::XMFLOAT4& s)
                {
                    const float c[3] = { s.x, s.y, s.z };
                    for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], c[k] - s.w); hi[k] = std::max(hi[k], c[k] + s.w); }
                };
                for (std::uint32_t ci = ds.firstCluster; ci < ds.firstCluster + ds.clusterCount; ++ci)
                {
                    grow(dag.lod[ci].lodSphere);
                    grow(dag.lod[ci].parentSphere);
                }
                const float cx = 0.5f * (lo[0] + hi[0]), cy = 0.5f * (lo[1] + hi[1]), cz = 0.5f * (lo[2] + hi[2]);
                float r = 0.0f;
                const auto reach = [&](const DirectX::XMFLOAT4& s)
                {
                    const float dx = s.x - cx, dy = s.y - cy, dz = s.z - cz;
                    r = std::max(r, std::sqrt(dx * dx + dy * dy + dz * dz) + s.w);
                };
                for (std::uint32_t ci = ds.firstCluster; ci < ds.firstCluster + ds.clusterCount; ++ci)
                {
                    reach(dag.lod[ci].lodSphere);
                    reach(dag.lod[ci].parentSphere);
                }
                tessyDagSphereCpu_[g] = DirectX::XMFLOAT4{ cx, cy, cz, r * 1.001f + 1e-4f };
            }
            ++tessyDagGroups_;
            tessyDagClusters_ += ds.clusterCount;
        }
        if (isStatic) { ++tessyGroupsWith_; }
    }
    tessyBytes_ = tessyClusterCpu_.size() * sizeof(TessyCluster) + tessyVgCpu_.size() * sizeof(DirectX::XMUINT2) +
                  tessyMeshletsCpu_.size() * sizeof(TessyMeshlet) +
                  (tessyVertsCpu_.size() + tessyTrisCpu_.size()) * sizeof(std::uint32_t) +
                  tessyClusterLodCpu_.size() * sizeof(TessyClusterLod) +
                  (tessyDagGroupCpu_.size() + tessyDagLevelCpu_.size() + tessyDagSphereCpu_.size()) * sizeof(DirectX::XMUINT4);
    std::string list;
    for (size_t i = 0; i < without.size() && i < 24; ++i) { list += (i ? ", " : "") + without[i]; }
    if (without.size() > 24) { list += ", ... (" + std::to_string(without.size() - 24) + " more)"; }
    LOG_INFO(logging::LogCategory::RenderShadow,
             "tessy: clusters for {} of {} caster groups ({} clusters, {} KB); classic path: {}; cluster DAG for {} groups "
             "({} clusters)", tessyGroupsWith_, tessyGroupsTotal_, tessyClusterCpu_.size(), (tessyBytes_ + 1023u) / 1024u,
             without.empty() ? std::string("none") : list, tessyDagGroups_, tessyDagClusters_);
}

// Tessy N2: the tables into DEFAULT-heap buffers on the GPU-idle load list, beside the mega copy. They
// rest in COMMON like the mega buffers, so a shader read promotes them implicitly (buffers do) and the
// frame never transitions them.
bool TessyClusterTables::Upload(ID3D12Device* dev, ResourceDeclarations decls, ID3D12GraphicsCommandList* cl,
                                const MegaBuffers& mega)
{
    tessyReady_ = false;
    if (!dev || !cl || !mega.ready || tessyClusterCpu_.empty() || tessyVgCpu_.empty()) { return false; }
    if (tessyVertsCpu_.empty()) { tessyVertsCpu_.push_back(0u); } // N6: never a zero-sized buffer / view
    if (tessyTrisCpu_.empty()) { tessyTrisCpu_.push_back(0u); }
    if (tessyMeshletsCpu_.empty()) { tessyMeshletsCpu_.push_back(TessyMeshlet{}); }
    if (tessyDagLevelCpu_.empty()) { tessyDagLevelCpu_.push_back(DirectX::XMUINT4{ 0u, 0u, 0u, 0u }); } // N7: never zero-sized
    if (tessyDagGroupCpu_.empty()) { tessyDagGroupCpu_.push_back(DirectX::XMUINT4{ 0u, 0u, 0u, 0u }); }
    if (tessyDagSphereCpu_.empty()) { tessyDagSphereCpu_.push_back(DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f }); }
    struct Table { const void* src; UINT64 bytes; GpuResource* dst; const wchar_t* name; };
    const Table tables[] = {
        { tessyClusterCpu_.data(), tessyClusterCpu_.size() * sizeof(TessyCluster), &tessyClusters_, L"Tessy.Clusters" },
        { tessyVgCpu_.data(), tessyVgCpu_.size() * sizeof(DirectX::XMUINT2), &tessyVg_, L"Tessy.VirtualGroups" },
        { tessyVertsCpu_.data(), tessyVertsCpu_.size() * sizeof(std::uint32_t), &tessyVerts_, L"Tessy.ClusterVerts" },
        { tessyTrisCpu_.data(), tessyTrisCpu_.size() * sizeof(std::uint32_t), &tessyTris_, L"Tessy.ClusterTris" },
        { tessyMeshletsCpu_.data(), tessyMeshletsCpu_.size() * sizeof(TessyMeshlet), &tessyMeshlets_, L"Tessy.Meshlets" },
        { tessyClusterLodCpu_.data(), tessyClusterLodCpu_.size() * sizeof(TessyClusterLod), &tessyClusterLod_, L"Tessy.ClusterLod" },
        { tessyDagGroupCpu_.data(), tessyDagGroupCpu_.size() * sizeof(DirectX::XMUINT4), &tessyDagGroup_, L"Tessy.DagGroups" },
        { tessyDagLevelCpu_.data(), tessyDagLevelCpu_.size() * sizeof(DirectX::XMUINT4), &tessyDagLevel_, L"Tessy.DagLevels" },
        { tessyDagSphereCpu_.data(), tessyDagSphereCpu_.size() * sizeof(DirectX::XMFLOAT4), &tessyDagSphere_, L"Tessy.DagSpheres" },
    };
    auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, const wchar_t* name,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& out) -> bool
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                      MemTag::ShadowTessy, name, IID_PPV_ARGS(out.GetAddressOf()))) && out;
    };
    for (const Table& t : tables) { t.dst->Reset(); } // GPU-idle here (EnsureMegaBuffer's contract)
    tessyUpload_.Reset();
    UINT64 totalBytes = 0;
    for (const Table& t : tables) { totalBytes += t.bytes; }
    Microsoft::WRL::ComPtr<ID3D12Resource> made[std::size(tables)];
    bool ok = makeBuf(totalBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, L"Tessy.Upload", tessyUpload_);
    for (size_t i = 0; ok && i < std::size(tables); ++i)
    {
        ok = makeBuf(tables[i].bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, tables[i].name, made[i]);
    }
    if (!ok)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "tessy: the cluster tables could not be allocated; every group stays classic");
        tessyUpload_.Reset();
        return false;
    }
    std::uint8_t* dst = nullptr;
    D3D12_RANGE none{ 0, 0 };
    if (FAILED(tessyUpload_->Map(0, &none, reinterpret_cast<void**>(&dst))) || !dst) { tessyUpload_.Reset(); return false; }
    UINT64 at = 0;
    for (size_t i = 0; i < std::size(tables); ++i)
    {
        std::memcpy(dst + at, tables[i].src, static_cast<size_t>(tables[i].bytes));
        // COMMON -> COPY_DEST by implicit promotion, as the mega copy does.
        cl->CopyBufferRegion(made[i].Get(), 0, tessyUpload_.Get(), at, tables[i].bytes);
        tables[i].dst->Attach(decls, std::move(made[i]), D3D12_RESOURCE_STATE_COMMON, tables[i].name);
        at += tables[i].bytes;
    }
    tessyUpload_->Unmap(0, nullptr);

    if (!tessyHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 11; // N7: + ClusterLod, DAG groups, DAG levels; N7e: + DAG spheres
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowTessy, L"Tessy.SrvHeap", IID_PPV_ARGS(tessyHeap_.GetAddressOf()))))
        {
            tessyHeap_.Reset();
            return false;
        }
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    tessyHeapIncr_ = incr;
    const D3D12_CPU_DESCRIPTOR_HANDLE base = tessyHeap_->GetCPUDescriptorHandleForHeapStart();
    const auto structured = [&](UINT slot, ID3D12Resource* res, UINT elems, UINT stride)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = elems;
        sd.Buffer.StructureByteStride = stride;
        dev->CreateShaderResourceView(res, &sd, D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + slot * incr });
    };
    structured(0, tessyClusters_.Get(), static_cast<UINT>(tessyClusterCpu_.size()), sizeof(TessyCluster));
    structured(1, tessyVg_.Get(), static_cast<UINT>(tessyVgCpu_.size()), sizeof(DirectX::XMUINT2));
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = mega.vbBytes / 4u;
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        dev->CreateShaderResourceView(mega.vb, &sd, D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + 2u * incr });
    }
    structured(3, mega.ib, mega.ibBytes / 4u, sizeof(std::uint32_t));
    structured(4, tessyVerts_.Get(), static_cast<UINT>(tessyVertsCpu_.size()), sizeof(std::uint32_t));
    structured(5, tessyTris_.Get(), static_cast<UINT>(tessyTrisCpu_.size()), sizeof(std::uint32_t));
    structured(6, tessyMeshlets_.Get(), static_cast<UINT>(tessyMeshletsCpu_.size()), sizeof(TessyMeshlet));
    structured(7, tessyClusterLod_.Get(), static_cast<UINT>(tessyClusterLodCpu_.size()), sizeof(TessyClusterLod));
    structured(8, tessyDagGroup_.Get(), static_cast<UINT>(tessyDagGroupCpu_.size()), sizeof(DirectX::XMUINT4));
    structured(9, tessyDagLevel_.Get(), static_cast<UINT>(tessyDagLevelCpu_.size()), sizeof(DirectX::XMUINT4));
    structured(10, tessyDagSphere_.Get(), static_cast<UINT>(tessyDagSphereCpu_.size()), sizeof(DirectX::XMFLOAT4));
    tessyReady_ = true;
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE TessyClusterTables::Srv(UINT slot) const
{
    if (!tessyReady_ || !tessyHeap_) { return {}; }
    D3D12_CPU_DESCRIPTOR_HANDLE h = tessyHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * tessyHeapIncr_;
    return h;
}
