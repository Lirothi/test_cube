// TessyAtlas: the Tessy atlas's buffers and their descriptors, its stats readback. (Architecture plan R8.3 split them
// out of ShadowGpuData's definition into ShadowGpuData_Tessy.cpp; R19.2b made the atlas a type of its own.)
#include "rendering/shadows/TessyAtlas.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <utility>
#include "core/logging/Log.h"
#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/GpuAlloc.h"                   // gpu::CreateCommittedResource, CreateDescriptorHeap, MemTag
#include "rendering/shadows/GpuScene.h" // R19.7: the scene the moved binders read
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include "core/task/TaskSystem.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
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
#include "rhi/DeferredRelease.h"      // R16.9: an outgrown ring, the old mega buffers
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

void TessyAtlas::EnsureStatsReadback(ID3D12Device* dev)
{
    if (tessyAtlasStatsReadback_ || !dev) { return; }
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
    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowTessy, L"Tessy.AtlasStatsReadback",
                                            IID_PPV_ARGS(tessyAtlasStatsReadback_.GetAddressOf()))))
    {
        tessyAtlasStatsReadback_.Reset();
        return;
    }
    tessyAtlasStatsFrame_.fill(0);
}

void TessyAtlas::PollStats(std::uint64_t now)
{
    // As PollHzbStats: the slot of frame N - kFrameCount, whose fence passed in this frame's BeginFrame.
    if (!tessyAtlasStatsReadback_) { return; }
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

// Tessy N4: the atlas views' cluster buffers -- fixed sizes, one region a frame each, created once (GPU-idle: the
// cluster tables' upload) and kept. Descriptors per frame: [0] records UAV, [1] view info UAV, [2] args RAW UAV,
// [3] counters RAW UAV, [4] records SRV, [5] view info SRV.
void TessyAtlas::EnsureResources(ID3D12Device* dev, ResourceDeclarations decls)
{
    if (!dev || tessyAtlasHeap_) { return; }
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
        out.Attach(decls, std::move(res), D3D12_RESOURCE_STATE_COMMON, name);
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
            dev->CreateUnorderedAccessView(res, nullptr, &ud, Descriptor(f, slot));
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
            dev->CreateShaderResourceView(res, &sd, Descriptor(f, slot));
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
            dev->CreateUnorderedAccessView(tessyAtlasCounter_.Get(), nullptr, &ud, Descriptor(f, 8u));
        }
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE TessyAtlas::Descriptor(UINT frame, UINT slot) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = tessyAtlasHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(frame * kTessyAtlasDescriptorsPerFrame + slot) * tessyAtlasIncr_;
    return h;
}

// tessy.sdsm: the partitions' records of groups with clusters, cluster by cluster -- the atlas kernel's row set 3 over
// rows 0..views against the analyze's 16 planes, kTessySunSplit 256-thread groups a partition (each a slice of its
// virtual groups and its own run). The SDSM counters are cleared first (the main cull and the camera's post pass used the
// rest of the region). `empty`: the re-cull did not run -- every run is written empty, so the draw reads nothing stale.
void TessyAtlas::RecordTessySunCull_(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                     const ShadowCull::DirectionalCullDecisions& dec, bool empty)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    GPU_SCOPE(cl, ProfilerScopes::kTessySunCull);
    if (dec.tessySunClear) // the main cull zeroed nothing this frame (no Tessy row set there): its own range
    {
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        const D3D12_CPU_DESCRIPTOR_HANDLE counterUav = Descriptor(f, 8u);
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ counterUav }).gpu, counterUav, tessyAtlasCounter_.Get(), zero,
                                         0, nullptr);
        renderer->UAVBarrier(cl, tessyAtlasCounter_.Get());
    }
    renderer->UAVBarrier(cl, scene.cull_.visibleList_.buffer.Get()); // the re-cull's appends, read by the kernel
    ShadowCull::CullDecisions sun{};
    sun.localViews = dec.views;
    for (int i = 0; i < 4; ++i) { sun.tessyWind0[i] = dec.tessyWind0[i]; sun.tessyWind1[i] = dec.tessyWind1[i]; }
    sun.tessyAtlasDag = dec.tessySunDag; // the camera's cut (RecordTessyAtlasCull: kFlagCameraCut)
    for (int i = 0; i < 4; ++i) { sun.tessyDagCam[i] = dec.tessyDagCam[i]; }
    RecordTessyAtlasCull(scene, renderer, cl, sun, GpuScene::kTessySunRowSet, dec.planeSrv, empty, dec.partitionSrv, dec.tileTexels);
    renderer->UAVBarrier(cl, scene.cull_.indirectArgs_.buffer.Get());
    renderer->UAVBarrier(cl, tessyAtlasVisible_.Get());
    renderer->UAVBarrier(cl, tessyAtlasArgs_.Get());
}

void TessyAtlas::RecordTessySunDraw(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                    std::uint32_t partition, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessySunFrame_ || !renderer || !cl || viewCB == 0 || partition >= render::kShadowViewCeiling) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const tm = scene.Draws().TessyAtlasMeshMaterial();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !tm || !meshSig) { return; }
    GPU_SCOPE(cl, ProfilerScopes::kTessySunDraw);
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    ctx.srvTable[0] = TessyAtlasDrawTable(scene, renderer, f);
    // The partition's kTessySunSplit runs (one per cull group), one DispatchMesh each: b0 names the run, the triangle
    // cull and the tile's content rect (BindShadowTarget's viewport).
    const float texels = renderer->ShadowTileContentTexels();
    std::uint32_t texelBits;
    std::memcpy(&texelBits, &texels, sizeof(texelBits));
    for (std::uint32_t s = 0; s < GpuScene::kTessySunSplit; ++s)
    {
        const std::uint32_t row = GpuScene::kTessySunRowSet * render::kShadowViewCeiling + partition * GpuScene::kTessySunSplit + s;
        ctx.constants[0] = { row, tessy::g_vsmMsCull & 1u, texelBits, texelBits };
        tm->Bind(cl, ctx, false);
        renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlasArgs_.Get(),
            static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
    }
}

// The cluster draws' table (TESSY_ATLAS_MS, TESSY_VIEW), staged once a frame for every view under drawTableMutex_ (the
// views record on workers in parallel): Instances (+ CasterGroup, GroupMask), the records, the mega VB, the meshlet
// tables, the runs (+ the masked albedos on the table path).
D3D12_GPU_DESCRIPTOR_HANDLE TessyAtlas::TessyAtlasDrawTable(GpuScene& scene, Renderer* renderer, UINT f)
{
    std::lock_guard<std::mutex> lock(drawTableMutex_);
    const std::uint64_t frame = renderer->GetTotalFrameNumber();
    if (tessyAtlasTableFrame_ != frame)
    {
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 25> tbl{};
        size_t n = 0;
        tbl[n++] = scene.InstanceReadSrv(f);
        if (scene.Draws().MaskedShadowsActive()) { tbl[n++] = scene.CasterGroupSrv(); tbl[n++] = scene.Draws().GroupMaskSrv(); }
        tbl[n++] = Descriptor(f, 4u);
        tbl[n++] = scene.MegaVertexRawSrv();
        tbl[n++] = scene.TessyMeshletSrv();
        tbl[n++] = scene.TessyClusterVertsSrv();
        tbl[n++] = scene.TessyClusterTrisSrv();
        tbl[n++] = Descriptor(f, 5u);
        if (scene.Draws().MaskedShadowsActive() && !scene.Draws().MaskedShadowsBindless())
        {
            for (std::uint32_t a = 0; a < scene.Draws().MaskedAlbedoCount() && n < tbl.size(); ++a) { tbl[n++] = scene.Draws().MaskedAlbedoSrvs()[a]; }
        }
        tessyAtlasTable_ = renderer->StageSrvUavTable(tbl, n).gpu;
        tessyAtlasTableFrame_ = frame;
    }
    return tessyAtlasTable_;
}

// Tessy's cluster view: the camera row's records (row set 2), one colour per cluster or meshlet, into the scene colour
// and depth Main_DebugDraw bound (reversed-Z, read only). b0's bit 31 picks meshlets.
bool TessyAtlas::RecordTessyView(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                 D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    if (!tessyViewFrame_ || !renderer || !cl || viewCB == 0) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    Material* const m = scene.Draws().MaskedShadowsActive() ? tessyViewMaskedMat_.get() : tessyViewMat_.get();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !m || !meshSig) { return false; }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = TessyAtlasDrawTable(scene, renderer, f);
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    ctx.srvTable[0] = table;
    // Under N5 the camera row set holds tessy.camSplit rows per G-buffer PSO run (what the clusters drew); alone, the one row.
    const std::uint32_t rows = scene.camGbuf_.tessyGbufFrame_ ? scene.camGbuf_.tessyGbufRows_ * scene.camGbuf_.tessyCamSplit_ : 1u;
    for (std::uint32_t r = 0; r < rows; ++r)
    {
        const std::uint32_t row = GpuScene::kTessyCameraRowSet * render::kShadowViewCeiling + r;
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
void TessyAtlas::RecordTessyAtlasCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                      const ShadowCull::CullDecisions& dec, std::uint32_t rowSet,
                                      D3D12_CPU_DESCRIPTOR_HANDLE frustumSrv, bool empty,
                                      D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv, float sunTexels)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    const bool camera = rowSet == GpuScene::kTessyCameraRowSet;
    const bool sun = rowSet == GpuScene::kTessySunRowSet; // tessy.sdsm: the SDSM partitions, rows 0.. of the main pair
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
    static_assert(sizeof(AtlasCullCB::gStaticViews) == sizeof(ShadowCull::ViewMask), "a ViewMask is gStaticViews' rows");
    static_assert(offsetof(AtlasCullCB, gStaticViews) == 144u, "tessy_atlas_cull_cs.hlsl AtlasCullCB: gStaticViews at 144");
    static_assert(sizeof(AtlasCullCB) == 144u + sizeof(ShadowCull::ViewMask), "AtlasCullCB mirrors tessy_atlas_cull_cs.hlsl's");
    static constexpr std::uint32_t kFlagKeepRows = 1u, kFlagNoCull = 2u, kFlagClusterId = 4u, kFlagByRun = 8u, // the kernel's
                                   kFlagLevelId = 16u, kFlagOrdered = 32u, kFlagCameraCut = 64u, kFlagRectCull = 128u;
    AtlasCullCB c{};
    c.gNumGroups = empty ? 0u : scene.numVirtualGroups_;
    c.gFirstView = rowSet == 0u ? render::kShadowViewCascades : 0u; // the main rows by view slot, S7's by slot - cascades
    c.gNumViews = views;
    c.gRowSet = rowSet;
    c.gViewStride = render::kShadowViewCeiling;
    // The camera's frustum sits past the capacity's views (shadow_cull_cs gCamView); the cluster view alone reads none;
    // the SDSM partitions' planes are their own buffer's 0..
    c.gFrustumFirst = camera ? (byRun ? render::MaxShadowViews() : 0u) : sun ? 0u : render::kShadowViewCascades;
    c.gPlanes = sun ? 16u : 6u;
    c.gSplit = sun ? GpuScene::kTessySunSplit : byRun ? std::max(dec.tessyCamSplit, 1u) : 1u;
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
                                                       : camera ? (byRun && scene.camGbuf_.camHzbParams_.gCamViewRect[2] > 0)
                                                                : scene.cull_.viewRect_.Valid());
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
    CameraIndirectGBuffer::CameraHzbParams hzb = scene.camGbuf_.camHzbParams_;
    hzb.gCamHzbOn = camHzb ? 1u : 0u;
    // The camera's runs are a handful of groups with thousands of tests each: the 1024-thread twin. (The SDSM partitions
    // are split instead -- 16 groups a partition, each a slice of its virtual groups.)
    Material* const kernel = (camera && tessyCameraCullMat_) ? tessyCameraCullMat_.get() : tessyAtlasCullMat_.get();
    auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(AtlasCullCB)), render::kConstantBufferAlignment);
    auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraIndirectGBuffer::CameraHzbParams)), render::kConstantBufferAlignment);
    if (!cb0.cpu || !cb1.cpu || !kernel) { return; }
    std::memcpy(cb0.cpu, &c, sizeof(c));
    std::memcpy(cb1.cpu, &hzb, sizeof(hzb));
    auto h = renderer->GetRenderContextPool()->Acquire();
    RenderContext& rc = h.ref();
    rc.cbv[0] = cb0.gpu;
    rc.cbv[1] = cb1.gpu;
    // A volatile table has no holes: the placeholders the cull uses where a frame has no pyramid / no run table.
    const D3D12_CPU_DESCRIPTOR_HANDLE prevHzb = (camHzb && scene.camGbuf_.camHzbPrevSrv_.ptr != 0) ? scene.camGbuf_.camHzbPrevSrv_ : renderer->GetDeferredForFrame().shadowSRV;
    rc.srvTable[0] = renderer->StageSrvUavTable({ scene.InstanceReadSrv(f), sun ? frustumSrv : scene.cull_.viewFrustums_.Srv(f), scene.TessyClusterSrv(), scene.TessyVgSrv(), scene.GroupLodMegaSrv(),
                                                  scene.camGbuf_.tessyVgRun_.Valid() ? scene.camGbuf_.tessyVgRun_.Srv(f) : scene.TessyVgSrv(), // read by the camera's runs alone
                                                  prevHzb, scene.TessyClusterLodSrv(), scene.TessyDagGroupSrv(), scene.CasterLodSrv(f),
                                                  scene.TessyDagLevelSrv(), scene.TessyDagSphereSrv(),
                                                  scene.cull_.viewDag_.Valid() ? scene.cull_.viewDag_.Srv(f) : scene.TessyDagSphereSrv(), // N7e: t12
                                                  // t13: the runs' command order, read by the camera's runs alone
                                                  scene.camGbuf_.tessyRunCmds_.Valid() ? scene.camGbuf_.tessyRunCmds_.Srv(f) : scene.TessyVgSrv(),
                                                  // t14 / t15: tessy.clusterCull's matrices -- the partitions (the sun's
                                                  // row set), the lamps' views (placeholders where unread)
                                                  partitionSrv.ptr != 0 ? partitionSrv : scene.TessyVgSrv(),
                                                  scene.cull_.viewRect_.Valid() ? scene.cull_.viewRect_.Srv(f) : scene.TessyVgSrv() }).gpu;
    rc.uavTable[0] = renderer->StageSrvUavTable({ scene.cull_.cullUav_[kArgsSet[rowSet] * render::kFrameCount + f], scene.cull_.cullUav_[kListSet[rowSet] * render::kFrameCount + f],
                                                  Descriptor(f, 0u), Descriptor(f, 1u), Descriptor(f, 2u),
                                                  Descriptor(f, 3u), Descriptor(f, 6u) }).gpu;
    rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
    kernel->Bind(cl, rc);
    cl->Dispatch(views * c.gSplit, 1, 1); // one group per view (the camera: per run; the sun: kTessySunSplit per partition)
}

// R19.7: the cluster cull kernels (tessy.atlas, the camera row's 1024-thread twin) and the cluster view's PSOs, once with
// the GPU scene's shader resources (were GpuScene::EnsureShaderResources' blocks).
void TessyAtlas::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/tessy_atlas_cull_cs.hlsl";
        cd.csEntry = "CSMain";
        tessyAtlasCullMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!tessyAtlasCullMat_ || !tessyAtlasCullMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "tessy_atlas_cull_cs.hlsl did not build a PSO (tessy.atlas off)");
            tessyAtlasCullMat_.reset();
        }
        // The camera row's twin: a handful of groups (the G-buffer's PSO runs), thousands of tests each.
        cd.defines.emplace_back("TESSY_CULL_THREADS", "1024");
        tessyCameraCullMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!tessyCameraCullMat_ || !tessyCameraCullMat_->GetPipelineState())
        {
            LOG_WARNING(logging::LogCategory::RenderShadow, "tessy_atlas_cull_cs.hlsl (1024 threads) did not build a PSO: the camera row takes the 256-thread kernel");
            tessyCameraCullMat_.reset();
        }
    }
    // Tessy's cluster view: the TESSY_VIEW mesh shader -- the state the shadow PSOs' desc carried when it was made
    // after them (R19.7: they are IndirectShadowDraws' now): shadow_indirect_csm.hlsl, MSMain, no input layout.
    if (renderer->RhiDevice().SupportsMeshShaders())
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/shadow_indirect_csm.hlsl";
        gd.msEntry = "MSMain";
        gd.inputLayoutKey = "";
        // The cluster view (tessy::g_debugView): the same mesh shader in colour over the lit frame -- the scene colour
        // and the deferred depth (reversed-Z: GREATER_EQUAL, read only), nudged toward the camera by the slope so the
        // very triangles the G-buffer drew pass the test; no shadow bias, no linear depth.
        gd.defines.clear();
        gd.defines.emplace_back("TESSY_ATLAS_MS", "1");
        gd.defines.emplace_back("TESSY_VIEW", "1");
        gd.numRT = 1;
        gd.rtvFormats[0] = renderer->GetSceneColorFormat();
        gd.dsvFormat = render::kDeferredDepthFormat;
        gd.depth.DepthEnable = TRUE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        gd.raster.DepthBias = 16;
        gd.raster.SlopeScaledDepthBias = 1.0f;
        tessyViewMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!tessyViewMat_ || !tessyViewMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_VIEW mesh shader PSO FAILED (no cluster view)");
            tessyViewMat_.reset();
        }
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        tessyViewMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!tessyViewMaskedMat_ || !tessyViewMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_VIEW masked mesh shader PSO FAILED (no cluster view)");
            tessyViewMaskedMat_.reset();
        }
    }
}

// R19.7: PrepareCullPass's decision about the atlas views' clusters (Tessy N4, N7e's DAG cut), verbatim.
void TessyAtlas::DecideAtlas(GpuScene& scene, ShadowCull::CullDecisions& dec, bool readbackWanted, bool viewDagValid,
                             RenderGraphPassContext& ctx)
{
    Material* atlasMat = scene.Draws().TessyAtlasMeshMaterial();
    dec.tessyAtlas = tessy::g_enabled && tessy::g_atlas && dec.localCompact && !readbackWanted && scene.TessyReady() &&
                     tessyAtlasCullMat_ && atlasMat && atlasMat->GetPipelineState() && tessyAtlasHeap_ &&
                     dec.localViews <= render::kShadowViewCeiling && ctx.renderer &&
                     ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
    scene.Draws().SetTessyAtlasFrame(dec.tessyAtlas);
    // Tessy N7e: the atlas views cut the cluster DAG (tessy.lod) by each view's light and texels (cull_.viewDag_).
    dec.tessyAtlasDag = dec.tessyAtlas && tessy::g_lod && scene.Tables().DagGroups() > 0u && viewDagValid;
    if (!readbackWanted && dec.tessyAtlasDag != tessyAtlasDagLogged_)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the lamps' atlases draw {} (frame {})",
                 dec.tessyAtlasDag ? "the cluster DAG's cut" : "the discrete LODs", ctx.renderer->GetTotalFrameNumber());
        tessyAtlasDagLogged_ = dec.tessyAtlasDag;
    }
    {
        const char* verdict = dec.tessyAtlas ? "on" : !tessy::g_enabled ? "off (tessy.enabled 0)"
            : !tessy::g_atlas ? "off (tessy.atlas 0)"
            : !dec.localCompact ? "classic -- no compacted atlas views this frame (VSM, or the compaction is off)"
            : readbackWanted ? nullptr // the one validation frame: not an event
            : !scene.TessyReady() ? "classic -- no caster mesh has clusters"
            : (!atlasMat || !tessyAtlasCullMat_) ? "classic -- no atlas mesh shader PSO (no mesh shader tier, or it failed)"
            : "classic -- the buffers or the DispatchMesh signature are missing";
        if (verdict && verdict != tessyAtlasLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.atlas: {} (frame {})", verdict, ctx.renderer->GetTotalFrameNumber());
            tessyAtlasLogged_ = verdict;
        }
    }
}

// R19.7: PrepareCullPass's decision about the cluster view (Main_DebugDraw), verbatim; `wanted`: tessy.debug asks for it.
void TessyAtlas::DecideView(GpuScene& scene, ShadowCull::CullDecisions& dec, bool wanted, RenderGraphPassContext& ctx)
{
    Material* viewMat = scene.Draws().MaskedShadowsActive() ? tessyViewMaskedMat_.get() : tessyViewMat_.get();
    const bool viewPso = tessyAtlasCullMat_ && viewMat && viewMat->GetPipelineState();
    dec.tessyView = wanted && scene.TessyReady() && viewPso && tessyAtlasHeap_ && ctx.renderer &&
                    ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
    tessyViewFrame_ = dec.tessyView;
    tessyViewMode_ = tessy::g_debugView;
    tessyViewVerdict_ = dec.tessyView ? (tessyViewMode_ == 2u ? "on (meshlets)" : tessyViewMode_ == 3u ? "on (levels)" : "on (clusters)")
        : !tessy::g_enabled ? "off (tessy.enabled 0)"
        : tessy::g_debugView == 0u ? "off"
        : !dec.gbuffer ? "off -- the camera's indirect G-buffer is off this frame (the view reads its cull row)"
        : !scene.TessyReady() ? "off -- no caster mesh has clusters"
        : !viewPso ? "off -- no cluster view PSO (no mesh shader tier, or it failed)"
        : "off -- the buffers or the DispatchMesh signature are missing";
    if (tessyViewVerdict_ != tessyViewLogged_)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "tessy.view: {} (frame {})", tessyViewVerdict_,
                 ctx.renderer->GetTotalFrameNumber());
        tessyViewLogged_ = tessyViewVerdict_;
    }
}

// R19.7: PrepareDirectionalCullPass's decision about the SDSM partitions' clusters (tessy.sdsm), verbatim.
void TessyAtlas::DecideSun(GpuScene& scene, ShadowCull::DirectionalCullDecisions& dec, std::uint32_t views,
                           RenderGraphPassContext& ctx)
{
    Material* const sunMat = scene.Draws().TessyAtlasMeshMaterial();
    const bool pso = (tessyCameraCullMat_ || tessyAtlasCullMat_) && sunMat && sunMat->GetPipelineState();
    // tessy.lod turns the partitions' clusters on for itself, as it does the camera's: the cut reaches the shadow only
    // through them.
    const bool sunWanted = tessy::g_sdsm || scene.Camera().TessyCameraDagThisFrame();
    dec.tessySun = tessy::g_enabled && sunWanted && scene.TessyReady() && pso && tessyAtlasHeap_ &&
                   views <= render::kShadowViewCeiling && ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
    tessySunFrame_ = dec.tessySun;
    dec.tessySunClear = dec.tessySun && !tessyCountersCleared_;
    // tessy.lod: the camera's DAG cut, drawn by the partitions too (UE's rule for LODs: the shadow takes the LOD the
    // main view picked) -- with their discrete tier a far palm's shadow had LOD3's thinned fronds under a crown the
    // camera drew from the cut (wind_test aerial: 2.4 % of the frame over 8 levels, the floor 0-0.7 %). It costs the
    // SDSM cull + draw 0.015-0.06 ms (finer casters); tessy.sunCut:0 = the discrete tier, the A/B.
    dec.tessySunDag = dec.tessySun && scene.Camera().TessyCameraDagThisFrame() && tessy::g_sunCameraCut;
    for (int i = 0; i < 4; ++i) { dec.tessyDagCam[i] = scene.Camera().TessyDagCamThisFrame()[i]; }
    tessySunVerdict_ = dec.tessySun ? (dec.tessySunDag ? "on (the camera's DAG cut)" : "on")
        : !tessy::g_enabled ? "off (tessy.enabled 0)"
        : !sunWanted ? "off (tessy.sdsm 0)"
        : !scene.TessyReady() ? "classic -- no caster mesh has clusters"
        : !pso ? "classic -- no atlas mesh shader PSO (no mesh shader tier, or it failed)"
        : "classic -- the buffers or the DispatchMesh signature are missing";
    if (tessySunVerdict_ != tessySunLogged_)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "tessy.sdsm: {} (frame {})", tessySunVerdict_,
                 ctx.renderer->GetTotalFrameNumber());
        tessySunLogged_ = tessySunVerdict_;
    }
}

// The five buffers a cluster cull writes (the kernel binds the camera's deferred list on every row set: `camDeferred` is
// its state -- written by the main cull, read by the camera's post pass).
void TessyAtlas::UseForCull(RenderGraphPassContext& ctx, D3D12_RESOURCE_STATES camDeferred) const
{
    ctx.Use(tessyCamDeferred_.Get(), camDeferred);
    ctx.Use(tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

// As a cull's consume leaves them: every cluster draw after reads them so.
void TessyAtlas::UseForDraws(RenderGraphPassContext& ctx, bool camDeferred) const
{
    if (camDeferred) { ctx.Use(tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
    ctx.Use(tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
}

// The counters out to the readback after the consume (read kFrameCount frames later, PollStats): false without one.
bool TessyAtlas::PrepareStatsCopy(RenderGraphPassContext& ctx)
{
    EnsureStatsReadback(ctx.renderer ? ctx.renderer->GetDevice() : nullptr);
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    const bool stats = tessyAtlasStatsReadback_ != nullptr && f < render::kFrameCount;
    if (stats)
    {
        ctx.Use(tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        tessyAtlasStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
    }
    return stats;
}

// The claim cursors and counters of every row set start at zero (the main cull, on the frames it takes clusters).
void TessyAtlas::RecordClearCounters(Renderer* renderer, ID3D12GraphicsCommandList* cl, UINT f)
{
    const UINT zero[4] = { 0u, 0u, 0u, 0u };
    const D3D12_CPU_DESCRIPTOR_HANDLE counterUav = Descriptor(f, 3u);
    cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ counterUav }).gpu, counterUav,
                                     tessyAtlasCounter_.Get(), zero, 0, nullptr);
    renderer->UAVBarrier(cl, tessyAtlasCounter_.Get());
}

void TessyAtlas::RecordOutputBarriers(Renderer* renderer, ID3D12GraphicsCommandList* cl)
{
    renderer->UAVBarrier(cl, tessyAtlasVisible_.Get());
    renderer->UAVBarrier(cl, tessyAtlasArgs_.Get());
}

void TessyAtlas::RecordStatsCopy(ID3D12GraphicsCommandList* cl, UINT f)
{
    cl->CopyBufferRegion(tessyAtlasStatsReadback_.Get(), static_cast<UINT64>(f) * kTessyAtlasCounterBytes, tessyAtlasCounter_.Get(),
                         static_cast<UINT64>(f) * kTessyAtlasCounterBytes, kTessyAtlasCounterBytes);
}

// The SDSM counters behind the main cull's in the frame's readback slot.
void TessyAtlas::RecordSunStatsCopy(ID3D12GraphicsCommandList* cl, UINT f)
{
    const UINT64 at = static_cast<UINT64>(f) * kTessyAtlasCounterBytes + kTessySunCounterOffset;
    cl->CopyBufferRegion(tessyAtlasStatsReadback_.Get(), at, tessyAtlasCounter_.Get(), at, kTessySunCounterBytes);
}
