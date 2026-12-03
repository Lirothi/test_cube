#pragma once
// Architecture plan R23.3 (docs/architecture_review_plan.md): a descriptor block's handles -- what a staged table
// hands back (Renderer::StageSrvUavTable) -- without the heap that makes it (DescriptorHeapGPU.h).
#include <cstdint>

#include <d3d12.h>

struct GpuDescHandle {
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    uint32_t index = 0;
};
