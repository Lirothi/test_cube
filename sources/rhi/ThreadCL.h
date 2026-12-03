#pragma once
// Architecture plan R23.1 (docs/architecture_review_plan.md): a command list a thread records into, with its allocator
// and type -- what Renderer::BeginThreadCommandList hands out (Renderer::ThreadCL names it) and a render graph pass
// context opens (RenderGraphPassContext.h), out of Renderer so the context needs no renderer.
#include <d3d12.h>

namespace rhi {
struct ThreadCL {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
};
} // namespace rhi
