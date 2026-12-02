#pragma once

// Architecture plan R20.2b (12.0, p. 6): VSM's page allocation as a type of its own, out of VirtualShadowMap (R20.0's
// table) -- the physical pages' buffers and their views, the allocation kernels, the counters' readback and the
// dynamic resolution they drive (plan S10e). The page table is not here: it is made with the pool, in its heap.
// The state stays open (`allocator_.x_`) while the methods that bind it are VirtualShadowMap's (R20.2b diff 2
// moves them).

#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource

class Material;

class VsmPageAllocator
{
public:
    struct DynamicResStats { float poolLoad = 0.0f; float lodBias = 0.0f; std::int32_t refused = 0; bool valid = false;
                             bool settling = false; };

    // Step 20: persistent (cross-frame — this IS the cache) page-allocation state. All DEFAULT-heap
    // RWStructuredBuffer<uint>, kept in UNORDERED_ACCESS. physOwner/physLastFrame/free-list/LRU
    // survive level switches with the pool + page table.
    GpuResource physOwner_;     // [kPoolPageCount] physical -> virtual owner / INVALID
    GpuResource physLastFrame_; // [kPoolPageCount] physical -> last requested frame
    GpuResource freeList_;      // [kPoolPageCount] free physical indices (rebuilt per frame)
    GpuResource needsRender_;   // [kPoolPageCount] pages allocated this frame (Step 22 input)
    GpuResource allocCounters_; // [4] free / needs / fail / resident
    GpuResource levelBounds_;   // vsm::LevelBoundsWords: the rect each (view, mip) has pages in (vsm_page_bounds_cs.hlsl)
    GpuResource pageDetail_;    // [kPoolPageCount] what each page is asked for as (ditto)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> allocUavHeap_; // the alloc-state UAVs + the bounds' SRV
    D3D12_CPU_DESCRIPTOR_HANDLE physOwnerUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE physLastFrameUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE freeListUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE needsRenderUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE allocCountersUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE levelBoundsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE levelBoundsSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE pageDetailUav_{};
    bool allocInitialized_ = false; // one-shot page-table/owner init done

    // The allocation kernels (VirtualShadowMap::EnsureShaderResources makes them).
    std::shared_ptr<Material> allocInitMat_;         // vsm_page_alloc_init_cs.hlsl
    std::shared_ptr<Material> allocTouchMat_;        // vsm_page_alloc_touch_cs.hlsl
    std::shared_ptr<Material> allocFreeMat_;         // vsm_page_alloc_freelist_cs.hlsl
    std::shared_ptr<Material> allocMapMat_;          // vsm_page_alloc_map_cs.hlsl
    std::shared_ptr<Material> allocBoundsMat_;       // vsm_page_bounds_cs.hlsl
    std::shared_ptr<Material> allocPropagateMat_;    // vsm_page_propagate_cs.hlsl (clipmap LOD fallback)
    std::shared_ptr<Material> allocRemapMat_;        // vsm_page_alloc_remap_cs.hlsl (S10c)

    // Plan S10e: the alloc counters of each frame slot (16 bytes, persistently mapped), the LOD bias that frame used
    // (UE's LastGlobalResolutionLodBias comes back with its counters the same way), and the controller's state.
    Microsoft::WRL::ComPtr<ID3D12Resource> countersReadback_[render::kFrameCount];
    const std::uint32_t* countersReadbackPtr_[render::kFrameCount] = {};
    bool countersReadbackValid_[render::kFrameCount] = {};
    float countersLodBias_[render::kFrameCount] = {};
    std::uint64_t lastFrameOverBudget_ = 0;
    bool poolOverflowLogged_ = false;
    DynamicResStats dynamicRes_{};
};
