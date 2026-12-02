// VirtualShadowMap: the pool and its resources (the physical pages, the page table, the view data, the allocation,
// render, HZB and Tessy buffers). Architecture plan R8.4 split the class's definition by responsibility (bodies
// unchanged): the page requests are VirtualShadowMap_Request.cpp, the page table VirtualShadowMap_PageTable.cpp, the
// page render VirtualShadowMap_Render.cpp.
#include "rendering/shadows/VirtualShadowMap.h"
#include "rendering/shadows/VsmBuffers.h" // R20.2b: vsm::CreateUavUintBuffer, shared with the allocator
#include "rendering/core/RenderStats.h"
#include "core/logging/Log.h"
#include "rhi/TextureCreate.h"
#include "rhi/GpuAlloc.h"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h" // GPU_SCOPE(kVsmPageSetup): per-page cull sub-scope
#include "rendering/core/Renderer.h"
#include "rendering/core/RenderGraph.h" // PrepareRequestPass takes a RenderGraphPassContext&
#include "rendering/core/ComputeDispatch.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::kMaxShadowLods (per-view shadow LOD table)
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N3: tessy::g_vsm
#include "core/diagnostics/ArtifactWriter.h" // logs/vsm_pages.log (g_logPageStats file mirror)
#include <chrono>
#include "rendering/wind/WindState.h" // W5: wind params copied into each page's shadow view CB
#include "shaders/shared/shader_types.h"
#include "shaders/shared/vsm_scatter.h" // ScatterCB's fields, once (R5.3)
#include "shaders/shared/vsm_water_mask.h" // WaterMaskCB's fields, once (R5.3)
#include "shaders/shared/vsm_propagate.h" // PropagateCB's fields, once (R5.3)
#include "materials/Texture2D.h"

using vsm::CreateUavUintBuffer;

void VirtualShadowMap::EnsureResources(Renderer* renderer)
{
    if (IsAllocated()) { return; }
    if (!renderer || !renderer->GetDevice()) { return; }
    ID3D12Device* dev = renderer->GetDevice();

    // Plan S9e: every view-sized thing below takes the capacity's view count NOW, and keeps it until the next re-create.
    views_ = vsm::MaxVirtualViews();
    lightCache_.Create(views_); // R20.2a: every view's light none, nothing parked or remapped, no distant view
    prevViewVp_.assign(views_, DirectX::XMFLOAT4X4{});
    prevViewVpValid_ = false;
    prevWindRigid_.assign(views_, 0u);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    // --- Physical page pool: one D32 depth atlas (R32_TYPELESS -> D32_FLOAT DSV + R32_FLOAT SRV).
    // 32-bit ON PURPOSE (was D16, 2026-08-21): float depth makes quantization negligible
    // (2^-24 of the range vs D16's 1.5e-5), which is what lets the directional constant depth
    // bias sit at ~0 with the receiver-plane bias doing the per-tap work — UE's configuration
    // (their pool is R32 too, via atomics). Cost: 32 -> 64 MB. The Legacy CSM/spot/point atlases
    // stay D16 — they keep their own tuned constant biases. PERSISTENT; the pool IS the cache. ---
    {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = vsm::kPoolTexelsX;
        rd.Height = vsm::kPoolTexelsY;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R32_TYPELESS;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT;
        cv.DepthStencil.Depth = 1.0f;

        if (FAILED(gpu::CreateCommittedTexture(dev, heap, D3D12_HEAP_FLAG_NONE, rd,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &cv, MemTag::ShadowVsm, L"VSM.PagePool", pagePool_.GetAddressOfForCreate())) || !pagePool_)
        {
            pagePool_.Reset();
            return;
        }
        pagePool_.DeclareCreated(renderer->Declarations(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"VSM.PagePool");
    }

    // --- Page table: StructuredBuffer<uint>[PageTableEntries()] (virtual page -> packed
    // physical page + resident flag). UAV (written by Step 20) + SRV (read by Steps 21/22). ---
    {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(PageTableEntries()) * sizeof(std::uint32_t);
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        // P12.2: COMMON at creation. Buffers are ALWAYS created in COMMON by D3D12 (GBV id=1328);
        // the resting state is declared below, and first use promotes into it.
        if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, MemTag::ShadowVsm, L"VSM.PageTable", IID_PPV_ARGS(pageTable_.GetAddressOfForCreate()))) || !pageTable_)
        {
            pageTable_.Reset();
            pagePool_.Reset();
            return;
        }
        pageTable_.DeclareCreated(renderer->Declarations(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"VSM.PageTable");
    }

    // --- Step 19 page-request bitfield: DEFAULT-heap UAV, 1 bit per virtual page. ---
    if (!requests_.CreateBuffer(dev, renderer->Declarations(), heap, RequestBufferWords())) // R20.1: in VsmPageRequests
    {
        pageTable_.Reset(); pagePool_.Reset();
        return;
    }

    // --- DSV for the pool (render pages into it, Step 22). ---
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.DsvHeap", IID_PPV_ARGS(dsvHeap_.GetAddressOf()))) || !dsvHeap_)
        {
            pagePool_.Reset(); pageTable_.Reset(); dsvHeap_.Reset();
            return;
        }
        poolDsv_ = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(pagePool_.Get(), &dsv, poolDsv_);
    }

    // --- Pool SRV + page-table SRV/UAV (one non-shader-visible heap; staged into the frame
    // heap by the passes that use them). ---
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 4; // poolSrv, pageTableSrv, pageTableUav, requestUav
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.SrvUavHeap", IID_PPV_ARGS(srvUavHeap_.GetAddressOf()))) || !srvUavHeap_)
        {
            pagePool_.Reset(); pageTable_.Reset(); requests_.ReleaseBuffer(); dsvHeap_.Reset(); srvUavHeap_.Reset();
            return;
        }
        const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE base = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
        poolSrv_ = base;
        pageTableSrv_ = { base.ptr + static_cast<SIZE_T>(1) * incr };
        pageTableUav_ = { base.ptr + static_cast<SIZE_T>(2) * incr };

        D3D12_SHADER_RESOURCE_VIEW_DESC poolSd{};
        poolSd.Format = DXGI_FORMAT_R32_FLOAT;
        poolSd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        poolSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        poolSd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(pagePool_.Get(), &poolSd, poolSrv_);

        D3D12_SHADER_RESOURCE_VIEW_DESC ptSd{};
        ptSd.Format = DXGI_FORMAT_UNKNOWN;
        ptSd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        ptSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        ptSd.Buffer.FirstElement = 0;
        ptSd.Buffer.NumElements = PageTableEntries();
        ptSd.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateShaderResourceView(pageTable_.Get(), &ptSd, pageTableSrv_);

        D3D12_UNORDERED_ACCESS_VIEW_DESC ptUd{};
        ptUd.Format = DXGI_FORMAT_UNKNOWN;
        ptUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ptUd.Buffer.FirstElement = 0;
        ptUd.Buffer.NumElements = PageTableEntries();
        ptUd.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateUnorderedAccessView(pageTable_.Get(), nullptr, &ptUd, pageTableUav_);

        requests_.CreateUav(dev, { base.ptr + static_cast<SIZE_T>(3) * incr }, RequestBufferWords()); // R20.1
    }

    // Step 20: the persistent page-allocation state (owner/last-frame/free-list/counters). R20.2b: the allocator's.
    allocator_.Create(renderer, views_);
    // Plan S9e: the per-view record ring.
    EnsureViewData(renderer);

    char buf[192];
    std::snprintf(buf, sizeof(buf),
        "[VSM] allocated: pool %ux%u D32 (%u pages), %u views, page table %u entries (%.2f MB pool).\n",
        vsm::kPoolTexelsX, vsm::kPoolTexelsY, vsm::kPoolPageCount, views_, PageTableEntries(),
        (static_cast<double>(vsm::kPoolTexelsX) * vsm::kPoolTexelsY * 4.0) / (1024.0 * 1024.0));
    logging::WriteRaw(logging::LogLevel::Info, logging::LogCategory::RenderShadow, buf);
}

void VirtualShadowMap::EnsureViewData(Renderer* renderer)
{
    if (viewData_ || views_ == 0u || !renderer || !renderer->GetDevice()) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    const UINT64 slotBytes = static_cast<UINT64>(views_) * sizeof(vsm::ViewGpuData);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = slotBytes * kViewDataSlots;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            MemTag::ShadowVsm, L"VSM.ViewData", IID_PPV_ARGS(viewData_.GetAddressOf()))) || !viewData_)
    {
        viewData_.Reset();
        return;
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{ 0, 0 };
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kViewDataSlots;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(viewData_->Map(0, &noRead, &mapped)) || !mapped ||
        FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.ViewDataHeap", IID_PPV_ARGS(viewDataHeap_.GetAddressOf()))) || !viewDataHeap_)
    {
        viewData_.Reset();
        viewDataHeap_.Reset();
        return;
    }
    viewDataPtr_ = static_cast<std::uint8_t*>(mapped);
    // Every record starts as the default a slot's write resets to: zero, the remap "keep".
    vsm::ViewGpuData def{};
    def.bits.w = vsm::kRemapKeep;
    for (std::uint32_t r = 0; r < views_ * kViewDataSlots; ++r)
    {
        std::memcpy(viewDataPtr_ + static_cast<size_t>(r) * sizeof(def), &def, sizeof(def));
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = viewDataHeap_->GetCPUDescriptorHandleForHeapStart();
    for (std::uint32_t s = 0; s < kViewDataSlots; ++s)
    {
        viewDataSrv_[s] = { base.ptr + static_cast<SIZE_T>(s) * incr };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.FirstElement = static_cast<UINT64>(s) * views_;
        sd.Buffer.NumElements = views_;
        sd.Buffer.StructureByteStride = sizeof(vsm::ViewGpuData);
        dev->CreateShaderResourceView(viewData_.Get(), &sd, viewDataSrv_[s]);
        viewDataHigh_[s] = 0u;
    }
}

void VirtualShadowMap::ReleaseResources()
{
    // Step 24b: free every VSM GPU allocation (pool + page table + request/alloc/render buffers +
    // their descriptor heaps + the readback ring) when switching to Legacy mode, so nothing VSM is
    // resident. MUST be called at GPU idle (the switch orchestration waits first) — a freed resource
    // referenced by an in-flight frame would fault. The compute PSOs (Materials) are KEPT: they cost
    // no pool memory and are reused if VSM is re-enabled. IsAllocated() goes false → all VSM passes +
    // sampling early-out. A later EnsureResources rebuilds everything (idempotent, guards cleared).
    pagePool_.Reset();
    pageTable_.Reset();
    dsvHeap_.Reset();
    srvUavHeap_.Reset();
    requests_.Release(); // R20.1: the bitfield, its first clear, the readback and the stats it published

    // R20.2b: the physical pages' buffers and views, the counters' readback, the dynamic resolution.
    allocator_.Release();

    pageProj_.Reset();
    pageDrawArgs_.Reset();
    renderHeap_.Reset();
    renderGroups_ = 0;
    cachedRung0Args_ = nullptr;
    // S5b.2: the pool pyramid and the pass-B set go with the pool.
    hzb_.vsmHzb_.Reset();
    hzb_.deferredPairs_.Reset();
    hzb_.hzbCounters_.Reset();
    hzb_.pageGroupCountB_.Reset();
    hzb_.pageDrawArgsB_.Reset();
    hzb_.pageArgCountB_.Reset();
    tessy_.Release(); // Tessy N3: the cull's buffers go with the pool (R20.3a: the page Tessy's)
    hzb_.hzbHeap_.Reset();
    hzb_.hzbSrv_ = hzb_.deferredPairsUav_ = hzb_.deferredPairsSrv_ = hzb_.hzbCountersUav_ = {};
    hzb_.pageGroupCountBUav_ = hzb_.pageGroupCountBSrv_ = hzb_.pageDrawArgsBUav_ = hzb_.pageArgCountBUav_ = {};
    for (UINT m = 0; m < VsmPageHzb::kHzbMips; ++m) { hzb_.hzbMipUav_[m] = {}; }
    hzb_.deferredCap_ = 0;
    hzb_.scatterGroupsB_ = 0;
    hzb_.hzbInvalidate_ = true;
    hzb_.hzbThisFrame_ = false;
    hzb_.lastRenderFrame_ = 0;
    hzb_.hzbLastBuildFrame_ = 0;
    for (UINT i = 0; i < render::kFrameCount; ++i)
    {
        hzb_.hzbReadback_[i].Reset();
        hzb_.hzbReadbackPtr_[i] = nullptr;
        hzb_.hzbReadbackFrame_[i] = 0;
    }
    hzb_.hzbStats_.fill(0);

    for (UINT i = 0; i < render::kFrameCount; ++i)
    {
        residentReadback_[i].Reset(); // releasing implicitly unmaps the persistent map
        residentReadbackPtr_[i] = nullptr;
        residentReadbackValid_[i] = false;
    }
    // Zero the cached CPU descriptor handles (their heaps are gone) so nothing stale is bound.
    poolDsv_ = poolSrv_ = pageTableSrv_ = pageTableUav_ = {};
    physOwnerSrv_ = rung0ArgsSrv_ = pageDrawArgsUav_ = pageProjUav_ = {};
    physOwnerPrevUav_ = {}; // S10c
    // S10c: the pool is gone, so is every view's light (a fresh pool starts with nothing to remap). Plan S9e: and the
    // view count with it -- the next EnsureResources sizes everything by the capacity of that moment.
    lightCache_.Release(); // R20.2a
    prevViewVp_.clear();
    prevViewVpValid_ = false;
    prevWindRigid_.clear();
    viewData_.Reset(); // S9e (releasing unmaps)
    viewDataPtr_ = nullptr;
    viewDataHeap_.Reset();
    for (std::uint32_t s = 0; s < kViewDataSlots; ++s) { viewDataSrv_[s] = {}; viewDataHigh_[s] = 0u; }
    views_ = 0u;
}

void VirtualShadowMap::EnsureShaderResources(Renderer* renderer)
{
    if (shaderResourcesTried_) { return; }
    shaderResourcesTried_ = true;
    if (!renderer || !renderer->GetMaterialManager()) { return; }

    auto* mm = renderer->GetMaterialManager();
    requests_.CreateShaders(renderer); // R20.1: the request kernels (clear, marks, water mask)
    allocator_.CreateShaders(renderer); // Step 20: page-allocation compute PSOs (R20.2b: the allocator's)
    auto makeCompute = [&](const wchar_t* file)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = file;
        cd.csEntry = "CSMain";
        return mm->GetOrCreateCompute(renderer, cd);
    };
    pageSetupMat_  = makeCompute(L"shaders/vsm_page_setup_cs.hlsl");
    // Spatial scatter cull (directional clipmap). Optional: if either fails to compile the setup
    // shader still culls those pages the brute-force way, so shadows stay correct (just slower).
    pageScatterClearMat_ = makeCompute(L"shaders/vsm_page_scatter_clear_cs.hlsl");
    pageScatterMat_      = makeCompute(L"shaders/vsm_page_scatter_cs.hlsl");
    // Occlusion plan S5b.2: the pool pyramid + the deferred-pair post cull. Optional -- without
    // them the scatter defers nothing and every page draws single-pass as before.
    hzb_.hzbBuildMat_ = makeCompute(L"shaders/vsm_hzb_build_cs.hlsl");
    hzb_.hzbPostMat_  = makeCompute(L"shaders/vsm_hzb_post_cs.hlsl");
    tessy_.CreateShaders(renderer); // Tessy N3: the cluster cull, N6's DispatchMesh args (R20.3a: the page Tessy's)

    // Page cache: the gated depth-clear graphics PSO (depth-only, ALWAYS-write z=1.0, no vertex input;
    // VS drives from SV_VertexID/SV_InstanceID). Optional — a failure just falls back to whole-pool clear.
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/vsm_page_clear.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = ""; // no IA input
        gd.topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.numRT = 0;
        gd.dsvFormat = DXGI_FORMAT_D32_FLOAT; // the pool's format (see EnsureResources)
        gd.depth.DepthEnable = TRUE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        gd.blend.RenderTarget[0].BlendEnable = FALSE;
        pageClearMat_ = mm->GetOrCreateGraphics(renderer, gd);
    }

    auto ok = [](const std::shared_ptr<Material>& m) { return m && m->GetPipelineState(); };
    if (!requests_.KernelsReady())
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "VSM page-request PSO creation FAILED (shader compile?)");
        requests_.DropKernels();
    }
    else if (!allocator_.KernelsReady() || !ok(pageSetupMat_))
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "VSM page-alloc/setup PSO creation FAILED (shader compile?)");
        allocator_.DropKernels(); pageSetupMat_.reset();
    }
    else
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "VSM page-request + page-alloc + page-setup shaders ready");
    }
    if (!ok(pageClearMat_))
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "VSM page-clear PSO creation FAILED (page cache off -> whole-pool clear)");
        pageClearMat_.reset();
    }
    if (!ok(hzb_.hzbBuildMat_) || !ok(hzb_.hzbPostMat_))
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "VSM HZB build/post PSO creation FAILED (light-space two-pass occlusion off)");
        hzb_.hzbBuildMat_.reset();
        hzb_.hzbPostMat_.reset();
    }
}

void VirtualShadowMap::EnsureFrameResources(Renderer* renderer, GpuScene* gpuScene)
{
    if (!renderer || !IsAllocated()) { return; }
    EnsureShaderResources(renderer);
    // Same guard the render path used to apply inline: without mesh groups / this frame's
    // Rung 0 args there is nothing to size the per-page buffers against, and the pass
    // early-outs anyway.
    if (gpuScene) { EnsureRenderResources(renderer, gpuScene); }
}

void VirtualShadowMap::EnsureRenderResources(Renderer* renderer, GpuScene* gpuScene)
{
    if (!renderer || !renderer->GetDevice() || !gpuScene) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    const std::uint32_t groups = gpuScene->MeshGroupCount();
    const std::uint32_t casters = gpuScene->CasterCount();
    ID3D12Resource* rung0Args = gpuScene->Cull().IndirectArgsBuffer();
    if (groups == 0 || !rung0Args) { return; }

    const std::uint32_t argUints = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / 4; // 5
    // Per-instance caster LOD: every [page][group] layout is really [page][virtual group],
    // where the scatter buckets each instance by its own receiver LOD -> x kMaxShadowLods.
    constexpr std::uint32_t kLods = render::kMaxShadowLods;
    if (!pageDrawArgs_ || groups > renderGroups_)
    {
        pageDrawArgs_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods * argUints, L"VSM.PageDrawArgs"), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr);
        renderGroups_ = groups;
        pageDrawArgsUav_ = {}; // force descriptor rebuild
    }
    if (!pageProj_)
    {
        // 64 uints (256 bytes) per page: a float4x4 + padding for root-CBV alignment.
        // Step 7 prereq: g_pageDrawSingle is RUNTIME-toggleable, and the two paths rest this
        // buffer in different states. Both are READ states and legally combine, so one
        // declaration covers either path and no re-declaration on toggle is needed.
        pageProj_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * 64u, L"VSM.PageProj"), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, nullptr);
        pageProjUav_ = {};
    }
    // Per-page-cull plan (Step 1): per (page, caster-slot) visible list, sized pool-pages x casters.
    // Allocated dormant here; the setup shader writes it and the draw binds it starting Step 2.
    // renderCasters_ is a CASTER count, as this test reads it. It used to hold the element count (casters x kLods), so the list did not
    // grow until the casters had quadrupled: past the level's count every (page, caster) slot of the pool's upper pages lay beyond the
    // buffer, the UAV dropped those writes, and those pages drew nothing -- lit rectangles in the shadows (found by dropping 2000 bodies,
    // docs/physics_plan.md PH2: 200 more casters lost 5 % of the shaded ground, 2000 lost 93 %; a switch to a larger level did the same).
    // A quarter of room when it GROWS, so spawning one at a time does not recreate ~60 MB each time; the first one is exact.
    if (!pageVisibleList_ || casters > renderCasters_)
    {
        const std::uint32_t room = std::max<std::uint32_t>(pageVisibleList_ ? casters + casters / 4u : casters, 1u);
        pageVisibleList_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * room * kLods, L"VSM.PageVisibleList"), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, nullptr); // kLods buckets per group, each sized for the whole group
        renderCasters_ = room;
        pageVisibleListUav_ = {}; // force descriptor rebuild
    }
    // Page-caching plan (Step 1): fixed-size (kPoolPageCount) caching buffers, allocated once.
    // physOwnerPrev_ = last frame's physOwner (new-page detect); perPageDirty_ = per-page dirty bit.
    if (!physOwnerPrev_)
    {
        physOwnerPrev_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PhysOwnerPrev"), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr);
        physOwnerPrevSrv_ = {};
        physOwnerPrevUav_ = {};
    }
    if (!perPageDirty_)
    {
        perPageDirty_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PerPageDirty"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        perPageDirtyUav_ = {}; perPageDirtySrv_ = {};
    }
    // Compacted draw args: the append counter / ExecuteIndirect count buffer (element 0 only).
    if (!pageArgCount_)
    {
        pageArgCount_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, 4u, L"VSM.PageArgCount"), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        pageArgCountUav_ = {};
    }
    // Spatial scatter cull: per (page, mesh-group) count/cursor + per-page dynamic-overlap flag.
    if (!pageGroupCount_ || groups > scatterGroups_)
    {
        pageGroupCount_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods, L"VSM.PageGroupCount"), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr);
        scatterGroups_ = groups;
        pageGroupCountUav_ = {}; pageGroupCountSrv_ = {};
    }
    if (!pageScatterDyn_)
    {
        pageScatterDyn_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount, L"VSM.PageScatterDyn"), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr);
        pageScatterDynUav_ = {}; pageScatterDynSrv_ = {};
    }
    if (!pageDrawArgs_ || !pageProj_ || !physOwnerPrev_ || !perPageDirty_ ||
        !pageGroupCount_ || !pageScatterDyn_) { return; }
    // S5b.2: the pool pyramid + the pass-B set (its own heap; failure just keeps the feature off).
    EnsureHzbResources(renderer, groups, casters);
    tessy_.Create(renderer); // Tessy N3: fixed sizes, its own heap; failure keeps tessy.vsm off

    // Resident-set readback ring (physOwner snapshots), persistently mapped.
    if (!residentReadback_[0])
    {
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(vsm::kPoolPageCount) * sizeof(std::uint32_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (UINT i = 0; i < render::kFrameCount; ++i)
        {
            if (SUCCEEDED(gpu::CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowVsm, L"VSM.ResidentReadback", IID_PPV_ARGS(residentReadback_[i].GetAddressOf()))))
            {
                void* p = nullptr;
                if (SUCCEEDED(residentReadback_[i]->Map(0, nullptr, &p))) { residentReadbackPtr_[i] = static_cast<const std::uint32_t*>(p); }
            }
        }
    }

    const bool needHeap = !renderHeap_ || cachedRung0Args_ != rung0Args ||
                          physOwnerSrv_.ptr == 0 || pageDrawArgsUav_.ptr == 0 || pageProjUav_.ptr == 0 ||
                          pageVisibleListUav_.ptr == 0 || physOwnerPrevSrv_.ptr == 0 ||
                          perPageDirtyUav_.ptr == 0 || perPageDirtySrv_.ptr == 0 ||
                          pageGroupCountUav_.ptr == 0 || pageGroupCountSrv_.ptr == 0 ||
                          pageScatterDynUav_.ptr == 0 || pageScatterDynSrv_.ptr == 0 ||
                          pageProjSrv_.ptr == 0 || pageArgCountUav_.ptr == 0 || physOwnerPrevUav_.ptr == 0;
    if (!needHeap) { return; }

    if (!renderHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        // + pageGroupCount UAV/SRV + pageScatterDyn UAV/SRV + pageProj SRV + argCount UAV + physOwnerPrev UAV (S10c)
        hd.NumDescriptors = 15;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.RenderHeap", IID_PPV_ARGS(renderHeap_.GetAddressOf()))) || !renderHeap_)
        {
            renderHeap_.Reset();
            return;
        }
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = renderHeap_->GetCPUDescriptorHandleForHeapStart();
    physOwnerSrv_       = { base.ptr + static_cast<SIZE_T>(0) * incr };
    rung0ArgsSrv_       = { base.ptr + static_cast<SIZE_T>(1) * incr };
    pageDrawArgsUav_    = { base.ptr + static_cast<SIZE_T>(2) * incr };
    pageProjUav_        = { base.ptr + static_cast<SIZE_T>(3) * incr };
    pageVisibleListUav_ = { base.ptr + static_cast<SIZE_T>(4) * incr };
    physOwnerPrevSrv_   = { base.ptr + static_cast<SIZE_T>(5) * incr };
    perPageDirtyUav_    = { base.ptr + static_cast<SIZE_T>(6) * incr };
    perPageDirtySrv_    = { base.ptr + static_cast<SIZE_T>(7) * incr };
    pageGroupCountUav_  = { base.ptr + static_cast<SIZE_T>(8) * incr };
    pageGroupCountSrv_  = { base.ptr + static_cast<SIZE_T>(9) * incr };
    pageScatterDynUav_  = { base.ptr + static_cast<SIZE_T>(10) * incr };
    pageScatterDynSrv_  = { base.ptr + static_cast<SIZE_T>(11) * incr };
    pageProjSrv_        = { base.ptr + static_cast<SIZE_T>(12) * incr };
    pageArgCountUav_    = { base.ptr + static_cast<SIZE_T>(13) * incr };
    physOwnerPrevUav_   = { base.ptr + static_cast<SIZE_T>(14) * incr }; // S10c: the page remap moves last frame's owner

    D3D12_SHADER_RESOURCE_VIEW_DESC oSd{};
    oSd.Format = DXGI_FORMAT_UNKNOWN;
    oSd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    oSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    oSd.Buffer.NumElements = vsm::kPoolPageCount;
    oSd.Buffer.StructureByteStride = sizeof(std::uint32_t);
    dev->CreateShaderResourceView(allocator_.PhysOwner(), &oSd, physOwnerSrv_);

    D3D12_SHADER_RESOURCE_VIEW_DESC aSd{};
    aSd.Format = DXGI_FORMAT_R32_TYPELESS;
    aSd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    aSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    aSd.Buffer.NumElements = static_cast<UINT>(rung0Args->GetDesc().Width / 4);
    aSd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    dev->CreateShaderResourceView(rung0Args, &aSd, rung0ArgsSrv_);

    D3D12_UNORDERED_ACCESS_VIEW_DESC dUd{};
    dUd.Format = DXGI_FORMAT_R32_TYPELESS;
    dUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    dUd.Buffer.NumElements = static_cast<UINT>(pageDrawArgs_->GetDesc().Width / 4);
    dUd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(pageDrawArgs_.Get(), nullptr, &dUd, pageDrawArgsUav_);

    D3D12_UNORDERED_ACCESS_VIEW_DESC pUd{};
    pUd.Format = DXGI_FORMAT_R32_TYPELESS;
    pUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    pUd.Buffer.NumElements = static_cast<UINT>(pageProj_->GetDesc().Width / 4);
    pUd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(pageProj_.Get(), nullptr, &pUd, pageProjUav_);

    // Single-draw page render: the same buffer as a StructuredBuffer<float4> for the VSM_PAGE VS.
    // The setup CS writes each page a 256-byte slot (root-CBV alignment) = 16 float4s, so page p's
    // matrix rows are elements p*16+0..3 and its wind tail elements p*16+12 and +13.
    D3D12_SHADER_RESOURCE_VIEW_DESC pSd{};
    pSd.Format = DXGI_FORMAT_UNKNOWN;
    pSd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    pSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    pSd.Buffer.NumElements = vsm::kPoolPageCount * 16u;
    pSd.Buffer.StructureByteStride = 16u;
    dev->CreateShaderResourceView(pageProj_.Get(), &pSd, pageProjSrv_);

    // Per-page visible list: structured uint UAV (the setup shader appends caster ids). Dormant in
    // Step 1 (created but not bound). Guarded because the buffer alloc can fail independently.
    if (pageVisibleList_)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vUd{};
        vUd.Format = DXGI_FORMAT_UNKNOWN;
        vUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        vUd.Buffer.NumElements = static_cast<UINT>(pageVisibleList_->GetDesc().Width / sizeof(std::uint32_t));
        vUd.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateUnorderedAccessView(pageVisibleList_.Get(), nullptr, &vUd, pageVisibleListUav_);
    }

    // Page cache (Step 1): physOwnerPrev SRV (setup reads last frame's owner), perPageDirty UAV
    // (setup writes the dirty bit) + SRV (the gated depth-clear reads it). Dormant until Step 2.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = vsm::kPoolPageCount;
        sd.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateShaderResourceView(physOwnerPrev_.Get(), &sd, physOwnerPrevSrv_);
        dev->CreateShaderResourceView(perPageDirty_.Get(), &sd, perPageDirtySrv_);

        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = vsm::kPoolPageCount;
        ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
        dev->CreateUnorderedAccessView(perPageDirty_.Get(), nullptr, &ud, perPageDirtyUav_);
        dev->CreateUnorderedAccessView(physOwnerPrev_.Get(), nullptr, &ud, physOwnerPrevUav_); // S10c
        // Scatter cull: per-page dynamic-overlap flag (same shape as perPageDirty).
        dev->CreateShaderResourceView(pageScatterDyn_.Get(), &sd, pageScatterDynSrv_);
        dev->CreateUnorderedAccessView(pageScatterDyn_.Get(), nullptr, &ud, pageScatterDynUav_);

        // Compacted-args counter. RAW (like pageDrawArgs_), NOT structured: the CPU zeroes it with
        // ClearUnorderedAccessViewUint each frame, and that call rejects structured buffers outright
        // (GBV id=1156). The shader declares it as RWByteAddressBuffer to match.
        if (pageArgCount_)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC aud{};
            aud.Format = DXGI_FORMAT_R32_TYPELESS;
            aud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            aud.Buffer.NumElements = static_cast<UINT>(pageArgCount_->GetDesc().Width / 4);
            aud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            dev->CreateUnorderedAccessView(pageArgCount_.Get(), nullptr, &aud, pageArgCountUav_);
        }

        // Scatter cull: per (page, mesh-group) count/cursor — sized pool-pages x groups.
        const UINT cntElems = static_cast<UINT>(pageGroupCount_->GetDesc().Width / sizeof(std::uint32_t));
        D3D12_SHADER_RESOURCE_VIEW_DESC csd = sd; csd.Buffer.NumElements = cntElems;
        dev->CreateShaderResourceView(pageGroupCount_.Get(), &csd, pageGroupCountSrv_);
        D3D12_UNORDERED_ACCESS_VIEW_DESC cud = ud; cud.Buffer.NumElements = cntElems;
        dev->CreateUnorderedAccessView(pageGroupCount_.Get(), nullptr, &cud, pageGroupCountUav_);
    }

    cachedRung0Args_ = rung0Args;
}

// Occlusion plan S5b.2: the pool pyramid (R32_FLOAT, half the pool, 7 mips), last frame's page
// table, the deferred (caster, page) pairs, the counters and pass B's counts/args/count buffer.
// One non-shader-visible heap of 16 descriptors, staged per dispatch like everything else here.
// Sized like their pass-A twins (groups, casters); the pairs list caps at 8 per caster -- past
// that the scatter draws the pair in pass A (conservative) and counts the overflow.
void VirtualShadowMap::EnsureHzbResources(Renderer* renderer, std::uint32_t groups, std::uint32_t casters)
{
    if (!renderer || !renderer->GetDevice()) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    constexpr std::uint32_t kLods = render::kMaxShadowLods;
    constexpr std::uint32_t argUints = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / 4;

    bool rebuildHeap = !hzb_.hzbHeap_;
    if (!hzb_.vsmHzb_)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = vsm::kPoolTexelsX / 2u;
        rd.Height = vsm::kPoolTexelsY / 2u;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = static_cast<UINT16>(VsmPageHzb::kHzbMips);
        rd.Format = DXGI_FORMAT_R32_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(gpu::CreateCommittedTexture(dev, heap, D3D12_HEAP_FLAG_NONE, rd,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, MemTag::ShadowVsm, L"VSM.Hzb", hzb_.vsmHzb_.GetAddressOfForCreate())) || !hzb_.vsmHzb_)
        {
            hzb_.vsmHzb_.Reset();
            return;
        }
        hzb_.vsmHzb_.DeclareCreated(renderer->Declarations(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"VSM.Hzb");
        hzb_.hzbInvalidate_ = true; // fresh texture: full build before anything trusts it
        rebuildHeap = true;
    }
    const std::uint32_t wantCap = std::max<std::uint32_t>(1024u, 8u * (casters > 0u ? casters : 1u));
    if (!hzb_.deferredPairs_ || wantCap > hzb_.deferredCap_)
    {
        hzb_.deferredPairs_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, wantCap * 2u, L"VSM.DeferredPairs"),
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        hzb_.deferredCap_ = hzb_.deferredPairs_ ? wantCap : 0u;
        rebuildHeap = true;
    }
    if (!hzb_.hzbCounters_)
    {
        hzb_.hzbCounters_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, 4u, L"VSM.HzbCounters"),
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        rebuildHeap = true;
    }
    if (!hzb_.pageGroupCountB_ || groups > hzb_.scatterGroupsB_)
    {
        hzb_.pageGroupCountB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods, L"VSM.PageGroupCountB"),
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        hzb_.pageDrawArgsB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods * argUints, L"VSM.PageDrawArgsB"),
                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr);
        hzb_.scatterGroupsB_ = (hzb_.pageGroupCountB_ && hzb_.pageDrawArgsB_) ? groups : 0u;
        rebuildHeap = true;
    }
    if (!hzb_.pageArgCountB_)
    {
        hzb_.pageArgCountB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, 4u, L"VSM.PageArgCountB"),
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        rebuildHeap = true;
    }
    if (!hzb_.vsmHzb_ || !hzb_.deferredPairs_ || !hzb_.hzbCounters_ || !hzb_.pageGroupCountB_ || !hzb_.pageDrawArgsB_ || !hzb_.pageArgCountB_) { return; }

    if (!hzb_.hzbReadback_[0])
    {
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 4u * sizeof(std::uint32_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        for (UINT i = 0; i < render::kFrameCount; ++i)
        {
            if (SUCCEEDED(gpu::CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowVsm, L"VSM.HzbReadback", IID_PPV_ARGS(hzb_.hzbReadback_[i].GetAddressOf()))))
            {
                void* p = nullptr;
                if (SUCCEEDED(hzb_.hzbReadback_[i]->Map(0, nullptr, &p))) { hzb_.hzbReadbackPtr_[i] = static_cast<const std::uint32_t*>(p); }
            }
            hzb_.hzbReadbackFrame_[i] = 0;
        }
    }

    if (!rebuildHeap) { return; }
    if (!hzb_.hzbHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 16; // hzb SRV + 7 mip UAVs + a free slot + pairs UAV/SRV + counters UAV + countsB UAV/SRV + argsB UAV + argCountB UAV
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.HzbHeap", IID_PPV_ARGS(hzb_.hzbHeap_.GetAddressOf()))) || !hzb_.hzbHeap_)
        {
            hzb_.hzbHeap_.Reset();
            return;
        }
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = hzb_.hzbHeap_->GetCPUDescriptorHandleForHeapStart();
    auto slot = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + static_cast<SIZE_T>(i) * incr }; };
    hzb_.hzbSrv_ = slot(0);
    for (UINT m = 0; m < VsmPageHzb::kHzbMips; ++m) { hzb_.hzbMipUav_[m] = slot(1 + m); }
    hzb_.deferredPairsUav_ = slot(9);
    hzb_.deferredPairsSrv_ = slot(10);
    hzb_.hzbCountersUav_ = slot(11);
    hzb_.pageGroupCountBUav_ = slot(12);
    hzb_.pageGroupCountBSrv_ = slot(13);
    hzb_.pageDrawArgsBUav_ = slot(14);
    hzb_.pageArgCountBUav_ = slot(15);

    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = VsmPageHzb::kHzbMips;
        dev->CreateShaderResourceView(hzb_.vsmHzb_.Get(), &sd, hzb_.hzbSrv_);
        for (UINT m = 0; m < VsmPageHzb::kHzbMips; ++m)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = m;
            dev->CreateUnorderedAccessView(hzb_.vsmHzb_.Get(), nullptr, &ud, hzb_.hzbMipUav_[m]);
        }
    }
    auto structuredSrv = [&](ID3D12Resource* res, UINT elems, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE h)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = elems;
        sd.Buffer.StructureByteStride = stride;
        dev->CreateShaderResourceView(res, &sd, h);
    };
    auto structuredUav = [&](ID3D12Resource* res, UINT elems, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE h)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = elems;
        ud.Buffer.StructureByteStride = stride;
        dev->CreateUnorderedAccessView(res, nullptr, &ud, h);
    };
    auto rawUav = [&](ID3D12Resource* res, D3D12_CPU_DESCRIPTOR_HANDLE h)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = static_cast<UINT>(res->GetDesc().Width / 4);
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(res, nullptr, &ud, h);
    };
    structuredUav(hzb_.deferredPairs_.Get(), hzb_.deferredCap_, 2u * sizeof(std::uint32_t), hzb_.deferredPairsUav_);
    structuredSrv(hzb_.deferredPairs_.Get(), hzb_.deferredCap_, 2u * sizeof(std::uint32_t), hzb_.deferredPairsSrv_);
    structuredUav(hzb_.hzbCounters_.Get(), 4u, sizeof(std::uint32_t), hzb_.hzbCountersUav_);
    const UINT cntElems = static_cast<UINT>(hzb_.pageGroupCountB_->GetDesc().Width / sizeof(std::uint32_t));
    structuredUav(hzb_.pageGroupCountB_.Get(), cntElems, sizeof(std::uint32_t), hzb_.pageGroupCountBUav_);
    structuredSrv(hzb_.pageGroupCountB_.Get(), cntElems, sizeof(std::uint32_t), hzb_.pageGroupCountBSrv_);
    rawUav(hzb_.pageDrawArgsB_.Get(), hzb_.pageDrawArgsBUav_);
    rawUav(hzb_.pageArgCountB_.Get(), hzb_.pageArgCountBUav_);
}
