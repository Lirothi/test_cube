// VirtualShadowMap: the page table -- the allocation pass, the dynamic resolution; and the forwards that hand the
// per-light cache (VsmLightCache.cpp: the clipmap's pan, the views' remap, the distant lights) the view count and
// whether the remap pass can run.
// (Architecture plan R8.4: the class's definition split by responsibility, bodies unchanged; the pool and its resources
// are VirtualShadowMap.cpp. R20.2a: the cache's plans moved out.)
#include "rendering/shadows/VirtualShadowMap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "core/logging/Log.h" // the pool overflow's warning
#include "rendering/core/Renderer.h"
#include "rendering/core/ComputeDispatch.h" // the allocation kernels' dispatches
#include "materials/Material.h" // the kernels' PSOs (RemapReady)
#include "shaders/shared/shader_types.h" // HLSL's type names, for the shared CB below
#include "shaders/shared/vsm_propagate.h" // PropagateCB's fields, once (R5.3)

void VirtualShadowMap::RecordPageAllocate(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                          const PageRequestPoints& pts,
                                          const vsm::ClipmapSquares* squares)
{
    if (!renderer || !cl || !IsAllocated()) { return; }
    // R20.2b: the allocation is VsmPageAllocator's; what it binds of ours comes in here. Plan S9e: the remap rides
    // this frame's request slot of the view data (bits.w of every view, RecordPageRequest wrote it; the pan bits.z).
    const UINT frameSlot = renderer->GetCurrentFrameIndex();
    VsmPageAllocator::RecordInputs in;
    in.pointAlloc = pts.alloc;
    in.remapOrPan = pts.remap || pts.pan;
    in.counters = pts.counters;
    in.countersCopy = pts.countersCopy;
    in.countersRestore = pts.countersRestore;
    in.squares = squares;
    in.views = views_;
    in.pageTableEntries = PageTableEntries();
    in.coarseRequestBase = CoarseRequestBase();
    in.summaryRequestBase = SummaryRequestBase();
    in.summaryWords = SummaryWords();
    in.pageTable = pageTable_.Get();
    in.pageTableUav = pageTableUav_;
    in.requestUav = requests_.Uav();
    in.remapViews = frameSlot < render::kFrameCount ? viewDataSrv_[frameSlot * 2u] : D3D12_CPU_DESCRIPTOR_HANDLE{};
    in.physOwnerPrev = physOwnerPrev_.Get();
    in.physOwnerPrevUav = physOwnerPrevUav_;
    in.perPageDirty = perPageDirty_.Get();
    in.perPageDirtyUav = perPageDirtyUav_;
    if (!allocator_.Record(renderer, cl, in)) { return; }

    // Step 20 debug: sample the request bitfield + alloc counters a few frames later.
    requests_.RecordDebugReadback(renderer, cl, { pts.readback, pts.readbackCopy, pts.readbackRestore }, RequestLayout(),
                                  allocator_.Counters(), allocator_.PhysOwner()); // R20.1
}

// R20.2a: the remap pass can run -- the pool, its kernel, last frame's owners (the pan and the views' remap both need
// it; without it the pages stay put and the lights that moved re-render).
bool VirtualShadowMap::RemapReady() const
{
    return IsAllocated() && allocator_.RemapKernelReady() && physOwnerPrev_ &&
           physOwnerPrevUav_.ptr != 0;
}

void VirtualShadowMap::PlanClipmapPan(const vsm::ClipmapSquares* squares)
{
    lightCache_.PlanClipmapPan(squares, RemapReady()); // R20.2a
}

void VirtualShadowMap::PlanViewRemap(std::uint64_t frame)
{
    lightCache_.PlanViewRemap(frame, views_, RemapReady()); // R20.2a
}

void VirtualShadowMap::PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const DirectX::XMFLOAT3& camPos, const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame)
{
    lightCache_.PlanDistantLights(views, viewCount, camPos, camForward, pixelRadiusPerDepth, frame, views_); // R20.2a
}
