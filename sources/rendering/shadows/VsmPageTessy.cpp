// VsmPageTessy: the VSM page render's Tessy -- the cluster cull's runs, survivors and counters, the two kernels, the
// decisions they take and the counters' readback. (Architecture plan R20.3a: out of VirtualShadowMap, bodies verbatim;
// VirtualShadowMap_Render.cpp calls them at the places they were.)
#include "rendering/shadows/VsmPageTessy.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // offsetof
#include <cstdint>
#include <cstring>
#include "core/logging/Log.h"
#include "core/memory/MemTags.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "rhi/GpuAlloc.h"
#include "rhi/RenderContext.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/RenderContextPool.h" // the cluster draw's context
#include "rendering/core/RenderGraphPassContext.h" // R23.1: the pass context, not the graph
#include "rendering/core/ComputeDispatch.h"
#include "rendering/meshes/Mesh.h" // VertexPNTUV
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/TessySettings.h"
#include "rendering/shadows/VsmBuffers.h"
#include "materials/Material.h"

using vsm::CreateUavUintBuffer;

// Tessy N3: fixed-size buffers (kTessyRunCap / kTessyVisibleCap), created once with the render resources. The
// counters rest UAV like pageArgCount_; the survivors rest NPS (the draw's read) -- the pass declares both.
// R20.3a: was VirtualShadowMap::EnsureTessyResources.
void VsmPageTessy::Create(Renderer* renderer)
{
    if (!renderer || !renderer->GetDevice()) { return; }
    if (tessyRuns_ && tessyVisible_ && tessyStats_ && tessyHeap_ && tessyReadback_[0]) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    if (!tessyRuns_)
    {
        tessyRuns_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, kTessyRunCap * 4u, L"Tessy.Runs"),
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    }
    if (!tessyVisible_)
    {
        tessyVisible_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, kTessyVisibleCap * 4u, L"Tessy.Visible"),
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr);
    }
    if (!tessyStats_)
    {
        tessyStats_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, kTessyStatsUints, L"Tessy.Stats"),
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    }
    if (!tessyRuns_ || !tessyVisible_ || !tessyStats_) { return; }
    if (!tessyReadback_[0])
    {
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kTessyStatsUints * sizeof(std::uint32_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (UINT i = 0; i < render::kFrameCount; ++i)
        {
            if (SUCCEEDED(gpu::CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowTessy, L"Tessy.StatsReadback", IID_PPV_ARGS(tessyReadback_[i].GetAddressOf()))))
            {
                void* p = nullptr;
                if (SUCCEEDED(tessyReadback_[i]->Map(0, nullptr, &p))) { tessyReadbackPtr_[i] = static_cast<const std::uint32_t*>(p); }
            }
            tessyReadbackFrame_[i] = 0;
        }
    }
    if (!tessyHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 4;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowTessy, L"Tessy.VsmHeap", IID_PPV_ARGS(tessyHeap_.GetAddressOf()))) || !tessyHeap_)
        {
            tessyHeap_.Reset();
            return;
        }
        const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE base = tessyHeap_->GetCPUDescriptorHandleForHeapStart();
        tessyRunsUav_ = { base.ptr };
        tessyVisibleUav_ = { base.ptr + incr };
        tessyVisibleSrv_ = { base.ptr + 2u * incr };
        tessyStatsUav_ = { base.ptr + 3u * incr };
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = kTessyRunCap;
        ud.Buffer.StructureByteStride = 4u * sizeof(std::uint32_t);
        dev->CreateUnorderedAccessView(tessyRuns_.Get(), nullptr, &ud, tessyRunsUav_);
        ud.Buffer.NumElements = kTessyVisibleCap;
        dev->CreateUnorderedAccessView(tessyVisible_.Get(), nullptr, &ud, tessyVisibleUav_);
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = kTessyVisibleCap;
        sd.Buffer.StructureByteStride = 4u * sizeof(std::uint32_t);
        dev->CreateShaderResourceView(tessyVisible_.Get(), &sd, tessyVisibleSrv_);
        D3D12_UNORDERED_ACCESS_VIEW_DESC rd{};
        rd.Format = DXGI_FORMAT_R32_TYPELESS;
        rd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        rd.Buffer.NumElements = kTessyStatsUints;
        rd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(tessyStats_.Get(), nullptr, &rd, tessyStatsUav_);
    }
}

// R20.3a: VirtualShadowMap::EnsureShaderResources' two lines, with its makeCompute.
void VsmPageTessy::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    auto makeCompute = [&](const wchar_t* file)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = file;
        cd.csEntry = "CSMain";
        return mm->GetOrCreateCompute(renderer, cd);
    };
    // Tessy N3: the cluster cull. Optional -- without it every caster stays on the classic page draw.
    tessyCullMat_ = makeCompute(L"shaders/tessy_vsm_cull_cs.hlsl");
    // N6: the mesh shader draw's DispatchMesh arguments. Optional -- without it tessy.raster 1 draws through the VS.
    tessyMsArgsMat_ = makeCompute(L"shaders/tessy_ms_args_cs.hlsl");
}

// R20.3a: VirtualShadowMap::ReleaseResources' lines.
void VsmPageTessy::Release()
{
    tessyRuns_.Reset(); // Tessy N3: the cull's buffers go with the pool
    tessyVisible_.Reset();
    tessyStats_.Reset();
    tessyHeap_.Reset();
    tessyRunsUav_ = tessyVisibleUav_ = tessyVisibleSrv_ = tessyStatsUav_ = {};
    for (UINT i = 0; i < render::kFrameCount; ++i)
    {
        tessyReadback_[i].Reset();
        tessyReadbackPtr_[i] = nullptr;
        tessyReadbackFrame_[i] = 0;
    }
}

// R20.3a: VirtualShadowMap::ComputePageRenderDecisions' Tessy lines (after the scatter's and the single draw's).
void VsmPageTessy::Decide(VsmPageRenderDecisions& d, GpuScene* gpuScene) const
{
    // Tessy N3. The counters run every frame they exist (N0's pair counter); the cluster path needs the scatter
    // (runs are made from its buckets), the single draw (the packed page id the VS reads), the tables and the mega
    // buffers they index (a 52-byte vertex: the VS fetches it by hand), the cull and both draw PSOs, the buffers.
    d.tessyStats = tessyStats_ && tessyStatsUav_.ptr != 0;
    Material* tessyMat = gpuScene->Draws().IndirectShadowTessyMaterial();
    d.tessyOffReason = !(tessy::g_enabled && tessy::g_vsm) ? ""
        : !d.scatterActive ? "the page scatter is off"
        : !d.singleDraw ? "the single-draw page render is off"
        : !gpuScene->Mega().TessyReady() ? "no caster mesh has clusters" // singleDraw above holds the mega buffer
        : gpuScene->Mega().MegaStride() != sizeof(VertexPNTUV) ? "the mega vertex buffer is not VertexPNTUV"
        : (!tessyCullMat_ || !tessyCullMat_->GetPipelineState()) ? "the cluster cull PSO failed"
        : (!tessyMat || !tessyMat->GetPipelineState()) ? "the VSM_TESSY PSO failed"
        : (!d.tessyStats || !tessyRuns_ || !tessyVisible_ || tessyRunsUav_.ptr == 0) ? "the cluster buffers are missing"
        : "";
    d.tessy = tessy::g_enabled && tessy::g_vsm && d.tessyOffReason[0] == '\0';
    // N6: the mesh shader rasterizer, when asked for and everything it needs exists (the signature is PrepareRenderPass's).
    Material* tessyMeshMat = gpuScene->Draws().IndirectShadowTessyMeshMaterial();
    d.tessyMsOffReason = (!d.tessy || !tessy::g_vsmMeshShader) ? ""
        : !tessyMeshMat ? "no mesh shader PSO (no mesh shader tier, or it failed)"
        : !tessyMeshMat->GetPipelineState() ? "the mesh shader PSO failed"
        : (!tessyMsArgsMat_ || !tessyMsArgsMat_->GetPipelineState()) ? "the DispatchMesh args PSO failed"
        : "";
    d.tessyMs = d.tessy && tessy::g_vsmMeshShader && d.tessyMsOffReason[0] == '\0';
    d.tessyMsCull = d.tessyMs ? (tessy::g_vsmMsCull & 1u) : 0u;
    d.tessyLod = d.tessy && tessy::g_lod && gpuScene->Mega().Tables().DagGroups() > 0u; // N7c
    // The clipmap pages cut the DAG with the CAMERA's eye and threshold while the camera draws that cut (the SDSM
    // partitions' tessy.sunCut rule). Cut by its own texels, a coarser level drew a coarser surface than the receiver's
    // -- up to tessy.lodShadowTexels of ITS texels above it -- and SMRT's rays, which walk out of the receiver's level into
    // the coarser ones, met that surface: the sand at 17:00 dark and hatched, edged where the level changes (owner,
    // 2026-10-31, cam 45.20 4.51 42.03). Both off -- tessy.lod 0 or vsm.smrtRayCount 0 -- it was clean.
    // Decided by the settings alone, not by whether the camera's runs drew the cut this frame: a switch flushes the cache.
    d.tessyLodCamCut = d.tessyLod && tessy::g_vsmCameraCut && gpuScene->Camera().TessyDagCamThisFrame()[3] > 0.0f;
    if (d.tessyLodCamCut)
    {
        for (int i = 0; i < 4; ++i) { d.tessyDagCam[i] = gpuScene->Camera().TessyDagCamThisFrame()[i]; }
    }
}

// R20.3a: VirtualShadowMap::PrepareRenderPass' Tessy head; true = the DAG's cut changed (the caller flushes).
bool VsmPageTessy::Prepare(VsmPageRenderDecisions& d, Renderer* renderer, GpuScene* gpuScene)
{
    bool flush = false;
    // Tessy N3: the cluster draw's command signature, made here on the builder's thread (the record may be a worker's).
    if (d.tessy && (!renderer || !renderer->RhiDevice().DrawCommandSignature()))
    {
        d.tessy = false;
        d.tessyMs = false;
        d.tessyOffReason = "the DRAW command signature failed";
    }
    if (d.tessyMs && !renderer->RhiDevice().DispatchMeshCommandSignature())
    {
        d.tessyMs = false;
        d.tessyMsOffReason = "the DISPATCH_MESH command signature failed";
    }
    tessyOffReason_ = d.tessyOffReason; // the readout's (the builder's cross-frame state)
    tessyMsOffReason_ = d.tessyMsOffReason;
    // N7c: the DAG's cut and the discrete LOD draw different geometry -- a page cached under one is stale under the other,
    // and so is one cached at another tessy.lodShadowTexels.
    const float lodKey = d.tessyLod ? std::max(tessy::g_lodShadowTexels, 0.01f) : 0.0f;
    if (lodKey != tessyLodKeyLast_ || d.tessyLodCamCut != tessyLodCamCutLast_)
    {
        const bool switched = (lodKey != 0.0f) != (tessyLodKeyLast_ != 0.0f);
        if (d.tessyLodCamCut != tessyLodCamCutLast_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the VSM clipmap pages cut the DAG {}; page cache flushed",
                     d.tessyLodCamCut ? "with the camera's eye (the receiver's clusters)" : "by their own texels");
        }
        tessyLodKeyLast_ = lodKey;
        tessyLodCamCutLast_ = d.tessyLodCamCut;
        flush = true;
        if (switched)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: VSM pages (clipmap and local) draw {} ({} groups with a DAG); "
                     "page cache flushed", d.tessyLod ? "the cluster DAG's cut" : "the discrete LODs' clusters", gpuScene->Mega().Tables().DagGroups());
        }
    }
    // Tessy N3 (plan 4.7): a switch of the path re-renders every page once. The depth must come out the same either
    // way, but a measurement right after a switch would otherwise read a pool half drawn by the other path.
    if (d.tessy != tessyLast_ || d.tessyMs != tessyMsLast_)
    {
        d.forceAll = 1u;
        tessyLast_ = d.tessy;
        tessyMsLast_ = d.tessyMs;
    }
    return flush;
}

void VsmPageTessy::LogVerdict(const VsmPageRenderDecisions& d, Renderer* renderer)
{
    // An event per change of the verdict: whether tessy.vsm draws clusters, and if not, why.
    {
        const char* verdict = d.tessy ? "on" : !tessy::g_enabled ? "off (tessy.enabled 0)"
                            : (tessy::g_vsm ? tessyOffReason_ : "off (tessy.vsm 0)");
        if (verdict != tessyLoggedReason_ && renderer)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.vsm: {}{} (frame {})", d.tessy ? "" : "classic path -- ",
                     verdict, renderer->GetTotalFrameNumber());
            tessyLoggedReason_ = verdict;
        }
        // N6: and how they are rasterized.
        const char* raster = !d.tessy ? nullptr : d.tessyMs ? "mesh shader"
                           : (tessy::g_vsmMeshShader ? tessyMsOffReason_ : "vertex shader (tessy.raster 0)");
        if (raster && raster != tessyMsLoggedReason_ && renderer)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.raster: {}{} (frame {})",
                     (d.tessyMs || !tessy::g_vsmMeshShader) ? "" : "vertex shader -- ", raster,
                     renderer->GetTotalFrameNumber());
            tessyMsLoggedReason_ = raster;
        }
    }
}

void VsmPageTessy::StampReadback(const VsmPageRenderDecisions& d, UINT tf, std::uint64_t frame)
{
    if (d.tessyStats && tf < render::kFrameCount && tessyReadback_[tf])
    {
        tessyReadbackFrame_[tf] = frame;
        tessyReadbackOn_[tf] = d.tessy;
        tessyReadbackMs_[tf] = d.tessyMs;
    }
}

void VsmPageTessy::UseAtBase(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const
{
    // Tessy N3: the counters (cleared + counted by the setup, the cull) and the cull's runs and survivors -- all
    // written as UAVs between this point and the consume point; the cull reads the page outputs through theirs.
    if (d.tessyStats) { ctx.Use(tessyStats_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    if (d.tessy)
    {
        ctx.Use(tessyRuns_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}

void VsmPageTessy::UseAtConsume(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const
{
    // Tessy N3: the counters are the cluster draw's args and the readback's source; the survivors its VS input.
    if (d.tessyStats) { ctx.Use(tessyStats_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE); }
    if (d.tessy) { ctx.Use(tessyVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
}

void VsmPageTessy::RecordClear(Renderer* renderer, ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec)
{
    // Tessy N3: the counters (and the cluster draw's args) start every frame at zero, the same way.
    if (dec.tessyStats)
    {
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ tessyStatsUav_ }).gpu,
                                         tessyStatsUav_, tessyStats_.Get(), zero, 0, nullptr);
        renderer->UAVBarrier(cl, tessyStats_.Get());
    }
}

void VsmPageTessy::RecordCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                              const VsmPageRenderDecisions& dec, UINT f, const CullInputs& in)
{
    // Tessy N3: the cluster cull of the runs the setup just appended -- before the consume point, so it reads the
    // runs, the list and the projections through the UAVs they were written with (tessy_vsm_cull_cs.hlsl).
    if (dec.tessy)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmTessyCull);
        renderer->UAVBarrier(cl, tessyRuns_.Get());
        renderer->UAVBarrier(cl, tessyStats_.Get());
        struct CullCB
        {
            std::uint32_t runCap, groups, windPad, validate, msCull, msMeshlets;
            std::uint32_t dagOn;  // N7c: the cluster DAG's cut on clipmap pages
            float dagTexels;      // ...the shadow texels a cluster's error may span (x the page's texel size in metres)
            std::uint32_t rectCull; // tessy.clusterCull: a cluster that holds no texel centre of its page goes
            std::uint32_t dagCamCut; // tessy.vsmCameraCut: a clipmap page cuts the DAG with the camera's eye ...
            float dagNear;           // ... floored at this distance (the camera row's, GpuScene)
            std::uint32_t padDag;
            float dagCam[4];         // ... and threshold (GpuScene::TessyDagCamThisFrame), a 16-byte row of its own
        };
        static_assert(offsetof(CullCB, dagCam) == 48, "tessy_vsm_cull_cs.hlsl CullCB: gDagCam starts a 16-byte row");
        RecordComputeDispatch(renderer, cl, tessyCullMat_.get(), static_cast<UINT>(sizeof(CullCB)),
            [&](std::uint8_t* dst)
            {
                const CullCB c{ kTessyRunCap, kTessyCullGroups, std::min(tessy::g_vsmWindPad, 2u),
                                tessy::g_vsmValidate ? 1u : 0u, dec.tessyMsCull, dec.tessyMs ? 1u : 0u,
                                dec.tessyLod ? 1u : 0u, tessy::g_lodShadowTexels, tessy::g_clusterCull ? 1u : 0u,
                                dec.tessyLodCamCut ? 1u : 0u, 0.01f, 0u,
                                { dec.tessyDagCam[0], dec.tessyDagCam[1], dec.tessyDagCam[2], dec.tessyDagCam[3] } };
                std::memcpy(dst, &c, sizeof(c));
            },
            // t4/t5: the mega buffers, read only by the pad's validator (tessy.validate); t6-t8 the DAG (N7c).
            { gpuScene->InstanceReadSrv(f), gpuScene->Mega().TessyClusterSrv(), gpuScene->Mega().TessyVgSrv(),
              gpuScene->Mega().GroupLodMegaSrv(), gpuScene->Mega().MegaVertexRawSrv(), gpuScene->Mega().MegaIndexSrv(),
              gpuScene->Mega().TessyClusterLodSrv(), gpuScene->Mega().TessyDagGroupSrv(), gpuScene->Mega().TessyDagLevelSrv(),
              gpuScene->Mega().TessyDagSphereSrv() },
            { tessyRunsUav_, in.pageVisibleListUav, in.pageProjUav, tessyVisibleUav_, tessyStatsUav_ },
            D3D12_GPU_DESCRIPTOR_HANDLE{},
            kTessyCullGroups * kComputeDispatchGroupSize, kComputeDispatchGroupSize, // numthreads(8, 8): one group per slot
            tessyVisible_.Get());
        renderer->UAVBarrier(cl, tessyStats_.Get());
        // N6: the count -> DispatchMesh's (x, y, 1) at TessyStats bytes 80..91, and the last row's tail marked dead.
        if (dec.tessyMs)
        {
            RecordComputeDispatch(renderer, cl, tessyMsArgsMat_.get(), {}, { tessyStatsUav_, tessyVisibleUav_ },
                                  D3D12_GPU_DESCRIPTOR_HANDLE{}, 1u, 1u, tessyStats_.Get());
            renderer->UAVBarrier(cl, tessyVisible_.Get());
        }
    }
}

void VsmPageTessy::RecordReadback(ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec, UINT f)
{
    // Tessy N0/N3: the counters are final here (setup and cull are behind the point) -- out to this slot's readback.
    if (dec.tessyStats && tessyReadback_[f])
    {
        cl->CopyBufferRegion(tessyReadback_[f].Get(), 0, tessyStats_.Get(), 0, kTessyStatsUints * sizeof(std::uint32_t));
    }
}

void VsmPageTessy::RecordDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                              const VsmPageRenderDecisions& dec, UINT f, bool maskedActive,
                              D3D12_CPU_DESCRIPTOR_HANDLE pageProjSrv)
{
    // Tessy N3: the surviving clusters into the same pages -- one DrawInstanced(128 * 3, N) whose args the cull
    // counted (TessyStats bytes 0..15). Same viewport and target; its own PSO and table (VSM_PAGE's with the
    // cluster inputs after PageProj), its own context, so pass B below re-binds the page PSO from `ctx` unchanged.
    if (dec.tessy)
    {
        GPU_SCOPE(cl, ProfilerScopes::kVsmTessyDraw);
        // N6: the mesh shader twin takes the same table; its args are TessyStats bytes 80..91 (tessy_ms_args_cs).
        Material* tessyMat = dec.tessyMs ? gpuScene->Draws().IndirectShadowTessyMeshMaterial()
                                         : gpuScene->Draws().IndirectShadowTessyMaterial();
        auto tessyHandle = renderer->GetRenderContextPool()->Acquire();
        RenderContext& tctx = tessyHandle.ref();
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 27> tbl{};
        size_t n = 0;
        tbl[n++] = gpuScene->InstanceReadSrv(f);   // t0
        if (maskedActive)
        {
            tbl[n++] = gpuScene->CasterGroupSrv(); // t1
            tbl[n++] = gpuScene->Draws().GroupMaskSrv();   // t2
        }
        tbl[n++] = pageProjSrv;                     // t3 masked / t1
        tbl[n++] = tessyVisibleSrv_;
        tbl[n++] = gpuScene->Mega().MegaVertexRawSrv();
        tbl[n++] = gpuScene->Mega().MegaIndexSrv();
        tbl[n++] = gpuScene->Mega().TessyClusterSrv();
        tbl[n++] = gpuScene->Mega().TessyMeshletSrv();
        tbl[n++] = gpuScene->Mega().TessyClusterVertsSrv();
        tbl[n++] = gpuScene->Mega().TessyClusterTrisSrv();
        if (maskedActive && !gpuScene->Draws().MaskedShadowsBindless())
        {
            const std::uint32_t albedos = gpuScene->Draws().MaskedAlbedoCount();
            const auto& src = gpuScene->Draws().MaskedAlbedoSrvs();
            for (std::uint32_t a = 0; a < albedos && n < tbl.size(); ++a) { tbl[n++] = src[a]; } // t11..
        }
        tctx.srvTable[0] = renderer->StageSrvUavTable(tbl, n).gpu;
        tessyMat->Bind(cl, tctx, false);
        if (dec.tessyMs)
        {
            renderer->ExecuteIndirect(cl, renderer->RhiDevice().DispatchMeshCommandSignature(), 1, tessyStats_.Get(), 80, nullptr, 0);
        }
        else
        {
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            renderer->ExecuteIndirect(cl, renderer->RhiDevice().DrawCommandSignature(), 1, tessyStats_.Get(), 0, nullptr, 0);
        }
    }
}

void VsmPageTessy::Poll(std::uint64_t want)
{
    // Tessy N0/N3: the same slot rule for the cluster counters (byte layout: tessy_vsm_cull_cs.hlsl).
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (tessyReadbackFrame_[s] != want || want == 0 || !tessyReadbackPtr_[s]) { continue; }
        const std::uint32_t* c = tessyReadbackPtr_[s];
        TessyStats t{};
        t.records = c[1];
        t.clusters = c[24];
        t.runs = c[4];
        t.wholePairs = c[5];
        t.wholeTris = c[6];
        t.tessyPairs = c[7];
        t.tessyWholeTris = c[8];
        t.clustersTested = c[9];
        t.clusterTris = c[10];
        t.clustersLost = c[11];
        t.runsLost = c[12];
        t.padMisses = c[13];
        t.padMissMaxUm = c[14];
        t.padNeedCm = c[15];
        t.padGotCm = c[16];
        t.padMaxOffCm = c[17];
        t.padDCm = c[18];
        t.padFCm = c[19];
        t.rectCulled = c[25];
        t.tessyOn = tessyReadbackOn_[s];
        t.tessyMs = tessyReadbackMs_[s];
        t.valid = true;
        tessyStatsLast_ = t;
        tessyReadbackFrame_[s] = 0;
        if (t.clustersLost > 0u)
        {
            LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                "tessy: {} surviving clusters did not fit the {}-cluster list this frame -- their shadow is missing",
                t.clustersLost, kTessyVisibleCap);
        }
        break;
    }
}
