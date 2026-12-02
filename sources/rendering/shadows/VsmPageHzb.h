#pragma once

// Architecture plan R20.3b (12.0, p. 6): the VSM pages' light-space two-pass HZB occlusion (occlusion plan S5b.2) as
// a type of its own, out of VirtualShadowMap (R20.0's table) -- the pool pyramid, the deferred pairs and the
// counters, pass B's counts / args / compaction counter, their views, the build and the post-cull kernels, the
// cross-frame validity and the counters' readback.
// R20.3b diff 2: the methods that need only this moved in, bodies verbatim; what they bind of VirtualShadowMap's (its
// pool's, owners' and dirty bits' views, the page table's, pass A's counts, the page list) comes in by argument.
// Pass B's setup and draw stay VirtualShadowMap's (its setup kernel, its page draw) and read pass B's buffers by
// the accessors.

#include <array>
#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/VsmPageRenderDecisions.h"

class Material;
class Renderer;
class GpuScene;
struct RenderGraphPassContext;

class VsmPageHzb
{
public:
    // ---- Occlusion plan S5b.2: the light-space two-pass HZB occlusion of the clipmap pages ----
    // The pool pyramid: R32_FLOAT at half the pool, 7 mips (8192 x 1024 -> 128 x 16), i.e. a self-contained
    // 64 -> 1 chain per 128-texel page, storing 1 - z with a min reduction (vsm_hzb_build_cs.hlsl).
    // Persistent like the pool: a cached page's region still describes its cached depth.
    static constexpr std::uint32_t kHzbMips = 7;

    // Creation and release (VirtualShadowMap's EnsureRenderResources / EnsureShaderResources / ReleaseResources call
    // them): Create is one non-shader-visible heap of 16 descriptors and the buffers sized like their pass-A twins;
    // CreateShaders the pyramid's build and the post cull (optional, both); KernelsReady = both built, else
    // VirtualShadowMap logs it and drops them (DropKernels).
    void Create(Renderer* renderer, std::uint32_t groups, std::uint32_t casters); // was VirtualShadowMap::EnsureHzbResources
    void CreateShaders(Renderer* renderer);
    bool KernelsReady() const;
    void DropKernels();
    void Release();
    // A level switch, a flush of the page cache (VirtualShadowMap::InvalidateAllPages): the pyramid describes nothing,
    // the next render builds it whole.
    void Invalidate() { hzbInvalidate_ = true; }

    // The frame's decisions: Decide fills ComputePageRenderDecisions' hzb / hzbPrevValid / hzbFull (after the scatter's
    // and the single draw's) -- `poolViewsReady` = VirtualShadowMap's pool, dirty bits and owners have their views,
    // `prevViewVpValid` = it kept last frame's matrices. SetThisFrame is the builder's commit of d.hzb, LogVerdict an
    // event per change of the verdict, Stamp this render's frame with the pyramid's build and its counters' slot.
    void Decide(VsmPageRenderDecisions& d, GpuScene* gpuScene, bool poolViewsReady, bool prevViewVpValid) const;
    void SetThisFrame(bool on) { hzbThisFrame_ = on; }
    void LogVerdict(const VsmPageRenderDecisions& d, Renderer* renderer, GpuScene* gpuScene);
    void Stamp(const VsmPageRenderDecisions& d, Renderer* renderer);
    // The pass's declarations: at its first point (the scatter's), and the points after pass A's draw (build, post,
    // pass B's setup, pass B, the counters' restore) with VirtualShadowMap's pool, dirty bits and page list.
    struct PassResources
    {
        ID3D12Resource* pagePool = nullptr;
        ID3D12Resource* perPageDirty = nullptr;
        ID3D12Resource* pageVisibleList = nullptr;
    };
    void UseAtBase(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const;
    void UseAfterDraw(VsmPageRenderDecisions& d, RenderGraphPassContext& ctx, const PassResources& in) const;

    // The record after pass A's single draw: the pyramid from the pages pass A rendered, the deferred pairs against it
    // (the survivors appended after pass A's list entries and counted for pass B), and after pass B the counters out
    // to the readback. Pass B's setup and draw are VirtualShadowMap's. `f` = this frame's slot.
    struct BuildInputs
    {
        D3D12_CPU_DESCRIPTOR_HANDLE poolSrv{};
        D3D12_CPU_DESCRIPTOR_HANDLE physOwnerSrv{};
        D3D12_CPU_DESCRIPTOR_HANDLE perPageDirtySrv{};
    };
    struct PostInputs
    {
        D3D12_CPU_DESCRIPTOR_HANDLE pageTableSrv{};       // this frame's mapping
        D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountSrv{};  // pass A's counts
        D3D12_CPU_DESCRIPTOR_HANDLE perPageDirtySrv{};    // the pages drawn this frame
        D3D12_CPU_DESCRIPTOR_HANDLE pageVisibleListUav{}; // the shared per-page slices
        ID3D12Resource* pageVisibleList = nullptr;
    };
    void RecordBuild(Renderer* renderer, ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec,
                     const BuildInputs& in);
    void RecordPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene, const VsmPageRenderDecisions& dec,
                    UINT f, D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv, const PostInputs& in);
    void RecordReadback(ID3D12GraphicsCommandList* cl, UINT f);
    // The counters of frame `want` (= now - kFrameCount), once their slot's fence passed.
    void Poll(std::uint64_t want);

    // [0] (caster, page) pairs the scatter deferred, [1] pairs pass B drew, [2] pairs past the list (drawn in A).
    const std::array<std::uint32_t, 4>& Stats() const { return hzbStats_; }
    bool ThisFrame() const { return hzbThisFrame_; }
    std::uint64_t LastRenderFrame() const { return lastRenderFrame_; }
    // What the scatter, pass B's setup and pass B bind.
    std::uint32_t DeferredCap() const { return deferredCap_; }
    D3D12_CPU_DESCRIPTOR_HANDLE Srv() const { return hzbSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredPairsUav() const { return deferredPairsUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE CountersUav() const { return hzbCountersUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GroupCountBUav() const { return pageGroupCountBUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GroupCountBSrv() const { return pageGroupCountBSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE DrawArgsBUav() const { return pageDrawArgsBUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE ArgCountBUav() const { return pageArgCountBUav_; }
    ID3D12Resource* Counters() const { return hzbCounters_.Get(); }
    ID3D12Resource* GroupCountB() const { return pageGroupCountB_.Get(); }
    ID3D12Resource* DrawArgsB() const { return pageDrawArgsB_.Get(); }
    ID3D12Resource* ArgCountB() const { return pageArgCountB_.Get(); }

private:
    bool groupsBSized_(GpuScene* gpuScene) const; // pass B's buffers fit the scene's mesh groups

    GpuResource vsmHzb_;
    GpuResource deferredPairs_;   // uint2[deferredCap_]: (leading caster slot, virtual page id)
    GpuResource hzbCounters_;     // uint[4]: deferred, drawn in B, overflow, pad
    GpuResource pageGroupCountB_; // pass B's per (page, virtual group) counts (shape of pageGroupCount_)
    GpuResource pageDrawArgsB_;   // pass B's args (shape of pageDrawArgs_)
    GpuResource pageArgCountB_;   // pass B's compaction counter
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> hzbHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE hzbSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE hzbMipUav_[kHzbMips]{};
    D3D12_CPU_DESCRIPTOR_HANDLE deferredPairsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE deferredPairsSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE hzbCountersUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountBUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageGroupCountBSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageDrawArgsBUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageArgCountBUav_{};
    std::uint32_t deferredCap_ = 0;         // entries deferredPairs_ holds
    std::uint32_t scatterGroupsB_ = 0;      // group count pageGroupCountB_/pageDrawArgsB_ are sized for
    std::shared_ptr<Material> hzbBuildMat_; // vsm_hzb_build_cs.hlsl
    std::shared_ptr<Material> hzbPostMat_;  // vsm_hzb_post_cs.hlsl
    // Cross-frame validity (the builder's): the pyramid describes the pool iff every render since
    // its build also built it; a level switch (InvalidateAllPages) voids it and asks for a full build.
    std::uint64_t lastRenderFrame_ = 0;
    std::uint64_t hzbLastBuildFrame_ = 0;
    bool hzbInvalidate_ = true;
    bool hzbThisFrame_ = false;
    int hzbLogged_ = 0x7fffffff;   // last logged (on, prevValid | off-reason) state
    Microsoft::WRL::ComPtr<ID3D12Resource> hzbReadback_[render::kFrameCount];
    const std::uint32_t* hzbReadbackPtr_[render::kFrameCount] = {};
    std::uint64_t hzbReadbackFrame_[render::kFrameCount] = {};
    std::array<std::uint32_t, 4> hzbStats_{};
};
