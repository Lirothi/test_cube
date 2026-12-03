// Architecture plan R20.3b (12.0, p. 6): VsmPageHzb's methods -- the VSM pages' light-space two-pass HZB occlusion
// (occlusion plan S5b.2), moved out of VirtualShadowMap with their bodies verbatim.
#include "rendering/shadows/VsmPageHzb.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include "core/logging/Log.h"
#include "core/memory/MemTags.h"
#include "rhi/GpuAlloc.h"
#include "rhi/RenderContext.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/RenderContextPool.h" // the pyramid build's context
#include "rendering/core/RenderGraphPassContext.h" // R23.1: the pass context, not the graph
#include "rendering/core/ComputeDispatch.h"
#include "rendering/meshes/LodSelect.h" // render::kMaxShadowLods
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/VsmSettings.h"
#include "rendering/shadows/VsmBuffers.h"
#include "materials/Material.h"
using vsm::CreateUavUintBuffer;

// R20.3b: was VirtualShadowMap::EnsureHzbResources, verbatim.
// Occlusion plan S5b.2: the pool pyramid (R32_FLOAT, half the pool, 7 mips), last frame's page
// table, the deferred (caster, page) pairs, the counters and pass B's counts/args/count buffer.
// One non-shader-visible heap of 16 descriptors, staged per dispatch like everything else here.
// Sized like their pass-A twins (groups, casters); the pairs list caps at 8 per caster -- past
// that the scatter draws the pair in pass A (conservative) and counts the overflow.
void VsmPageHzb::Create(Renderer* renderer, std::uint32_t groups, std::uint32_t casters)
{
    if (!renderer || !renderer->GetDevice()) { return; }
    ID3D12Device* dev = renderer->GetDevice();
    constexpr std::uint32_t kLods = render::kMaxShadowLods;
    constexpr std::uint32_t argUints = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / 4;

    bool rebuildHeap = !hzbHeap_;
    if (!vsmHzb_)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = vsm::kPoolTexelsX / 2u;
        rd.Height = vsm::kPoolTexelsY / 2u;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = static_cast<UINT16>(kHzbMips);
        rd.Format = DXGI_FORMAT_R32_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(gpu::CreateCommittedTexture(dev, heap, D3D12_HEAP_FLAG_NONE, rd,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, MemTag::ShadowVsm, L"VSM.Hzb", vsmHzb_.GetAddressOfForCreate())) || !vsmHzb_)
        {
            vsmHzb_.Reset();
            return;
        }
        vsmHzb_.DeclareCreated(renderer->Declarations(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"VSM.Hzb");
        hzbInvalidate_ = true; // fresh texture: full build before anything trusts it
        rebuildHeap = true;
    }
    const std::uint32_t wantCap = std::max<std::uint32_t>(1024u, 8u * (casters > 0u ? casters : 1u));
    if (!deferredPairs_ || wantCap > deferredCap_)
    {
        deferredPairs_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, wantCap * 2u, L"VSM.DeferredPairs"),
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        deferredCap_ = deferredPairs_ ? wantCap : 0u;
        rebuildHeap = true;
    }
    if (!hzbCounters_)
    {
        hzbCounters_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, 4u, L"VSM.HzbCounters"),
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        rebuildHeap = true;
    }
    if (!pageGroupCountB_ || groups > scatterGroupsB_)
    {
        pageGroupCountB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods, L"VSM.PageGroupCountB"),
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        pageDrawArgsB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, vsm::kPoolPageCount * groups * kLods * argUints, L"VSM.PageDrawArgsB"),
                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr);
        scatterGroupsB_ = (pageGroupCountB_ && pageDrawArgsB_) ? groups : 0u;
        rebuildHeap = true;
    }
    if (!pageArgCountB_)
    {
        pageArgCountB_.Attach(renderer->Declarations(), CreateUavUintBuffer(dev, 4u, L"VSM.PageArgCountB"),
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        rebuildHeap = true;
    }
    if (!vsmHzb_ || !deferredPairs_ || !hzbCounters_ || !pageGroupCountB_ || !pageDrawArgsB_ || !pageArgCountB_) { return; }

    if (!hzbReadback_[0])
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
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::ShadowVsm, L"VSM.HzbReadback", IID_PPV_ARGS(hzbReadback_[i].GetAddressOf()))))
            {
                void* p = nullptr;
                if (SUCCEEDED(hzbReadback_[i]->Map(0, nullptr, &p))) { hzbReadbackPtr_[i] = static_cast<const std::uint32_t*>(p); }
            }
            hzbReadbackFrame_[i] = 0;
        }
    }

    if (!rebuildHeap) { return; }
    if (!hzbHeap_)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 16; // hzb SRV + 7 mip UAVs + a free slot + pairs UAV/SRV + counters UAV + countsB UAV/SRV + argsB UAV + argCountB UAV
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowVsm, L"VSM.HzbHeap", IID_PPV_ARGS(hzbHeap_.GetAddressOf()))) || !hzbHeap_)
        {
            hzbHeap_.Reset();
            return;
        }
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = hzbHeap_->GetCPUDescriptorHandleForHeapStart();
    auto slot = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + static_cast<SIZE_T>(i) * incr }; };
    hzbSrv_ = slot(0);
    for (UINT m = 0; m < kHzbMips; ++m) { hzbMipUav_[m] = slot(1 + m); }
    deferredPairsUav_ = slot(9);
    deferredPairsSrv_ = slot(10);
    hzbCountersUav_ = slot(11);
    pageGroupCountBUav_ = slot(12);
    pageGroupCountBSrv_ = slot(13);
    pageDrawArgsBUav_ = slot(14);
    pageArgCountBUav_ = slot(15);

    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = kHzbMips;
        dev->CreateShaderResourceView(vsmHzb_.Get(), &sd, hzbSrv_);
        for (UINT m = 0; m < kHzbMips; ++m)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = m;
            dev->CreateUnorderedAccessView(vsmHzb_.Get(), nullptr, &ud, hzbMipUav_[m]);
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
    structuredUav(deferredPairs_.Get(), deferredCap_, 2u * sizeof(std::uint32_t), deferredPairsUav_);
    structuredSrv(deferredPairs_.Get(), deferredCap_, 2u * sizeof(std::uint32_t), deferredPairsSrv_);
    structuredUav(hzbCounters_.Get(), 4u, sizeof(std::uint32_t), hzbCountersUav_);
    const UINT cntElems = static_cast<UINT>(pageGroupCountB_->GetDesc().Width / sizeof(std::uint32_t));
    structuredUav(pageGroupCountB_.Get(), cntElems, sizeof(std::uint32_t), pageGroupCountBUav_);
    structuredSrv(pageGroupCountB_.Get(), cntElems, sizeof(std::uint32_t), pageGroupCountBSrv_);
    rawUav(pageDrawArgsB_.Get(), pageDrawArgsBUav_);
    rawUav(pageArgCountB_.Get(), pageArgCountBUav_);
}

// VirtualShadowMap::ReleaseResources' HZB lines (R20.3b): the pool pyramid and the pass-B set go with the pool.
void VsmPageHzb::Release()
{
    vsmHzb_.Reset();
    deferredPairs_.Reset();
    hzbCounters_.Reset();
    pageGroupCountB_.Reset();
    pageDrawArgsB_.Reset();
    pageArgCountB_.Reset();
    hzbHeap_.Reset();
    hzbSrv_ = deferredPairsUav_ = deferredPairsSrv_ = hzbCountersUav_ = {};
    pageGroupCountBUav_ = pageGroupCountBSrv_ = pageDrawArgsBUav_ = pageArgCountBUav_ = {};
    for (UINT m = 0; m < kHzbMips; ++m) { hzbMipUav_[m] = {}; }
    deferredCap_ = 0;
    scatterGroupsB_ = 0;
    hzbInvalidate_ = true;
    hzbThisFrame_ = false;
    lastRenderFrame_ = 0;
    hzbLastBuildFrame_ = 0;
    for (UINT i = 0; i < render::kFrameCount; ++i)
    {
        hzbReadback_[i].Reset();
        hzbReadbackPtr_[i] = nullptr;
        hzbReadbackFrame_[i] = 0;
    }
    hzbStats_.fill(0);
}

// VirtualShadowMap::EnsureShaderResources' HZB kernels (R20.3b). Optional -- without them the scatter defers
// nothing and every page draws single-pass as before.
void VsmPageHzb::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    auto makeCompute = [&](const wchar_t* file)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = file;
        cd.csEntry = "CSMain";
        return mm->GetOrCreateCompute(renderer, cd);
    };
    // Occlusion plan S5b.2: the pool pyramid + the deferred-pair post cull.
    hzbBuildMat_ = makeCompute(L"shaders/vsm_hzb_build_cs.hlsl");
    hzbPostMat_  = makeCompute(L"shaders/vsm_hzb_post_cs.hlsl");
}

// EnsureShaderResources' check: both built, or the feature is off (VirtualShadowMap logs it, then DropKernels).
bool VsmPageHzb::KernelsReady() const
{
    auto ok = [](const std::shared_ptr<Material>& m) { return m && m->GetPipelineState(); };
    return ok(hzbBuildMat_) && ok(hzbPostMat_);
}

void VsmPageHzb::DropKernels()
{
    hzbBuildMat_.reset();
    hzbPostMat_.reset();
}

// VirtualShadowMap::ComputePageRenderDecisions' HZB lines (R20.3b): `poolViewsReady` = its pool's, dirty bits' and
// owners' views exist, `prevViewVpValid` = it kept last frame's matrices.
void VsmPageHzb::Decide(VsmPageRenderDecisions& d, GpuScene* gpuScene, bool poolViewsReady, bool prevViewVpValid) const
{
    // S5b.2: the two-pass light occlusion needs the scatter (the test lives in it), the single
    // draw (pass B is one more ExecuteIndirect over the B args), both PSOs and the whole B set.
    d.hzb = vsm::g_hzbCull && d.scatterActive && d.singleDraw &&
            hzbBuildMat_ && hzbBuildMat_->GetPipelineState() && hzbPostMat_ && hzbPostMat_->GetPipelineState() &&
            vsmHzb_ && deferredPairs_ && hzbCounters_ && pageGroupCountB_ && pageDrawArgsB_ &&
            (!d.compactArgs || pageArgCountB_) && hzbSrv_.ptr != 0 && hzbMipUav_[kHzbMips - 1].ptr != 0 &&
            deferredPairsUav_.ptr != 0 && deferredPairsSrv_.ptr != 0 &&
            hzbCountersUav_.ptr != 0 && pageGroupCountBUav_.ptr != 0 && pageGroupCountBSrv_.ptr != 0 &&
            pageDrawArgsBUav_.ptr != 0 && (!d.compactArgs || pageArgCountBUav_.ptr != 0) &&
            groupsBSized_(gpuScene) && deferredCap_ > 0 && poolViewsReady;
    // The pyramid describes the pool iff the last render also built it (no render slipped
    // through without a build) and no level switch voided it. The prev matrices are the ones
    // that render used (prevViewVp_), and PhysOwnerPrev says which page was whose then (only the page cache refreshes it).
    d.hzbPrevValid = d.hzb && d.caching && !hzbInvalidate_ && prevViewVpValid && lastRenderFrame_ != 0 &&
                     hzbLastBuildFrame_ == lastRenderFrame_;
    d.hzbFull = d.hzb && (hzbInvalidate_ || hzbLastBuildFrame_ == 0);
}

// S5b.2: the pass-B buffers are sized by the group count exactly like pageGroupCount_.
bool VsmPageHzb::groupsBSized_(GpuScene* gpuScene) const
{
    return gpuScene && gpuScene->MeshGroupCount() > 0 && gpuScene->MeshGroupCount() <= scatterGroupsB_;
}

// VirtualShadowMap::PrepareRenderPass' event (R20.3b).
void VsmPageHzb::LogVerdict(const VsmPageRenderDecisions& d, Renderer* renderer, GpuScene* gpuScene)
{
    // Logged on change only: a headless run reads from the session log whether the stage ran,
    // and if not, which gate said no.
    int reason = 0;
    if (vsm::g_hzbCull && !d.hzb)
    {
        reason = !d.scatterActive ? 1 : !d.singleDraw ? 2 : (!hzbBuildMat_ || !hzbPostMat_) ? 3
               : !vsmHzb_ ? 4 : (!deferredPairs_ || !hzbCounters_) ? 5
               : (!pageGroupCountB_ || !pageDrawArgsB_) ? 6 : !groupsBSized_(gpuScene) ? 7
               : (hzbSrv_.ptr == 0 || deferredPairsUav_.ptr == 0 || pageGroupCountBUav_.ptr == 0) ? 8 : 9;
    }
    const int state = d.hzb ? (1 + (d.hzbPrevValid ? 1 : 0)) : -reason;
    if (state != hzbLogged_ && renderer)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "vsm hzb cull: on={} prev-valid={} full={} off-reason={} (frame {})",
                 d.hzb ? 1 : 0, d.hzbPrevValid ? 1 : 0, d.hzbFull ? 1 : 0, reason, renderer->GetTotalFrameNumber());
        hzbLogged_ = state;
    }
}

// VirtualShadowMap::PrepareRenderPass' stamp (R20.3b): this render's frame; when it builds the pyramid, next frame
// may test against it, and the counters' readback slot of this frame.
void VsmPageHzb::Stamp(const VsmPageRenderDecisions& d, Renderer* renderer)
{
    lastRenderFrame_ = renderer->GetTotalFrameNumber();
    if (d.hzb)
    {
        hzbLastBuildFrame_ = lastRenderFrame_;
        hzbInvalidate_ = false;
        // The counters' readback stamp (cross-frame state, the builder's): PollHzbStats reads
        // this slot kFrameCount frames from now.
        const UINT f = renderer->GetCurrentFrameIndex();
        if (f < render::kFrameCount && hzbReadback_[f]) { hzbReadbackFrame_[f] = lastRenderFrame_; }
    }
}

// VirtualShadowMap::PrepareRenderPass' declarations at the pass's first point (R20.3b).
void VsmPageHzb::UseAtBase(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const
{
    if (d.hzb)
    {
        // The scatter reads last frame's pyramid + mapping and writes the deferred list, the
        // counters and (via the clear) pass B's counts; the pyramid's canonical is NPS already.
        ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(deferredPairs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}

// VirtualShadowMap::PrepareRenderPass' points after pass A's draw (R20.3b): its pool, dirty bits and page list in `in`.
void VsmPageHzb::UseAfterDraw(VsmPageRenderDecisions& d, RenderGraphPassContext& ctx, const PassResources& in) const
{
    // ---- S5b.2, after pass A's draw: the pyramid of the pages pass A rendered ----
    ctx.NextPoint();
    d.pointHzbBuild = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(in.pagePool, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(in.perPageDirty, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // ---- the deferred pairs against it, survivors appended after pass A's list entries ----
    ctx.NextPoint();
    d.pointHzbPost = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(vsmHzb_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(deferredPairs_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(in.pageVisibleList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ---- pass B's args from its counts (the setup CS in pass-B mode) ----
    ctx.NextPoint();
    d.pointSetupB = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(pageGroupCountB_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Use(pageDrawArgsB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (d.compactArgs) { ctx.Use(pageArgCountB_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    ctx.Use(in.perPageDirty, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // read through its UAV
    // ---- pass B into the same pages; the counters out to the readout ----
    ctx.NextPoint();
    d.pointDrawB = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(in.pagePool, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ctx.Use(pageDrawArgsB_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    if (d.compactArgs) { ctx.Use(pageArgCountB_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); }
    ctx.Use(in.pageVisibleList, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.NextPoint();
    d.pointHzbRestore = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(hzbCounters_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

// VirtualShadowMap::PollHzbStats' loop (R20.3b).
void VsmPageHzb::Poll(std::uint64_t want)
{
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (hzbReadbackFrame_[s] != want || want == 0 || !hzbReadbackPtr_[s]) { continue; }
        std::memcpy(hzbStats_.data(), hzbReadbackPtr_[s], 4u * sizeof(std::uint32_t));
        hzbReadbackFrame_[s] = 0;
        break;
    }
}

// VirtualShadowMap::RecordHzbPassB's step 1 (R20.3b): one 16x16 group per physical page, dirty pages only (all
// resident + the free ones zeroed on a full build); the pool's, owners' and dirty bits' views in `in`.
void VsmPageHzb::RecordBuild(Renderer* renderer, ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec,
                             const BuildInputs& in)
{
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    renderer->EmitPoint(cl, dec.pointHzbBuild);
    struct BuildCB { std::uint32_t full, p0, p1, p2; };
    auto cb = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(BuildCB)), render::kConstantBufferAlignment);
    if (cb.cpu)
    {
        const BuildCB c{ dec.hzbFull ? 1u : 0u, 0u, 0u, 0u };
        std::memcpy(cb.cpu, &c, sizeof(c));
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& rc = h.ref();
        rc.cbv[0] = cb.gpu;
        rc.srvTable[0] = renderer->StageSrvUavTable({ in.poolSrv, in.physOwnerSrv, in.perPageDirtySrv }).gpu;
        rc.uavTable[0] = renderer->StageSrvUavTable({ hzbMipUav_[0], hzbMipUav_[1], hzbMipUav_[2], hzbMipUav_[3],
                                                      hzbMipUav_[4], hzbMipUav_[5], hzbMipUav_[6] }).gpu;
        rc.samplerTable[0] = noSampler;
        hzbBuildMat_->Bind(cl, rc);
        cl->Dispatch(vsm::kPoolPagesX, vsm::kPoolPagesY, 1); // numthreads(16,16,1) = one page
        renderer->UAVBarrier(cl, vsmHzb_.Get());
    }
}

// VirtualShadowMap::RecordHzbPassB's step 2, the post cull (R20.3b): the deferred pairs against the fresh pyramid,
// survivors appended after pass A's list entries and counted for pass B; its page table, pass A's counts, the
// dirty bits and the page list in `in`.
void VsmPageHzb::RecordPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene,
                            const VsmPageRenderDecisions& dec, UINT f, D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv,
                            const PostInputs& in)
{
    const std::uint32_t groups = gpuScene->MeshGroupCount();
    const std::uint32_t activeCasters = gpuScene->ActiveCasterCount();
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    renderer->EmitPoint(cl, dec.pointHzbPost);
    struct PostCB
    {
        std::uint32_t numCasters, numGroups, numLevels, pageIdShift;
        std::uint32_t perInstanceLod, deferredCap, pad0, pad1;
    };
    const D3D12_CPU_DESCRIPTOR_HANDLE boundsSrv = gpuScene->UnifiedBoundsSrv(f);
    RecordComputeDispatch(renderer, cl, hzbPostMat_.get(), static_cast<UINT>(sizeof(PostCB)),
        [&](std::uint8_t* dst)
        {
            PostCB c{};
            c.numCasters = activeCasters;
            c.numGroups = groups;
            c.numLevels = vsm::kNumClipmapLevels;
            c.pageIdShift = vsm::kPageIdShift; // single draw is a precondition of dec.hzb
            c.perInstanceLod = vsm::g_perInstanceCasterLod ? 1u : 0u;
            c.deferredCap = deferredCap_;
            std::memcpy(dst, &c, sizeof(c));
        },
        // t10 (plan S9e): the render slot -- this frame's matrices and the scatter's LODs, by view.
        { boundsSrv, gpuScene->CasterGroupSrv(), gpuScene->CasterMetaSrv(f), in.pageTableSrv, gpuScene->PerGroupSrv(),
          gpuScene->Lods().CasterLodSrv(f), deferredPairsSrv_, in.pageGroupCountSrv, in.perPageDirtySrv, hzbSrv_, viewsSrv },
        { pageGroupCountBUav_, in.pageVisibleListUav, hzbCountersUav_ },
        noSampler,
        deferredCap_, 1,
        in.pageVisibleList);
    renderer->UAVBarrier(cl, pageGroupCountB_.Get());
    renderer->UAVBarrier(cl, hzbCounters_.Get());
}

// VirtualShadowMap::RecordHzbPassB's step 3, the counters' copy after pass B (R20.3b).
void VsmPageHzb::RecordReadback(ID3D12GraphicsCommandList* cl, UINT f)
{
    if (hzbReadback_[f])
    {
        cl->CopyBufferRegion(hzbReadback_[f].Get(), 0, hzbCounters_.Get(), 0, 4u * sizeof(std::uint32_t));
    }
}
