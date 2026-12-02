#pragma once

// Architecture plan R20.3b (12.0, p. 6): the VSM pages' light-space two-pass HZB occlusion (occlusion plan S5b.2) as
// a type of its own, out of VirtualShadowMap (R20.0's table) -- the pool pyramid, the deferred pairs and the
// counters, pass B's counts / args / compaction counter, their views, the build and the post-cull kernels, the
// cross-frame validity and the counters' readback. The state stays open (`hzb_.x_`) while the methods that bind it
// are VirtualShadowMap's (R20.3b diff 2 moves them).

#include <array>
#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource

class Material;

class VsmPageHzb
{
public:
    // ---- Occlusion plan S5b.2: the light-space two-pass HZB occlusion of the clipmap pages ----
    // The pool pyramid: R32_FLOAT at half the pool, 7 mips (8192 x 1024 -> 128 x 16), i.e. a self-contained
    // 64 -> 1 chain per 128-texel page, storing 1 - z with a min reduction (vsm_hzb_build_cs.hlsl).
    // Persistent like the pool: a cached page's region still describes its cached depth.
    static constexpr std::uint32_t kHzbMips = 7;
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
