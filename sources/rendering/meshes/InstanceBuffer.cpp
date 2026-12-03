#include "rendering/meshes/InstanceBuffer.h"

#include "core/Helpers.h"
#include "rhi/GpuAlloc.h"
#include "rendering/core/Renderer.h"
#include "rhi/DescriptorAllocator.h" // R23.3: no longer through Renderer.h
#include "rhi/UploadManager.h"

void InstanceBuffer::Create(ID3D12Device* device, ResourceDeclarations decls, UINT numInstances,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    instanceCount_ = numInstances;
    const size_t byteSize = sizeof(InstanceData) * size_t(instanceCount_);

    // Prepare initial data for upload (identity + zeros)
    std::vector<InstanceData> init(instanceCount_);
    for (UINT i = 0; i < instanceCount_; ++i) {
        DirectX::XMStoreFloat4x4(&init[i].world, DirectX::XMMatrixIdentity());
        DirectX::XMStoreFloat4x4(&init[i].prevWorld, DirectX::XMMatrixIdentity());
        init[i].rotationY = 0.0f;
        init[i]._pad[0] = init[i]._pad[1] = init[i]._pad[2] = 0.0f;
    }

    // Use UploadManager to create the Default buffer with a UAV flag and transition it to UAV state immediately
    UploadManager up(device, uploadCmdList);
    Microsoft::WRL::ComPtr<ID3D12Resource> buf = up.CreateBufferWithData(
        init.data(), byteSize,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        MemTag::MeshInstances, L"GpuInstanced.Instances");
    // Written as a UAV by the rotation compute, but every draw that follows flips it back to
    // shader-readable, which is where the frame leaves it.
    buffer_.Attach(decls, std::move(buf), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        L"GpuInstanced.Instances");

    // Take ownership of the upload resources so they survive until the copy executes
    up.StealKeepAlive(uploadKeepAlive);

    // Create persistent CPU descriptors (SRV/UAV) and copy them into the shader-visible heap each frame
    CreateCpuDescriptors_(device);
}

void InstanceBuffer::CreateCpuDescriptors_(ID3D12Device* device)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 2;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE; // CPU-only
    ThrowIfFailed(gpu::CreateDescriptorHeap(device, &hd, MemTag::MeshInstances, L"InstanceBuffer_DESCRIPTOR_HEAP",
        IID_PPV_ARGS(&cpuHeap_)));

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    srvCPU_ = cpuHeap_->GetCPUDescriptorHandleForHeapStart();
    uavCPU_ = srvCPU_; uavCPU_.ptr += inc;

    // SRV (structured buffer)
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = instanceCount_;
    srv.Buffer.StructureByteStride = sizeof(InstanceData);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    device->CreateShaderResourceView(buffer_.Get(), &srv, srvCPU_);

    // UAV (structured buffer)
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0;
    uav.Buffer.NumElements = instanceCount_;
    uav.Buffer.StructureByteStride = sizeof(InstanceData);
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    device->CreateUnorderedAccessView(buffer_.Get(), nullptr, &uav, uavCPU_);
}

D3D12_GPU_DESCRIPTOR_HANDLE InstanceBuffer::GetSRVForFrame(Renderer* renderer)
{
    auto& da = renderer->GetDescAlloc();           // transient shader-visible heap (reset in EndFrame)
    auto h = da.Alloc();
    renderer->GetDevice()->CopyDescriptorsSimple(
        1, h.cpu, srvCPU_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return h.gpu;
}

D3D12_GPU_DESCRIPTOR_HANDLE InstanceBuffer::GetUAVForFrame(Renderer* renderer)
{
    auto& da = renderer->GetDescAlloc();
    auto h = da.Alloc();
    renderer->GetDevice()->CopyDescriptorsSimple(
        1, h.cpu, uavCPU_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return h.gpu;
}
