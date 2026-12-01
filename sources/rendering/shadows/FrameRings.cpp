// render::FrameRing / FrameUavRing: the GPU scene's rings (architecture plan R19.3.0 moved them, bodies unchanged, out of
// ShadowGpuData.cpp, where they were ShadowGpuData::Ring / UavRing).
#include "rendering/shadows/FrameRings.h"

#include <algorithm>
#include <utility>
#include "rendering/core/Renderer.h"
#include "rhi/DeferredRelease.h" // R16.9: an outgrown ring goes to the deferred release
#include "rhi/GpuAlloc.h"

namespace render
{
// ---- Ring: upload-heap kFrameCount-region structured buffer ----------------

std::uint8_t* FrameRing::Region(UINT f) const
{
    if (!mapped || f >= render::kFrameCount) { return nullptr; }
    return mapped + static_cast<size_t>(f) * capacity * stride;
}

D3D12_CPU_DESCRIPTOR_HANDLE FrameRing::Srv(UINT f) const
{
    if (f >= render::kFrameCount) { return {}; }
    return srvHandles[f];
}

void ReleaseFrameRing(Renderer* renderer, FrameRing& ring)
{
    (void)renderer;
    if (ring.buffer)
    {
        // R16.9: all kFrameCount regions live in one buffer, and the frames in flight read theirs -- an outgrown ring
        // goes to the deferred-release service (released, and unregistered, once their frames are done), never at once.
        // Today the rings grow in a caster-set rebuild's frame, after UpdateForFrame's wait; a growth without that wait
        // is now safe as well.
        ring.buffer->Unmap(0, nullptr);
        render::deferred::Retire(std::move(ring.buffer), "shadow ring");
    }
    ring.mapped = nullptr;
    ring.capacity = 0;
    ring.stride = 0;
    if (ring.srvHeap)
    {
        // A CPU-only heap (its views are copied into the frame's table when recorded); it goes with its buffer anyway.
        render::deferred::Retire([heap = std::move(ring.srvHeap)]() mutable { heap.Reset(); }, 0, "shadow ring views");
    }
    ring.srvHandles.fill({});
}

bool EnsureFrameRing(Renderer* renderer, FrameRing& ring, size_t elements, UINT stride,
                     const wchar_t* name)
{
    if (!renderer || !renderer->GetDevice() || stride == 0)
    {
        return false;
    }

    if (ring.buffer && ring.mapped && ring.srvHandles[0].ptr != 0 &&
        ring.capacity >= elements && ring.stride == stride)
    {
        return true; // existing allocation fits — reuse (no realloc)
    }

    ReleaseFrameRing(renderer, ring);

    const size_t newCapacity = std::max<size_t>(elements, 1);
    // Ring buffer: render::kFrameCount contiguous regions of newCapacity elements.
    const size_t totalElements = newCapacity * render::kFrameCount;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(totalElements) * stride;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    HRESULT hr = gpu::CreateCommittedResource(renderer->GetDevice(),
        &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        MemTag::ShadowGpuData, name,
        IID_PPV_ARGS(buffer.GetAddressOf()));
    if (FAILED(hr) || !buffer)
    {
        return false;
    }

    D3D12_RANGE range{ 0, 0 };
    void* mapped = nullptr;
    hr = buffer->Map(0, &range, &mapped);
    if (FAILED(hr) || !mapped)
    {
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.NumDescriptors = render::kFrameCount; // one SRV per ring region
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap;
    hr = gpu::CreateDescriptorHeap(renderer->GetDevice(), &heapDesc, MemTag::ShadowGpuData, L"ShadowGpuData.RingSrvHeap", IID_PPV_ARGS(srvHeap.GetAddressOf()));
    if (FAILED(hr) || !srvHeap)
    {
        buffer->Unmap(0, nullptr);
        return false;
    }

    const D3D12_CPU_DESCRIPTOR_HANDLE srvBase = srvHeap->GetCPUDescriptorHandleForHeapStart();
    if (srvBase.ptr == 0)
    {
        buffer->Unmap(0, nullptr);
        return false;
    }
    const UINT srvIncr = renderer->GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Buffer.FirstElement = static_cast<UINT64>(f) * newCapacity; // region f
        srvDesc.Buffer.NumElements = static_cast<UINT>(newCapacity);
        srvDesc.Buffer.StructureByteStride = stride;
        srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        D3D12_CPU_DESCRIPTOR_HANDLE h{ srvBase.ptr + static_cast<SIZE_T>(f) * srvIncr };
        renderer->GetDevice()->CreateShaderResourceView(buffer.Get(), &srvDesc, h);
        ring.srvHandles[f] = h;
    }

    // Upload-heap rings never leave GENERIC_READ, so creation and resting state match.

    ring.capacity = newCapacity;
    ring.stride = stride;
    ring.buffer.Attach(renderer->Declarations(), buffer, D3D12_RESOURCE_STATE_GENERIC_READ, name);
    ring.mapped = static_cast<std::uint8_t*>(mapped);
    ring.srvHeap = srvHeap;
    return true;
}

// ---- UavRing: default-heap UAV kFrameCount-region buffer -------------------

void ReleaseFrameUavRing(Renderer* renderer, FrameUavRing& ring)
{
    (void)renderer;
    // R16.9: as ReleaseFrameRing -- the frames in flight write and read their regions of the outgrown buffer.
    render::deferred::Retire(std::move(ring.buffer), "shadow uav ring");
    ring.regionBytes = 0;
}

bool EnsureFrameUavRing(Renderer* renderer, FrameUavRing& ring, size_t regionBytes,
                        D3D12_RESOURCE_STATES canonical,
                        const wchar_t* name)
{
    if (!renderer || !renderer->GetDevice())
    {
        return false;
    }

    // Never a zero-size region. On 16 bytes: region f starts at f x regionBytes, and a RAW view must start there. 142 views x one group x 20 B = 2840 removed the device
    // at the view's creation on a level with nothing in it (and on any odd number of groups: Release says only 0x887A0005 at the next create).
    regionBytes = std::max<size_t>((regionBytes + 15u) & ~static_cast<size_t>(15u), 16);
    if (ring.buffer && ring.regionBytes >= regionBytes)
    {
        return true; // existing allocation fits — reuse (consumers index via regionBytes getter)
    }

    ReleaseFrameUavRing(renderer, ring);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(regionBytes) * render::kFrameCount;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    HRESULT hr = gpu::CreateCommittedResource(renderer->GetDevice(),
        &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr,
        MemTag::ShadowGpuData, name,
        IID_PPV_ARGS(buffer.GetAddressOf()));
    if (FAILED(hr) || !buffer)
    {
        return false;
    }

    ring.buffer.Attach(renderer->Declarations(), buffer,
        D3D12_RESOURCE_STATE_COMMON, canonical, name);
    ring.regionBytes = regionBytes;
    return true;
}
} // namespace render
