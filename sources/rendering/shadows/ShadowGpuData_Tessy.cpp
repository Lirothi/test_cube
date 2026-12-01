// ShadowGpuData: Tessy -- the atlas's cull and draw, the sun's cluster cull and draw, the
// cluster view, the atlas's stats. (The cluster tables are TessyClusterTables.cpp since R19.2a.)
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
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ counterUav }).gpu, counterUav, tessyAtlas_.tessyAtlasCounter_.Get(), zero,
                                         0, nullptr);
        renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasCounter_.Get());
    }
    renderer->UAVBarrier(cl, cull_.visibleList_.buffer.Get()); // the re-cull's appends, read by the kernel
    CullDecisions sun{};
    sun.localViews = dec.views;
    for (int i = 0; i < 4; ++i) { sun.tessyWind0[i] = dec.tessyWind0[i]; sun.tessyWind1[i] = dec.tessyWind1[i]; }
    sun.tessyAtlasDag = dec.tessySunDag; // the camera's cut (RecordTessyAtlasCull: kFlagCameraCut)
    for (int i = 0; i < 4; ++i) { sun.tessyDagCam[i] = dec.tessyDagCam[i]; }
    RecordTessyAtlasCull(renderer, cl, sun, kTessySunRowSet, dec.planeSrv, empty, dec.partitionSrv, dec.tileTexels);
    renderer->UAVBarrier(cl, cull_.indirectArgs_.buffer.Get());
    renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasVisible_.Get());
    renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasArgs_.Get());
}

void ShadowGpuData::RecordTessySunDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t partition,
                                       D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessyAtlas_.tessySunFrame_ || !renderer || !cl || viewCB == 0 || partition >= render::kShadowViewCeiling) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const tm = MaskedShadowsActive() ? draws_.tessyAtlasMeshMaskedMat_.get() : draws_.tessyAtlasMeshMat_.get();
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
        renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlas_.tessyAtlasArgs_.Get(),
            static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
    }
}

void ShadowGpuData::PollTessyAtlasStats(Renderer* renderer)
{
    if (renderer) { tessyAtlas_.PollStats(renderer->GetTotalFrameNumber()); }
}

// The cluster draws' table (TESSY_ATLAS_MS, TESSY_VIEW), staged once a frame for every view under draws_.drawTablesMutex_ (the
// views record on workers in parallel): Instances (+ CasterGroup, GroupMask), the records, the mega VB, the meshlet
// tables, the runs (+ the masked albedos on the table path).
D3D12_GPU_DESCRIPTOR_HANDLE ShadowGpuData::TessyAtlasDrawTable(Renderer* renderer, UINT f)
{
    std::lock_guard<std::mutex> lock(draws_.drawTablesMutex_);
    const std::uint64_t frame = renderer->GetTotalFrameNumber();
    if (tessyAtlas_.tessyAtlasTableFrame_ != frame)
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
            for (std::uint32_t a = 0; a < draws_.maskedAlbedoCount_ && n < tbl.size(); ++a) { tbl[n++] = draws_.maskedAlbedoSrvs_[a]; }
        }
        tessyAtlas_.tessyAtlasTable_ = renderer->StageSrvUavTable(tbl, n).gpu;
        tessyAtlas_.tessyAtlasTableFrame_ = frame;
    }
    return tessyAtlas_.tessyAtlasTable_;
}

// Tessy's cluster view: the camera row's records (row set 2), one colour per cluster or meshlet, into the scene colour
// and depth Main_DebugDraw bound (reversed-Z, read only). b0's bit 31 picks meshlets.
bool ShadowGpuData::RecordTessyView(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessyAtlas_.tessyViewFrame_ || !renderer || !cl || viewCB == 0) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const m = MaskedShadowsActive() ? tessyAtlas_.tessyViewMaskedMat_.get() : tessyAtlas_.tessyViewMat_.get();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !m || !meshSig) { return false; }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = TessyAtlasDrawTable(renderer, f);
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    ctx.srvTable[0] = table;
    // Under N5 the camera row set holds tessy.camSplit rows per G-buffer PSO run (what the clusters drew); alone, the one row.
    const std::uint32_t rows = camGbuf_.tessyGbufFrame_ ? camGbuf_.tessyGbufRows_ * camGbuf_.tessyCamSplit_ : 1u;
    for (std::uint32_t r = 0; r < rows; ++r)
    {
        const std::uint32_t row = kTessyCameraRowSet * render::kShadowViewCeiling + r;
        ctx.constants[0] = { row | (tessyAtlas_.tessyViewMode_ == 2u ? 0x80000000u : tessyAtlas_.tessyViewMode_ == 3u ? 0x40000000u : 0u), 0u, 0u, 0u };
        m->Bind(cl, ctx, false);
        renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlas_.tessyAtlasArgs_.Get(),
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
    if (camera && tessyAtlas_.tessyViewFrame_ && tessyAtlas_.tessyViewMode_ == 3u) { c.gFlags |= kFlagLevelId; } // the cluster view's "Levels"
    // The camera's records in the classic draw's order (tessy_atlas_cull_cs Sweep: coplanar surfaces of two meshes must
    // resolve their depth tie the same way every frame); a shadow row writes depth alone and keeps the atomics.
    if (camera && tessy::g_ordered) { c.gFlags |= kFlagOrdered; }
    // The SDSM partitions cut the DAG exactly as the camera did (dagOn from the camera's frame decision, gDagCam its eye).
    if (sun && dec.tessyAtlasDag) { c.gFlags |= kFlagCameraCut; }
    // tessy.clusterCull: a cluster that holds no sample of its view goes -- the camera's runs on the render target (b1's
    // jittered matrix, SceneRenderer fills it every frame), the lamps by ViewRects, the partitions by their matrices. Not
    // the cluster view (it culls nothing).
    const bool rectCull = tessy::g_clusterCull && (sun ? (partitionSrv.ptr != 0 && sunTexels > 0.0f)
                                                       : camera ? (byRun && camGbuf_.camHzbParams_.gCamViewRect[2] > 0)
                                                                : cull_.viewRect_.Valid());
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
    CameraHzbParams hzb = camGbuf_.camHzbParams_;
    hzb.gCamHzbOn = camHzb ? 1u : 0u;
    // The camera's runs are a handful of groups with thousands of tests each: the 1024-thread twin. (The SDSM partitions
    // are split instead -- 16 groups a partition, each a slice of its virtual groups.)
    Material* const kernel = (camera && tessyAtlas_.tessyCameraCullMat_) ? tessyAtlas_.tessyCameraCullMat_.get() : tessyAtlas_.tessyAtlasCullMat_.get();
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
    const D3D12_CPU_DESCRIPTOR_HANDLE prevHzb = (camHzb && camGbuf_.camHzbPrevSrv_.ptr != 0) ? camGbuf_.camHzbPrevSrv_ : renderer->GetDeferredForFrame().shadowSRV;
    rc.srvTable[0] = renderer->StageSrvUavTable({ InstanceReadSrv(f), sun ? frustumSrv : cull_.viewFrustums_.Srv(f), TessyClusterSrv(), TessyVgSrv(), GroupLodMegaSrv(),
                                                  camGbuf_.tessyVgRun_.Valid() ? camGbuf_.tessyVgRun_.Srv(f) : TessyVgSrv(), // read by the camera's runs alone
                                                  prevHzb, TessyClusterLodSrv(), TessyDagGroupSrv(), CasterLodSrv(f),
                                                  TessyDagLevelSrv(), TessyDagSphereSrv(),
                                                  cull_.viewDag_.Valid() ? cull_.viewDag_.Srv(f) : TessyDagSphereSrv(), // N7e: t12
                                                  // t13: the runs' command order, read by the camera's runs alone
                                                  camGbuf_.tessyRunCmds_.Valid() ? camGbuf_.tessyRunCmds_.Srv(f) : TessyVgSrv(),
                                                  // t14 / t15: tessy.clusterCull's matrices -- the partitions (the sun's
                                                  // row set), the lamps' views (placeholders where unread)
                                                  partitionSrv.ptr != 0 ? partitionSrv : TessyVgSrv(),
                                                  cull_.viewRect_.Valid() ? cull_.viewRect_.Srv(f) : TessyVgSrv() }).gpu;
    rc.uavTable[0] = renderer->StageSrvUavTable({ cull_.cullUav_[kArgsSet[rowSet] * render::kFrameCount + f], cull_.cullUav_[kListSet[rowSet] * render::kFrameCount + f],
                                                  TessyAtlasDescriptor(f, 0u), TessyAtlasDescriptor(f, 1u), TessyAtlasDescriptor(f, 2u),
                                                  TessyAtlasDescriptor(f, 3u), TessyAtlasDescriptor(f, 6u) }).gpu;
    rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
    kernel->Bind(cl, rc);
    cl->Dispatch(views * c.gSplit, 1, 1); // one group per view (the camera: per run; the sun: kTessySunSplit per partition)
}

D3D12_CPU_DESCRIPTOR_HANDLE ShadowGpuData::TessySrv(UINT slot) const
{
    return megaReady_ ? tessyTables_.Srv(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
