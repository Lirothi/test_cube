#pragma once

// VSM's buffer helper (architecture plan R20.2b: out of VirtualShadowMap.cpp's anonymous namespace, verbatim -- the
// page allocation creates its buffers with it too).

#include <cstdint>
#include <d3d12.h>
#include <wrl/client.h>

namespace vsm
{
    // A persistent DEFAULT-heap RWStructuredBuffer<uint>[numUints] (ALLOW_UNORDERED_ACCESS), in COMMON (VsmBuffers.cpp).
    Microsoft::WRL::ComPtr<ID3D12Resource> CreateUavUintBuffer(ID3D12Device* dev, std::uint32_t numUints, const wchar_t* name);
}
