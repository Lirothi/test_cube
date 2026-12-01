#pragma once

// Architecture plan R19.3.0: the GPU scene's two ring kinds and their Ensure/Release, out of ShadowGpuData (where they were
// Ring and UavRing, and still are by alias), so the types cut out of it (R19.3-R19.6) can hold rings of their own.

#include <array>
#include <cstddef>
#include <cstdint>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource

class Renderer;

namespace render
{
// One upload-heap structured buffer of kFrameCount regions x `capacity` elements of
// `stride` bytes, persistently mapped, with one SRV per region. The shared boilerplate
// behind ShadowGpuData's per-caster and per-view buffers.
struct FrameRing
{
    GpuResource                                   buffer; // step 6b: self-unregistering
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>  srvHeap;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::kFrameCount> srvHandles{};
    std::uint8_t* mapped = nullptr; // persistent map, region f at mapped + f*capacity*stride
    size_t        capacity = 0;     // elements per region
    UINT          stride = 0;

    bool Valid() const { return mapped != nullptr; }
    std::uint8_t* Region(UINT f) const;              // base of region f, or null
    D3D12_CPU_DESCRIPTOR_HANDLE Srv(UINT f) const;
};

// Ensure `ring` holds >= `elements` per region of `stride` bytes; (re)allocate + rebuild
// its per-region SRVs on growth. Returns false on allocation failure.
bool EnsureFrameRing(Renderer* renderer, FrameRing& ring, size_t elements, UINT stride,
                     const wchar_t* name);
void ReleaseFrameRing(Renderer* renderer, FrameRing& ring);

// A DEFAULT-heap UAV buffer of kFrameCount regions of `regionBytes` each (the GPU cull
// writes these, so they are GPU-local + UAV, not CPU-mapped like Ring). No descriptors
// here — the cull (Step 4) creates the UAVs, ExecuteIndirect (Step 6) reads by address.
struct FrameUavRing
{
    GpuResource buffer; // step 6b: self-unregistering
    size_t regionBytes = 0; // bytes per region; region f base offset = f * regionBytes

    bool Valid() const { return static_cast<bool>(buffer); } // GpuResource: explicit operator bool
};

// Ensure `ring` holds >= `regionBytes` per region; (re)allocate on growth. Registers the
// resource state (COMMON) with the tracker. Returns false on allocation failure.
// `canonical` = the state the FRAME LEAVES this buffer in (barrier plan step 6b). It differs
// per buffer even though one helper creates them all, so the caller states it.
bool EnsureFrameUavRing(Renderer* renderer, FrameUavRing& ring, size_t regionBytes,
                        D3D12_RESOURCE_STATES canonical,
                        const wchar_t* name);
void ReleaseFrameUavRing(Renderer* renderer, FrameUavRing& ring);
} // namespace render
