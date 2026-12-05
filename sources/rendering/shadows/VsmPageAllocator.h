#pragma once

// Architecture plan R20.2b (12.0, p. 6): VSM's page allocation as a type of its own, out of VirtualShadowMap (R20.0's
// table) -- the physical pages' buffers and their views, the allocation kernels, the counters' readback and the
// dynamic resolution they drive (plan S10e). The page table is not here: it is made with the pool, in its heap.
// What the pass binds of VirtualShadowMap's -- the page table, the request UAV, the view-data slot, the render's last
// owners and dirty bits, the layout -- comes in as RecordInputs; the other passes read the buffers by accessors.

#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/VsmLayout.h"    // vsm::ClipmapSquares

class Material;
class Renderer;

class VsmPageAllocator
{
public:
    struct DynamicResStats { float poolLoad = 0.0f; float lodBias = 0.0f; std::int32_t refused = 0; bool valid = false;
                             bool settling = false; };

    // VirtualShadowMap::EnsureResources: the buffers (sized for `views` views), the counters' readback ring, the heap
    // and its views. Persistent: nothing happens while they exist.
    void Create(Renderer* renderer, std::uint32_t views);
    // ...EnsureShaderResources: the seven kernels. KernelsReady = the four the pass cannot run without (init, touch,
    // free list, map); VirtualShadowMap drops them with its page setup when one of the five failed (DropKernels).
    void CreateShaders(Renderer* renderer);
    bool KernelsReady() const;
    void DropKernels();
    bool RemapKernelReady() const;  // vsm_page_alloc_remap_cs.hlsl (S10c; optional)
    bool BoundsKernelReady() const; // vsm_page_bounds_cs.hlsl (the scatter needs its bounds)
    // ...ReleaseResources (GPU idle): everything, and the dynamic resolution starts over (vsm::g_dynamicLodBias 0).
    void Release();
    // A level switch: the next Record re-runs the one-shot init (page table zeroed, every physical page freed).
    void Invalidate() { allocInitialized_ = false; }

    // What VirtualShadowMap::RecordPageAllocate hands the pass: its points, its layout and the resources it binds.
    struct RecordInputs
    {
        std::uint32_t pointAlloc = 0;      // PageRequestPoints::alloc
        bool remapOrPan = false;           // ...remap || pan: the remap kernel runs (plans S10c, the clipmap's pan)
        bool counters = false;             // ...counters: this frame's counters into its readback slot (S10e)
        std::uint32_t countersCopy = 0;
        std::uint32_t countersRestore = 0;
        const vsm::ClipmapSquares* squares = nullptr; // the propagate's levels (null / 0: skipped)
        std::uint32_t views = 0;           // VirtualShadowMap::ViewCount
        vsm::ActiveViews active{};         // the views in use this frame (BuildVsmViews): the page bounds walk only them
        std::uint32_t pageTableEntries = 0;
        std::uint32_t coarseRequestBase = 0;
        std::uint32_t summaryRequestBase = 0;
        std::uint32_t summaryWords = 0;
        ID3D12Resource* pageTable = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE pageTableUav{};
        D3D12_CPU_DESCRIPTOR_HANDLE requestUav{};
        D3D12_CPU_DESCRIPTOR_HANDLE remapViews{}; // this frame's request slot of the view data ({0}: no remap)
        ID3D12Resource* physOwnerPrev = nullptr;  // the render's last owners (the remap moves them too)
        D3D12_CPU_DESCRIPTOR_HANDLE physOwnerPrevUav{};
        ID3D12Resource* perPageDirty = nullptr;   // the last render's per-page verdict (null: the free list's rule off)
        D3D12_CPU_DESCRIPTOR_HANDLE perPageDirtyUav{};
    };
    // Step 20: the allocation pass (see VirtualShadowMap::RecordPageAllocate). False = nothing recorded (no buffers or
    // kernels yet): the debug readback after it is skipped too.
    bool Record(Renderer* renderer, ID3D12GraphicsCommandList* cl, const RecordInputs& in);
    // Plan S10e (see VirtualShadowMap::UpdateDynamicResolution).
    void UpdateDynamicResolution(Renderer* renderer);
    const DynamicResStats& DynamicRes() const { return dynamicRes_; }

    // The buffers the request and render passes declare and bind.
    ID3D12Resource* PhysOwner() const { return physOwner_.Get(); }
    ID3D12Resource* PhysLastFrame() const { return physLastFrame_.Get(); }
    ID3D12Resource* FreeList() const { return freeList_.Get(); }
    ID3D12Resource* NeedsRender() const { return needsRender_.Get(); }
    ID3D12Resource* Counters() const { return allocCounters_.Get(); }
    ID3D12Resource* LevelBounds() const { return levelBounds_.Get(); }
    ID3D12Resource* PageDetail() const { return pageDetail_.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE LevelBoundsSrv() const { return levelBoundsSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE PageDetailUav() const { return pageDetailUav_; }
    bool HasCountersReadback(std::uint32_t frameSlot) const
    {
        return frameSlot < render::kFrameCount && countersReadback_[frameSlot] != nullptr;
    }

private:
    // Step 20: persistent (cross-frame — this IS the cache) page-allocation state. All DEFAULT-heap
    // RWStructuredBuffer<uint>, kept in UNORDERED_ACCESS. physOwner/physLastFrame/free-list/LRU
    // survive level switches with the pool + page table.
    GpuResource physOwner_;     // [kPoolPageCount] physical -> virtual owner / INVALID
    GpuResource physLastFrame_; // [kPoolPageCount] physical -> last requested frame
    GpuResource freeList_;      // [kPoolPageCount] free physical indices (rebuilt per frame)
    GpuResource needsRender_;   // [kPoolPageCount] pages allocated this frame (Step 22 input)
    GpuResource allocCounters_; // [vsm::kAllocCounterWords] free / needs / fail / resident / coarse fail, listed, pop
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

    // The allocation kernels (CreateShaders makes them).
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
