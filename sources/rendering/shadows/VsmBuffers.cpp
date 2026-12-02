// VSM's buffer helper (architecture plan R20.2b: out of VirtualShadowMap.cpp's anonymous namespace, verbatim).
#include "rendering/shadows/VsmBuffers.h"

#include "core/memory/MemTags.h"
#include "rhi/GpuAlloc.h"

namespace vsm
{
    // A persistent DEFAULT-heap RWStructuredBuffer<uint>[numUints] (ALLOW_UNORDERED_ACCESS).
    // Used for the Step-20 allocation state buffers.
    //
    // P12.2: this used to take the resting state and pass it as InitialState, on the belief that a
    // buffer is "created directly there". It is not -- D3D12 creates EVERY buffer in COMMON and
    // ignores the request (GBV id=1328), so the parameter described something that never happened.
    // It is gone rather than defaulted, because a parameter the driver discards is a parameter that
    // misleads its next reader. The resting state is still declared, at the Attach on each caller,
    // which is the fact the canonical registry actually stores; state promotion makes the first use
    // correct from COMMON.
    Microsoft::WRL::ComPtr<ID3D12Resource> CreateUavUintBuffer(ID3D12Device* dev,
        std::uint32_t numUints, const wchar_t* name)
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(numUints) * sizeof(std::uint32_t);
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, MemTag::ShadowVsm, name, IID_PPV_ARGS(res.GetAddressOf()))) || !res)
        {
            return nullptr;
        }
        return res;
    }
}
