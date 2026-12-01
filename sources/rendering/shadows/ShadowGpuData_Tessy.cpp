// ShadowGpuData: Tessy -- the cluster tables, the atlas's cull and draw, the sun's cluster cull and draw, the
// cluster view, the atlas's stats.
// (Architecture plan R8.3: the class's definition split by responsibility, bodies unchanged; the GPU scene itself is
// ShadowGpuData.cpp.)
#include "rendering/shadows/ShadowGpuData.h"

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

// tessy.sdsm: the partitions' records of groups with clusters, cluster by cluster -- the atlas kernel's row set 3 over
// rows 0..views against the analyze's 16 planes, kTessySunSplit 256-thread groups a partition (each a slice of its
// virtual groups and its own run). The SDSM counters are cleared first (the main cull and the camera's post pass used the
// rest of the region). `empty`: the re-cull did not run -- every run is written empty, so the draw reads nothing stale.
void ShadowGpuData::RecordTessySunCull_(Renderer* renderer, ID3D12GraphicsCommandList* cl, const DirectionalCullDecisions& dec,
                                        bool empty)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    GPU_SCOPE(cl, ProfilerScopes::kTessySunCull);
    if (dec.tessySunClear) // the main cull zeroed nothing this frame (no Tessy row set there): its own range
    {
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        const D3D12_CPU_DESCRIPTOR_HANDLE counterUav = TessyAtlasDescriptor(f, 8u);
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ counterUav }).gpu, counterUav, tessyAtlasCounter_.Get(), zero,
                                         0, nullptr);
        renderer->UAVBarrier(cl, tessyAtlasCounter_.Get());
    }
    renderer->UAVBarrier(cl, visibleList_.buffer.Get()); // the re-cull's appends, read by the kernel
    CullDecisions sun{};
    sun.localViews = dec.views;
    for (int i = 0; i < 4; ++i) { sun.tessyWind0[i] = dec.tessyWind0[i]; sun.tessyWind1[i] = dec.tessyWind1[i]; }
    sun.tessyAtlasDag = dec.tessySunDag; // the camera's cut (RecordTessyAtlasCull: kFlagCameraCut)
    for (int i = 0; i < 4; ++i) { sun.tessyDagCam[i] = dec.tessyDagCam[i]; }
    RecordTessyAtlasCull(renderer, cl, sun, kTessySunRowSet, dec.planeSrv, empty, dec.partitionSrv, dec.tileTexels);
    renderer->UAVBarrier(cl, indirectArgs_.buffer.Get());
    renderer->UAVBarrier(cl, tessyAtlasVisible_.Get());
    renderer->UAVBarrier(cl, tessyAtlasArgs_.Get());
}

void ShadowGpuData::RecordTessySunDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t partition,
                                       D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessySunFrame_ || !renderer || !cl || viewCB == 0 || partition >= render::kShadowViewCeiling) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const tm = MaskedShadowsActive() ? tessyAtlasMeshMaskedMat_.get() : tessyAtlasMeshMat_.get();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !tm || !meshSig) { return; }
    GPU_SCOPE(cl, ProfilerScopes::kTessySunDraw);
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    ctx.srvTable[0] = TessyAtlasDrawTable(renderer, f);
    // The partition's kTessySunSplit runs (one per cull group), one DispatchMesh each: b0 names the run, the triangle
    // cull and the tile's content rect (BindShadowTarget's viewport).
    const float texels = renderer->ShadowTileContentTexels();
    std::uint32_t texelBits;
    std::memcpy(&texelBits, &texels, sizeof(texelBits));
    for (std::uint32_t s = 0; s < kTessySunSplit; ++s)
    {
        const std::uint32_t row = kTessySunRowSet * render::kShadowViewCeiling + partition * kTessySunSplit + s;
        ctx.constants[0] = { row, tessy::g_vsmMsCull & 1u, texelBits, texelBits };
        tm->Bind(cl, ctx, false);
        renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlasArgs_.Get(),
            static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
    }
}

void ShadowGpuData::EnsureTessyAtlasStatsReadback(Renderer* renderer)
{
    if (tessyAtlasStatsReadback_ || !renderer || !renderer->GetDevice()) { return; }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(kTessyAtlasCounterBytes) * render::kFrameCount;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu::CreateCommittedResource(renderer->GetDevice(), &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowTessy, L"Tessy.AtlasStatsReadback",
                                            IID_PPV_ARGS(tessyAtlasStatsReadback_.GetAddressOf()))))
    {
        tessyAtlasStatsReadback_.Reset();
        return;
    }
    tessyAtlasStatsFrame_.fill(0);
}

void ShadowGpuData::PollTessyAtlasStats(Renderer* renderer)
{
    // As PollHzbStats: the slot of frame N - kFrameCount, whose fence passed in this frame's BeginFrame.
    if (!tessyAtlasStatsReadback_ || !renderer) { return; }
    const std::uint64_t now = renderer->GetTotalFrameNumber();
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (tessyAtlasStatsFrame_[s] != want || want == 0) { continue; }
        const D3D12_RANGE range{ s * kTessyAtlasCounterBytes, (s + 1u) * kTessyAtlasCounterBytes };
        void* mapped = nullptr;
        if (FAILED(tessyAtlasStatsReadback_->Map(0, &range, &mapped)) || !mapped) { return; }
        std::memcpy(tessyAtlasStats_.data(), static_cast<const std::uint8_t*>(mapped) + s * kTessyAtlasCounterBytes, kTessyAtlasCounterBytes);
        const D3D12_RANGE noWrite{ 0, 0 };
        tessyAtlasStatsReadback_->Unmap(0, &noWrite);
        tessyAtlasStatsFrame_[s] = 0;
        LOG_INFO_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                           "tessy.atlas: {} + {} meshlet records, camera {} (cap {} a row set), {} views did not fit, "
                           "{} clusters tested, {} camera clusters deferred to pass B, camera pass A {} triangles ({} DAG clusters); "
                           "sdsm {} meshlet records, {} runs did not fit, {} clusters tested, {} triangles",
                           tessyAtlasStats_[0], tessyAtlasStats_[1], tessyAtlasStats_[2], kTessyAtlasRowSetCap, tessyAtlasStats_[3],
                           tessyAtlasStats_[4], tessyAtlasStats_[5], tessyAtlasStats_[6], tessyAtlasStats_[7],
                           tessyAtlasStats_[8], tessyAtlasStats_[9], tessyAtlasStats_[10], tessyAtlasStats_[11]);
        return;
    }
}

// Tessy N2: per virtual group (group x shadow LOD) the clusters of exactly the index range the classic
// args draw -- the group's submesh in that LOD, mega-absolute (the mega block's lodBase + the cluster's
// LOD-relative start). The submesh range comes from the EXPLICIT LOD's table (GetLodDrawInfo), as the
// clusters do: SubmeshesForLod applies the runtime LOD overrides, which the clusters know nothing of.
// GI groups draw their whole LOD0. Duplicated LODs (a mesh with fewer than kMaxShadowLods) share a range.
void ShadowGpuData::BuildTessyTables_(const std::unordered_map<const Mesh*, std::string>& meshPath)
{
    tessyTables_.tessyClusterCpu_.clear();
    tessyTables_.tessyMeshletsCpu_.clear();
    tessyTables_.tessyVertsCpu_.clear();
    tessyTables_.tessyTrisCpu_.clear();
    tessyTables_.tessyVgCpu_.assign(static_cast<size_t>(numMeshGroups_) * render::kMaxShadowLods, DirectX::XMUINT2{ 0u, 0u });
    tessyTables_.tessyGroupsWith_ = tessyTables_.tessyGroupsTotal_ = 0;
    tessyTables_.tessyClusterLodCpu_.clear();
    tessyTables_.tessyDagGroupCpu_.assign(numMeshGroups_, DirectX::XMUINT4{ 0u, 0u, 0u, 0u });
    tessyTables_.tessyDagSphereCpu_.assign(numMeshGroups_, DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f });
    tessyTables_.tessyDagLevelCpu_.clear();
    tessyTables_.tessyDagGroups_ = tessyTables_.tessyDagClusters_ = 0;
    if (!megaWanted_ || numMeshGroups_ == 0) { return; }
    std::vector<std::string> without; // asset paths whose groups stay classic
    for (std::uint32_t g = 0; g < numMeshGroups_; ++g)
    {
        const Mesh* m = (g < groupMesh_.size()) ? groupMesh_[g] : nullptr;
        if (!m) { continue; }
        const bool isStatic = g < numStaticGroups_;
        if (isStatic && g < groupGbuf_.size() && groupGbuf_[g].glassOnly) { continue; } // draws nothing anyway
        if (isStatic) { ++tessyTables_.tessyGroupsTotal_; }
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
        if (isStatic) { while (sOrd < g && groupMesh_[g - sOrd - 1u] == m) { ++sOrd; } }
        UINT prevLod = ~0u;
        DirectX::XMUINT2 prevRange{ 0u, 0u };
        for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
        {
            const UINT lod = isStatic ? m->ClampExplicitLod(L) : 0u;
            const size_t vg = static_cast<size_t>(g) * render::kMaxShadowLods + L;
            if (lod == prevLod) { tessyTables_.tessyVgCpu_[vg] = prevRange; continue; }
            const size_t o = vg * 4u;
            const std::uint32_t lodBase = groupLodMega_[o + 0] - groupLodMega_[o + 1]; // this LOD's IB in the mega IB
            const Mesh::LodDrawInfo info = m->GetLodDrawInfo(lod);
            std::uint32_t lo = 0u, hi = info.indexCount;
            if (isStatic && info.submeshes && sOrd < info.submeshes->size())
            {
                lo = (*info.submeshes)[sOrd].indexOffset;
                hi = lo + (*info.submeshes)[sOrd].indexCount;
            }
            const std::uint32_t first = static_cast<std::uint32_t>(tessyTables_.tessyClusterCpu_.size());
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
                    t.firstMeshlet = static_cast<std::uint32_t>(tessyTables_.tessyMeshletsCpu_.size());
                    t.meshletCount = cl.meshletCount;
                    for (std::uint32_t s = 0; s < cl.meshletCount; ++s)
                    {
                        const Mesh::ClusterMeshlet& m = local.meshlets[cl.firstMeshlet + s];
                        tessyTables_.tessyMeshletsCpu_.push_back(TessyMeshlet{ static_cast<std::uint32_t>(tessyTables_.tessyVertsCpu_.size()), m.vertCount,
                                                                  static_cast<std::uint32_t>(tessyTables_.tessyTrisCpu_.size()), m.triCount });
                        tessyTables_.tessyVertsCpu_.insert(tessyTables_.tessyVertsCpu_.end(), local.verts.begin() + m.vertOffset,
                                              local.verts.begin() + m.vertOffset + m.vertCount);
                        tessyTables_.tessyTrisCpu_.insert(tessyTables_.tessyTrisCpu_.end(), local.tris.begin() + m.triOffset,
                                             local.tris.begin() + m.triOffset + m.triCount);
                    }
                }
                tessyTables_.tessyClusterCpu_.push_back(t);
                tessyTables_.tessyClusterLodCpu_.push_back(TessyClusterLod{}); // N7: a discrete LOD's cluster has no DAG record
            }
            prevLod = lod;
            prevRange = DirectX::XMUINT2{ first, static_cast<std::uint32_t>(tessyTables_.tessyClusterCpu_.size()) - first };
            tessyTables_.tessyVgCpu_[vg] = prevRange;
        }
        // N7: the group's submesh in the mesh's cluster DAG -- its clusters (mega-absolute, after the mesh's LODs in the
        // mega IB), their meshlets and LOD records, and its levels.
        const auto dagBase = tessyTables_.tessyDagBase_.find(m);
        if (isStatic && m->HasDag() && dagBase != tessyTables_.tessyDagBase_.end() && sOrd < m->GetDag().submeshes.size())
        {
            const Mesh::Dag& dag = m->GetDag();
            const Mesh::ClusterLocalTables& local = m->GetDagLocal();
            const bool hasLocal = local.clusters.size() == dag.clusters.size();
            const Mesh::DagSubmesh& ds = dag.submeshes[sOrd];
            const std::uint32_t first = static_cast<std::uint32_t>(tessyTables_.tessyClusterCpu_.size());
            const std::uint32_t firstLevel = static_cast<std::uint32_t>(tessyTables_.tessyDagLevelCpu_.size());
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
                tessyTables_.tessyDagLevelCpu_.push_back(DirectX::XMUINT4{ first + (l.firstCluster - ds.firstCluster), l.clusterCount, lo, hi });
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
                    t.firstMeshlet = static_cast<std::uint32_t>(tessyTables_.tessyMeshletsCpu_.size());
                    t.meshletCount = cl.meshletCount;
                    for (std::uint32_t s = 0; s < cl.meshletCount; ++s)
                    {
                        const Mesh::ClusterMeshlet& ml = local.meshlets[cl.firstMeshlet + s];
                        tessyTables_.tessyMeshletsCpu_.push_back(TessyMeshlet{ static_cast<std::uint32_t>(tessyTables_.tessyVertsCpu_.size()), ml.vertCount,
                                                                  static_cast<std::uint32_t>(tessyTables_.tessyTrisCpu_.size()), ml.triCount });
                        tessyTables_.tessyVertsCpu_.insert(tessyTables_.tessyVertsCpu_.end(), local.verts.begin() + ml.vertOffset,
                                              local.verts.begin() + ml.vertOffset + ml.vertCount);
                        tessyTables_.tessyTrisCpu_.insert(tessyTables_.tessyTrisCpu_.end(), local.tris.begin() + ml.triOffset,
                                             local.tris.begin() + ml.triOffset + ml.triCount);
                    }
                }
                tessyTables_.tessyClusterCpu_.push_back(t);
                static_assert(sizeof(TessyClusterLod) == sizeof(Mesh::ClusterLod), "the mirror of Mesh::ClusterLod");
                Mesh::ClusterLod scaled = dag.lod[ci];
                scaled.lodError = gained(scaled.lodError);
                scaled.parentError = gained(scaled.parentError);
                TessyClusterLod lod{};
                std::memcpy(&lod, &scaled, sizeof(lod));
                tessyTables_.tessyClusterLodCpu_.push_back(lod);
            }
            tessyTables_.tessyDagGroupCpu_[g] = DirectX::XMUINT4{ first, ds.clusterCount, firstLevel, ds.levelCount };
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
                tessyTables_.tessyDagSphereCpu_[g] = DirectX::XMFLOAT4{ cx, cy, cz, r * 1.001f + 1e-4f };
            }
            ++tessyTables_.tessyDagGroups_;
            tessyTables_.tessyDagClusters_ += ds.clusterCount;
        }
        if (isStatic) { ++tessyTables_.tessyGroupsWith_; }
    }
    tessyTables_.tessyBytes_ = tessyTables_.tessyClusterCpu_.size() * sizeof(TessyCluster) + tessyTables_.tessyVgCpu_.size() * sizeof(DirectX::XMUINT2) +
                  tessyTables_.tessyMeshletsCpu_.size() * sizeof(TessyMeshlet) +
                  (tessyTables_.tessyVertsCpu_.size() + tessyTables_.tessyTrisCpu_.size()) * sizeof(std::uint32_t) +
                  tessyTables_.tessyClusterLodCpu_.size() * sizeof(TessyClusterLod) +
                  (tessyTables_.tessyDagGroupCpu_.size() + tessyTables_.tessyDagLevelCpu_.size() + tessyTables_.tessyDagSphereCpu_.size()) * sizeof(DirectX::XMUINT4);
    std::string list;
    for (size_t i = 0; i < without.size() && i < 24; ++i) { list += (i ? ", " : "") + without[i]; }
    if (without.size() > 24) { list += ", ... (" + std::to_string(without.size() - 24) + " more)"; }
    LOG_INFO(logging::LogCategory::RenderShadow,
             "tessy: clusters for {} of {} caster groups ({} clusters, {} KB); classic path: {}; cluster DAG for {} groups "
             "({} clusters)", tessyTables_.tessyGroupsWith_, tessyTables_.tessyGroupsTotal_, tessyTables_.tessyClusterCpu_.size(), (tessyTables_.tessyBytes_ + 1023u) / 1024u,
             without.empty() ? std::string("none") : list, tessyTables_.tessyDagGroups_, tessyTables_.tessyDagClusters_);
}

// Tessy N2: the tables into DEFAULT-heap buffers on the GPU-idle load list, beside the mega copy. They
// rest in COMMON like the mega buffers, so a shader read promotes them implicitly (buffers do) and the
// frame never transitions them.
void ShadowGpuData::UploadTessyTables_(Renderer* renderer, ID3D12GraphicsCommandList* cl)
{
    tessyTables_.tessyReady_ = false;
    if (!renderer || !cl || !megaReady_ || tessyTables_.tessyClusterCpu_.empty() || tessyTables_.tessyVgCpu_.empty()) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    if (tessyTables_.tessyVertsCpu_.empty()) { tessyTables_.tessyVertsCpu_.push_back(0u); } // N6: never a zero-sized buffer / view
    if (tessyTables_.tessyTrisCpu_.empty()) { tessyTables_.tessyTrisCpu_.push_back(0u); }
    if (tessyTables_.tessyMeshletsCpu_.empty()) { tessyTables_.tessyMeshletsCpu_.push_back(TessyMeshlet{}); }
    if (tessyTables_.tessyDagLevelCpu_.empty()) { tessyTables_.tessyDagLevelCpu_.push_back(DirectX::XMUINT4{ 0u, 0u, 0u, 0u }); } // N7: never zero-sized
    if (tessyTables_.tessyDagGroupCpu_.empty()) { tessyTables_.tessyDagGroupCpu_.push_back(DirectX::XMUINT4{ 0u, 0u, 0u, 0u }); }
    if (tessyTables_.tessyDagSphereCpu_.empty()) { tessyTables_.tessyDagSphereCpu_.push_back(DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f }); }
    struct Table { const void* src; UINT64 bytes; GpuResource* dst; const wchar_t* name; };
    const Table tables[] = {
        { tessyTables_.tessyClusterCpu_.data(), tessyTables_.tessyClusterCpu_.size() * sizeof(TessyCluster), &tessyTables_.tessyClusters_, L"Tessy.Clusters" },
        { tessyTables_.tessyVgCpu_.data(), tessyTables_.tessyVgCpu_.size() * sizeof(DirectX::XMUINT2), &tessyTables_.tessyVg_, L"Tessy.VirtualGroups" },
        { tessyTables_.tessyVertsCpu_.data(), tessyTables_.tessyVertsCpu_.size() * sizeof(std::uint32_t), &tessyTables_.tessyVerts_, L"Tessy.ClusterVerts" },
        { tessyTables_.tessyTrisCpu_.data(), tessyTables_.tessyTrisCpu_.size() * sizeof(std::uint32_t), &tessyTables_.tessyTris_, L"Tessy.ClusterTris" },
        { tessyTables_.tessyMeshletsCpu_.data(), tessyTables_.tessyMeshletsCpu_.size() * sizeof(TessyMeshlet), &tessyTables_.tessyMeshlets_, L"Tessy.Meshlets" },
        { tessyTables_.tessyClusterLodCpu_.data(), tessyTables_.tessyClusterLodCpu_.size() * sizeof(TessyClusterLod), &tessyTables_.tessyClusterLod_, L"Tessy.ClusterLod" },
        { tessyTables_.tessyDagGroupCpu_.data(), tessyTables_.tessyDagGroupCpu_.size() * sizeof(DirectX::XMUINT4), &tessyTables_.tessyDagGroup_, L"Tessy.DagGroups" },
        { tessyTables_.tessyDagLevelCpu_.data(), tessyTables_.tessyDagLevelCpu_.size() * sizeof(DirectX::XMUINT4), &tessyTables_.tessyDagLevel_, L"Tessy.DagLevels" },
        { tessyTables_.tessyDagSphereCpu_.data(), tessyTables_.tessyDagSphereCpu_.size() * sizeof(DirectX::XMFLOAT4), &tessyTables_.tessyDagSphere_, L"Tessy.DagSpheres" },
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
    tessyTables_.tessyUpload_.Reset();
    UINT64 totalBytes = 0;
    for (const Table& t : tables) { totalBytes += t.bytes; }
    Microsoft::WRL::ComPtr<ID3D12Resource> made[std::size(tables)];
    bool ok = makeBuf(totalBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, L"Tessy.Upload", tessyTables_.tessyUpload_);
    for (size_t i = 0; ok && i < std::size(tables); ++i)
    {
        ok = makeBuf(tables[i].bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, tables[i].name, made[i]);
    }
    if (!ok)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "tessy: the cluster tables could not be allocated; every group stays classic");
        tessyTables_.tessyUpload_.Reset();
        return;
    }
    std::uint8_t* dst = nullptr;
    D3D12_RANGE none{ 0, 0 };
    if (FAILED(tessyTables_.tessyUpload_->Map(0, &none, reinterpret_cast<void**>(&dst))) || !dst) { tessyTables_.tessyUpload_.Reset(); return; }
    UINT64 at = 0;
    for (size_t i = 0; i < std::size(tables); ++i)
    {
        std::memcpy(dst + at, tables[i].src, static_cast<size_t>(tables[i].bytes));
        // COMMON -> COPY_DEST by implicit promotion, as the mega copy does.
        cl->CopyBufferRegion(made[i].Get(), 0, tessyTables_.tessyUpload_.Get(), at, tables[i].bytes);
        tables[i].dst->Attach(renderer->Declarations(), std::move(made[i]), D3D12_RESOURCE_STATE_COMMON, tables[i].name);
        at += tables[i].bytes;
    }
    tessyTables_.tessyUpload_->Unmap(0, nullptr);

    if (!tessyTables_.tessyHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 11; // N7: + ClusterLod, DAG groups, DAG levels; N7e: + DAG spheres
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowTessy, L"Tessy.SrvHeap", IID_PPV_ARGS(tessyTables_.tessyHeap_.GetAddressOf()))))
        {
            tessyTables_.tessyHeap_.Reset();
            return;
        }
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    tessyTables_.tessyHeapIncr_ = incr;
    const D3D12_CPU_DESCRIPTOR_HANDLE base = tessyTables_.tessyHeap_->GetCPUDescriptorHandleForHeapStart();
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
    structured(0, tessyTables_.tessyClusters_.Get(), static_cast<UINT>(tessyTables_.tessyClusterCpu_.size()), sizeof(TessyCluster));
    structured(1, tessyTables_.tessyVg_.Get(), static_cast<UINT>(tessyTables_.tessyVgCpu_.size()), sizeof(DirectX::XMUINT2));
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = megaVBBytes_ / 4u;
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        dev->CreateShaderResourceView(megaVB_.Get(), &sd, D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + 2u * incr });
    }
    structured(3, megaIB_.Get(), megaIBBytes_ / 4u, sizeof(std::uint32_t));
    structured(4, tessyTables_.tessyVerts_.Get(), static_cast<UINT>(tessyTables_.tessyVertsCpu_.size()), sizeof(std::uint32_t));
    structured(5, tessyTables_.tessyTris_.Get(), static_cast<UINT>(tessyTables_.tessyTrisCpu_.size()), sizeof(std::uint32_t));
    structured(6, tessyTables_.tessyMeshlets_.Get(), static_cast<UINT>(tessyTables_.tessyMeshletsCpu_.size()), sizeof(TessyMeshlet));
    structured(7, tessyTables_.tessyClusterLod_.Get(), static_cast<UINT>(tessyTables_.tessyClusterLodCpu_.size()), sizeof(TessyClusterLod));
    structured(8, tessyTables_.tessyDagGroup_.Get(), static_cast<UINT>(tessyTables_.tessyDagGroupCpu_.size()), sizeof(DirectX::XMUINT4));
    structured(9, tessyTables_.tessyDagLevel_.Get(), static_cast<UINT>(tessyTables_.tessyDagLevelCpu_.size()), sizeof(DirectX::XMUINT4));
    structured(10, tessyTables_.tessyDagSphere_.Get(), static_cast<UINT>(tessyTables_.tessyDagSphereCpu_.size()), sizeof(DirectX::XMFLOAT4));
    tessyTables_.tessyReady_ = true;
    EnsureTessyAtlasResources(renderer); // N4: once, fixed sizes
}

// Tessy N4: the atlas views' cluster buffers -- fixed sizes, one region a frame each, created once (GPU-idle: the
// cluster tables' upload) and kept. Descriptors per frame: [0] records UAV, [1] view info UAV, [2] args RAW UAV,
// [3] counters RAW UAV, [4] records SRV, [5] view info SRV.
void ShadowGpuData::EnsureTessyAtlasResources(Renderer* renderer)
{
    if (!renderer || tessyAtlasHeap_) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    const UINT64 recordBytes = static_cast<UINT64>(kTessyAtlasRecordCap) * 16u;
    const UINT64 infoBytes = static_cast<UINT64>(kTessyAtlasRows) * 8u;
    const UINT64 argsBytes = kTessyAtlasArgsRegionBytes;
    const UINT64 counterBytes = kTessyAtlasCounterBytes;
    const auto make = [&](UINT64 regionBytes, const wchar_t* name, GpuResource& out) -> bool
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = regionBytes * render::kFrameCount;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                MemTag::ShadowTessy, name, IID_PPV_ARGS(res.GetAddressOf()))) || !res)
        {
            return false;
        }
        out.Attach(renderer->Declarations(), std::move(res), D3D12_RESOURCE_STATE_COMMON, name);
        return true;
    };
    const UINT64 deferBytes = static_cast<UINT64>(kTessyCamDeferCap) * 16u;
    if (!make(recordBytes, L"Tessy.AtlasVisible", tessyAtlasVisible_) || !make(infoBytes, L"Tessy.AtlasViewInfo", tessyAtlasInfo_) ||
        !make(argsBytes, L"Tessy.AtlasArgs", tessyAtlasArgs_) || !make(counterBytes, L"Tessy.AtlasCounters", tessyAtlasCounter_) ||
        !make(deferBytes, L"Tessy.CamDeferred", tessyCamDeferred_))
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "tessy: the atlas cluster buffers could not be allocated (tessy.atlas off)");
        tessyAtlasVisible_.Reset(); tessyAtlasInfo_.Reset(); tessyAtlasArgs_.Reset(); tessyAtlasCounter_.Reset(); tessyCamDeferred_.Reset();
        return;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kTessyAtlasDescriptorsPerFrame * render::kFrameCount;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowTessy, L"Tessy.AtlasHeap", IID_PPV_ARGS(tessyAtlasHeap_.GetAddressOf()))))
    {
        tessyAtlasHeap_.Reset();
        return;
    }
    tessyAtlasIncr_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        const auto uav = [&](UINT slot, ID3D12Resource* res, UINT64 regionBytes, UINT stride)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            if (stride == 0u)
            {
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                ud.Buffer.FirstElement = f * (regionBytes / 4u);
                ud.Buffer.NumElements = static_cast<UINT>(regionBytes / 4u);
            }
            else
            {
                ud.Format = DXGI_FORMAT_UNKNOWN;
                ud.Buffer.StructureByteStride = stride;
                ud.Buffer.FirstElement = f * (regionBytes / stride);
                ud.Buffer.NumElements = static_cast<UINT>(regionBytes / stride);
            }
            dev->CreateUnorderedAccessView(res, nullptr, &ud, TessyAtlasDescriptor(f, slot));
        };
        const auto srv = [&](UINT slot, ID3D12Resource* res, UINT64 regionBytes, UINT stride)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.StructureByteStride = stride;
            sd.Buffer.FirstElement = f * (regionBytes / stride);
            sd.Buffer.NumElements = static_cast<UINT>(regionBytes / stride);
            dev->CreateShaderResourceView(res, &sd, TessyAtlasDescriptor(f, slot));
        };
        uav(0u, tessyAtlasVisible_.Get(), recordBytes, 16u);
        uav(1u, tessyAtlasInfo_.Get(), infoBytes, 8u);
        uav(2u, tessyAtlasArgs_.Get(), argsBytes, 0u);
        uav(3u, tessyAtlasCounter_.Get(), counterBytes, 0u);
        srv(4u, tessyAtlasVisible_.Get(), recordBytes, 16u);
        srv(5u, tessyAtlasInfo_.Get(), infoBytes, 8u);
        uav(6u, tessyCamDeferred_.Get(), deferBytes, 16u);
        srv(7u, tessyCamDeferred_.Get(), deferBytes, 16u);
        {
            // tessy.sdsm: the SDSM rows' counters alone (Main_SdsmCull clears them; a RAW view starts on 16 bytes).
            static_assert(kTessySunCounterOffset % 16u == 0u && kTessyAtlasCounterBytes % 16u == 0u &&
                          kTessySunCounterOffset + kTessySunCounterBytes <= kTessyRectCulledOffset, "RAW views start on 16 bytes");
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            ud.Buffer.FirstElement = (f * counterBytes + kTessySunCounterOffset) / 4u;
            ud.Buffer.NumElements = kTessySunCounterBytes / 4u;
            dev->CreateUnorderedAccessView(tessyAtlasCounter_.Get(), nullptr, &ud, TessyAtlasDescriptor(f, 8u));
        }
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE ShadowGpuData::TessyAtlasDescriptor(UINT frame, UINT slot) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = tessyAtlasHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(frame * kTessyAtlasDescriptorsPerFrame + slot) * tessyAtlasIncr_;
    return h;
}

// The cluster draws' table (TESSY_ATLAS_MS, TESSY_VIEW), staged once a frame for every view under drawTablesMutex_ (the
// views record on workers in parallel): Instances (+ CasterGroup, GroupMask), the records, the mega VB, the meshlet
// tables, the runs (+ the masked albedos on the table path).
D3D12_GPU_DESCRIPTOR_HANDLE ShadowGpuData::TessyAtlasDrawTable(Renderer* renderer, UINT f)
{
    std::lock_guard<std::mutex> lock(drawTablesMutex_);
    const std::uint64_t frame = renderer->GetTotalFrameNumber();
    if (tessyAtlasTableFrame_ != frame)
    {
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 25> tbl{};
        size_t n = 0;
        tbl[n++] = InstanceReadSrv(f);
        if (MaskedShadowsActive()) { tbl[n++] = CasterGroupSrv(); tbl[n++] = GroupMaskSrv(); }
        tbl[n++] = TessyAtlasDescriptor(f, 4u);
        tbl[n++] = MegaVertexRawSrv();
        tbl[n++] = TessyMeshletSrv();
        tbl[n++] = TessyClusterVertsSrv();
        tbl[n++] = TessyClusterTrisSrv();
        tbl[n++] = TessyAtlasDescriptor(f, 5u);
        if (MaskedShadowsActive() && !MaskedShadowsBindless())
        {
            for (std::uint32_t a = 0; a < maskedAlbedoCount_ && n < tbl.size(); ++a) { tbl[n++] = maskedAlbedoSrvs_[a]; }
        }
        tessyAtlasTable_ = renderer->StageSrvUavTable(tbl, n).gpu;
        tessyAtlasTableFrame_ = frame;
    }
    return tessyAtlasTable_;
}

// Tessy's cluster view: the camera row's records (row set 2), one colour per cluster or meshlet, into the scene colour
// and depth Main_DebugDraw bound (reversed-Z, read only). b0's bit 31 picks meshlets.
bool ShadowGpuData::RecordTessyView(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessyViewFrame_ || !renderer || !cl || viewCB == 0) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const m = MaskedShadowsActive() ? tessyViewMaskedMat_.get() : tessyViewMat_.get();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !m || !meshSig) { return false; }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = TessyAtlasDrawTable(renderer, f);
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    ctx.srvTable[0] = table;
    // Under N5 the camera row set holds tessy.camSplit rows per G-buffer PSO run (what the clusters drew); alone, the one row.
    const std::uint32_t rows = tessyGbufFrame_ ? tessyGbufRows_ * tessyCamSplit_ : 1u;
    for (std::uint32_t r = 0; r < rows; ++r)
    {
        const std::uint32_t row = kTessyCameraRowSet * render::kShadowViewCeiling + r;
        ctx.constants[0] = { row | (tessyViewMode_ == 2u ? 0x80000000u : tessyViewMode_ == 3u ? 0x40000000u : 0u), 0u, 0u, 0u };
        m->Bind(cl, ctx, false);
        renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlasArgs_.Get(),
            static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
    }
    return true;
}

// Tessy N4: the cluster cull of one row set -- 0 the atlas views' main rows, 1 S7's static rows (both after the shadow
// cull's adds have landed and before the compaction reads the rows it zeroes), 2 the camera's row: for N5's G-buffer
// culled by the camera frustum and taken from the classic draw, one group per PSO run (kFlagByRun); for the cluster
// view alone no cull and nothing zeroed (the G-buffer still draws those rows). The camera's records carry their group.
void ShadowGpuData::RecordTessyAtlasCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullDecisions& dec,
                                         std::uint32_t rowSet, D3D12_CPU_DESCRIPTOR_HANDLE frustumSrv, bool empty,
                                         D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv, float sunTexels)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    const bool camera = rowSet == kTessyCameraRowSet;
    const bool sun = rowSet == kTessySunRowSet; // tessy.sdsm: the SDSM partitions, rows 0.. of the main pair
    const bool byRun = camera && dec.tessyGBuffer;
    const std::uint32_t views = camera ? (byRun ? dec.tessyCamRows : 1u) : dec.localViews;
    if (f >= render::kFrameCount || views == 0u || rowSet >= kTessyAtlasRowSets || (sun && frustumSrv.ptr == 0)) { return; }
    // shaders/shared/tessy_atlas_cull.h (architecture plan R5.3): the fields, once for HLSL and C++.
    struct AtlasCullCB
    {
        using float2 = shader_shared::float2;
        using float4 = shader_shared::FloatArray<4>;
        using uint = shader_shared::uint;
        using uint4 = shader_shared::uint4;
        TESSY_ATLAS_CULL_FIELDS((render::kShadowViewCeiling + 127u) / 128u)
    };
    static_assert(sizeof(AtlasCullCB::gStaticViews) == sizeof(ViewMask), "a ViewMask is gStaticViews' rows");
    static_assert(offsetof(AtlasCullCB, gStaticViews) == 144u, "tessy_atlas_cull_cs.hlsl AtlasCullCB: gStaticViews at 144");
    static_assert(sizeof(AtlasCullCB) == 144u + sizeof(ViewMask), "AtlasCullCB mirrors tessy_atlas_cull_cs.hlsl's");
    static constexpr std::uint32_t kFlagKeepRows = 1u, kFlagNoCull = 2u, kFlagClusterId = 4u, kFlagByRun = 8u, // the kernel's
                                   kFlagLevelId = 16u, kFlagOrdered = 32u, kFlagCameraCut = 64u, kFlagRectCull = 128u;
    AtlasCullCB c{};
    c.gNumGroups = empty ? 0u : numVirtualGroups_;
    c.gFirstView = rowSet == 0u ? render::kShadowViewCascades : 0u; // the main rows by view slot, S7's by slot - cascades
    c.gNumViews = views;
    c.gRowSet = rowSet;
    c.gViewStride = render::kShadowViewCeiling;
    // The camera's frustum sits past the capacity's views (shadow_cull_cs gCamView); the cluster view alone reads none;
    // the SDSM partitions' planes are their own buffer's 0..
    c.gFrustumFirst = camera ? (byRun ? render::MaxShadowViews() : 0u) : sun ? 0u : render::kShadowViewCascades;
    c.gPlanes = sun ? 16u : 6u;
    c.gSplit = sun ? kTessySunSplit : byRun ? std::max(dec.tessyCamSplit, 1u) : 1u;
    if (sun)
    {
        c.gCounterAt[0] = kTessySunCounterOffset; c.gCounterAt[1] = kTessySunCounterOffset + 4u;
        c.gCounterAt[2] = kTessySunCounterOffset + 8u; c.gCounterAt[3] = kTessySunCounterOffset + 12u;
    }
    else
    {
        c.gCounterAt[0] = rowSet * 4u; c.gCounterAt[1] = 12u; c.gCounterAt[2] = 16u; c.gCounterAt[3] = byRun ? 24u : 0xFFFFFFFFu;
    }
    c.gRecordBase = rowSet * kTessyAtlasRowSetCap;
    c.gRecordCap = kTessyAtlasRowSetCap;
    for (int i = 0; i < 4; ++i) { c.gWind0[i] = dec.tessyWind0[i]; c.gWind1[i] = dec.tessyWind1[i]; }
    c.gWindPad = std::min(tessy::g_vsmWindPad, 2u);
    c.gClassicCountOffset = static_cast<std::uint32_t>(kTessyCamClassicCountOffset); // by run: the classic runs' counts
    c.gFlags = !camera ? 0u : byRun ? (kFlagClusterId | kFlagByRun) : (kFlagKeepRows | kFlagNoCull | kFlagClusterId);
    if (camera && tessyViewFrame_ && tessyViewMode_ == 3u) { c.gFlags |= kFlagLevelId; } // the cluster view's "Levels"
    // The camera's records in the classic draw's order (tessy_atlas_cull_cs Sweep: coplanar surfaces of two meshes must
    // resolve their depth tie the same way every frame); a shadow row writes depth alone and keeps the atomics.
    if (camera && tessy::g_ordered) { c.gFlags |= kFlagOrdered; }
    // The SDSM partitions cut the DAG exactly as the camera did (dagOn from the camera's frame decision, gDagCam its eye).
    if (sun && dec.tessyAtlasDag) { c.gFlags |= kFlagCameraCut; }
    // tessy.clusterCull: a cluster that holds no sample of its view goes -- the camera's runs on the render target (b1's
    // jittered matrix, SceneRenderer fills it every frame), the lamps by ViewRects, the partitions by their matrices. Not
    // the cluster view (it culls nothing).
    const bool rectCull = tessy::g_clusterCull && (sun ? (partitionSrv.ptr != 0 && sunTexels > 0.0f)
                                                       : camera ? (byRun && camHzbParams_.gCamViewRect[2] > 0)
                                                                : viewRect_.Valid());
    if (rectCull) { c.gFlags |= kFlagRectCull; }
    c.gRectSize.x = c.gRectSize.y = sun ? sunTexels : 0.0f;
    c.gRectCountAt = sun ? kTessySunCounterOffset + 16u : kTessyRectCulledOffset;
    std::memcpy(c.gStaticViews, dec.tessyStaticViews.data(), sizeof(c.gStaticViews));
    c.gDagOn = byRun ? (dec.tessyCamDag ? 1u : 0u) : (!camera && dec.tessyAtlasDag ? 1u : 0u);
    for (int i = 0; i < 4; ++i) { c.gDagCam[i] = dec.tessyDagCam[i]; }
    c.gDagNear = 0.01f; // 1 cm: a sphere around the camera takes its leaves
    c.gDagBand = tessy::g_lodBand ? 1u : 0u;
    // The rows (RAW) and their caster ids: main, static, camera, the SDSM partitions (the main pair's rows 0..3).
    static constexpr std::size_t kArgsSet[kTessyAtlasRowSets] = { 0u, 16u, 7u, 0u };
    static constexpr std::size_t kListSet[kTessyAtlasRowSets] = { 1u, 17u, 8u, 1u };
    // N5: the camera's runs test their clusters against last frame's pyramid too, when the two-pass HZB is on.
    const bool camHzb = byRun && dec.tessyCamHzb;
    c.gCamDeferCap = camHzb ? kTessyCamDeferCap : 0u;
    CameraHzbParams hzb = camHzbParams_;
    hzb.gCamHzbOn = camHzb ? 1u : 0u;
    // The camera's runs are a handful of groups with thousands of tests each: the 1024-thread twin. (The SDSM partitions
    // are split instead -- 16 groups a partition, each a slice of its virtual groups.)
    Material* const kernel = (camera && tessyCameraCullMat_) ? tessyCameraCullMat_.get() : tessyAtlasCullMat_.get();
    auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(AtlasCullCB)), render::kConstantBufferAlignment);
    auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
    if (!cb0.cpu || !cb1.cpu || !kernel) { return; }
    std::memcpy(cb0.cpu, &c, sizeof(c));
    std::memcpy(cb1.cpu, &hzb, sizeof(hzb));
    auto h = renderer->GetRenderContextPool()->Acquire();
    RenderContext& rc = h.ref();
    rc.cbv[0] = cb0.gpu;
    rc.cbv[1] = cb1.gpu;
    // A volatile table has no holes: the placeholders the cull uses where a frame has no pyramid / no run table.
    const D3D12_CPU_DESCRIPTOR_HANDLE prevHzb = (camHzb && camHzbPrevSrv_.ptr != 0) ? camHzbPrevSrv_ : renderer->GetDeferredForFrame().shadowSRV;
    rc.srvTable[0] = renderer->StageSrvUavTable({ InstanceReadSrv(f), sun ? frustumSrv : viewFrustums_.Srv(f), TessyClusterSrv(), TessyVgSrv(), GroupLodMegaSrv(),
                                                  tessyVgRun_.Valid() ? tessyVgRun_.Srv(f) : TessyVgSrv(), // read by the camera's runs alone
                                                  prevHzb, TessyClusterLodSrv(), TessyDagGroupSrv(), CasterLodSrv(f),
                                                  TessyDagLevelSrv(), TessyDagSphereSrv(),
                                                  viewDag_.Valid() ? viewDag_.Srv(f) : TessyDagSphereSrv(), // N7e: t12
                                                  // t13: the runs' command order, read by the camera's runs alone
                                                  tessyRunCmds_.Valid() ? tessyRunCmds_.Srv(f) : TessyVgSrv(),
                                                  // t14 / t15: tessy.clusterCull's matrices -- the partitions (the sun's
                                                  // row set), the lamps' views (placeholders where unread)
                                                  partitionSrv.ptr != 0 ? partitionSrv : TessyVgSrv(),
                                                  viewRect_.Valid() ? viewRect_.Srv(f) : TessyVgSrv() }).gpu;
    rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[kArgsSet[rowSet] * render::kFrameCount + f], cullUav_[kListSet[rowSet] * render::kFrameCount + f],
                                                  TessyAtlasDescriptor(f, 0u), TessyAtlasDescriptor(f, 1u), TessyAtlasDescriptor(f, 2u),
                                                  TessyAtlasDescriptor(f, 3u), TessyAtlasDescriptor(f, 6u) }).gpu;
    rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
    kernel->Bind(cl, rc);
    cl->Dispatch(views * c.gSplit, 1, 1); // one group per view (the camera: per run; the sun: kTessySunSplit per partition)
}

D3D12_CPU_DESCRIPTOR_HANDLE ShadowGpuData::TessySrv(UINT slot) const
{
    if (!tessyTables_.tessyReady_ || !tessyTables_.tessyHeap_ || !megaReady_) { return {}; }
    D3D12_CPU_DESCRIPTOR_HANDLE h = tessyTables_.tessyHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * tessyTables_.tessyHeapIncr_;
    return h;
}
