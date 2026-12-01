// TessyAtlas: the Tessy atlas's buffers and their descriptors, its stats readback. (Architecture plan R8.3 split them
// out of ShadowGpuData's definition into ShadowGpuData_Tessy.cpp; R19.2b made the atlas a type of its own.)
#include "rendering/shadows/TessyAtlas.h"

#include "core/logging/Log.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include "core/task/TaskSystem.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/math/Frustum.h"
#include "materials/MaterialData.h" // C2: per-slot alphaMask/alphaCutoff/albedo for masked shadows
#include "rendering/core/Renderer.h"
#include "rendering/core/GpuIdlePoint.h" // R8.1: UpdateForFrame's rebuild waits through the frame's one idle point
#include "rendering/core/RenderGraph.h" // PrepareCullPass takes a RenderGraphPassContext&
#include "rendering/core/ComputeDispatch.h"
#include "rhi/CommandListBindState.h" // A6: the merged draws bypass the bind cache
#include "rendering/core/RasterSettings.h"       // A6: raster.bindless gates the merged path
#include "rhi/Device.h"       // GbvEnabled: GBV takes the per-group path (id=1044)
#include "rhi/GpuAlloc.h"
#include "rhi/DeferredRelease.h"      // R16.9: an outgrown ring, the old mega buffers
#include <chrono>                                // A6: the throttled readout
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::g_shadowLodBias + ShadowTierBaseLod (per-view LOD)
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kNumCascades / kNumClipmapLevels (view tiers)
#include "rendering/lighting/LightManager.h"
#include "rendering/renderables/GBufferRenderable.h" // C2: per-slot MaterialData accessor
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/IInstanceable.h"
#include "rendering/renderables/InstanceTypes.h" // Tessy N5: MaterialSurfaceParamsGpu by mesh group
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N4: tessy::g_atlas
#include "rendering/wind/WindState.h" // W8: g_windFadeStart/End (distance-fade mover re-check)
#include "shaders/shared/shadow_cull.h" // ShadowCullCB's fields, once (R5.3)
#include "shaders/shared/tessy_atlas_cull.h" // AtlasCullCB's fields, once (R5.3)

void TessyAtlas::EnsureStatsReadback(ID3D12Device* dev)
{
    if (tessyAtlasStatsReadback_ || !dev) { return; }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(kTessyAtlasCounterBytes) * render::kFrameCount;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowTessy, L"Tessy.AtlasStatsReadback",
                                            IID_PPV_ARGS(tessyAtlasStatsReadback_.GetAddressOf()))))
    {
        tessyAtlasStatsReadback_.Reset();
        return;
    }
    tessyAtlasStatsFrame_.fill(0);
}

void TessyAtlas::PollStats(std::uint64_t now)
{
    // As PollHzbStats: the slot of frame N - kFrameCount, whose fence passed in this frame's BeginFrame.
    if (!tessyAtlasStatsReadback_) { return; }
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (tessyAtlasStatsFrame_[s] != want || want == 0) { continue; }
        const D3D12_RANGE range{ s * kTessyAtlasCounterBytes, (s + 1u) * kTessyAtlasCounterBytes };
        void* mapped = nullptr;
        if (FAILED(tessyAtlasStatsReadback_->Map(0, &range, &mapped)) || !mapped) { return; }
        std::memcpy(tessyAtlasStats_.data(), static_cast<const std::uint8_t*>(mapped) + s * kTessyAtlasCounterBytes, kTessyAtlasCounterBytes);
        const D3D12_RANGE noWrite{ 0, 0 };
        tessyAtlasStatsReadback_->Unmap(0, &noWrite);
        tessyAtlasStatsFrame_[s] = 0;
        LOG_INFO_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                           "tessy.atlas: {} + {} meshlet records, camera {} (cap {} a row set), {} views did not fit, "
                           "{} clusters tested, {} camera clusters deferred to pass B, camera pass A {} triangles ({} DAG clusters); "
                           "sdsm {} meshlet records, {} runs did not fit, {} clusters tested, {} triangles",
                           tessyAtlasStats_[0], tessyAtlasStats_[1], tessyAtlasStats_[2], kTessyAtlasRowSetCap, tessyAtlasStats_[3],
                           tessyAtlasStats_[4], tessyAtlasStats_[5], tessyAtlasStats_[6], tessyAtlasStats_[7],
                           tessyAtlasStats_[8], tessyAtlasStats_[9], tessyAtlasStats_[10], tessyAtlasStats_[11]);
        return;
    }
}

// Tessy N4: the atlas views' cluster buffers -- fixed sizes, one region a frame each, created once (GPU-idle: the
// cluster tables' upload) and kept. Descriptors per frame: [0] records UAV, [1] view info UAV, [2] args RAW UAV,
// [3] counters RAW UAV, [4] records SRV, [5] view info SRV.
void TessyAtlas::EnsureResources(ID3D12Device* dev, ResourceDeclarations decls)
{
    if (!dev || tessyAtlasHeap_) { return; }
    const UINT64 recordBytes = static_cast<UINT64>(kTessyAtlasRecordCap) * 16u;
    const UINT64 infoBytes = static_cast<UINT64>(kTessyAtlasRows) * 8u;
    const UINT64 argsBytes = kTessyAtlasArgsRegionBytes;
    const UINT64 counterBytes = kTessyAtlasCounterBytes;
    const auto make = [&](UINT64 regionBytes, const wchar_t* name, GpuResource& out) -> bool
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = regionBytes * render::kFrameCount;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                MemTag::ShadowTessy, name, IID_PPV_ARGS(res.GetAddressOf()))) || !res)
        {
            return false;
        }
        out.Attach(decls, std::move(res), D3D12_RESOURCE_STATE_COMMON, name);
        return true;
    };
    const UINT64 deferBytes = static_cast<UINT64>(kTessyCamDeferCap) * 16u;
    if (!make(recordBytes, L"Tessy.AtlasVisible", tessyAtlasVisible_) || !make(infoBytes, L"Tessy.AtlasViewInfo", tessyAtlasInfo_) ||
        !make(argsBytes, L"Tessy.AtlasArgs", tessyAtlasArgs_) || !make(counterBytes, L"Tessy.AtlasCounters", tessyAtlasCounter_) ||
        !make(deferBytes, L"Tessy.CamDeferred", tessyCamDeferred_))
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "tessy: the atlas cluster buffers could not be allocated (tessy.atlas off)");
        tessyAtlasVisible_.Reset(); tessyAtlasInfo_.Reset(); tessyAtlasArgs_.Reset(); tessyAtlasCounter_.Reset(); tessyCamDeferred_.Reset();
        return;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kTessyAtlasDescriptorsPerFrame * render::kFrameCount;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowTessy, L"Tessy.AtlasHeap", IID_PPV_ARGS(tessyAtlasHeap_.GetAddressOf()))))
    {
        tessyAtlasHeap_.Reset();
        return;
    }
    tessyAtlasIncr_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        const auto uav = [&](UINT slot, ID3D12Resource* res, UINT64 regionBytes, UINT stride)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            if (stride == 0u)
            {
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                ud.Buffer.FirstElement = f * (regionBytes / 4u);
                ud.Buffer.NumElements = static_cast<UINT>(regionBytes / 4u);
            }
            else
            {
                ud.Format = DXGI_FORMAT_UNKNOWN;
                ud.Buffer.StructureByteStride = stride;
                ud.Buffer.FirstElement = f * (regionBytes / stride);
                ud.Buffer.NumElements = static_cast<UINT>(regionBytes / stride);
            }
            dev->CreateUnorderedAccessView(res, nullptr, &ud, Descriptor(f, slot));
        };
        const auto srv = [&](UINT slot, ID3D12Resource* res, UINT64 regionBytes, UINT stride)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.StructureByteStride = stride;
            sd.Buffer.FirstElement = f * (regionBytes / stride);
            sd.Buffer.NumElements = static_cast<UINT>(regionBytes / stride);
            dev->CreateShaderResourceView(res, &sd, Descriptor(f, slot));
        };
        uav(0u, tessyAtlasVisible_.Get(), recordBytes, 16u);
        uav(1u, tessyAtlasInfo_.Get(), infoBytes, 8u);
        uav(2u, tessyAtlasArgs_.Get(), argsBytes, 0u);
        uav(3u, tessyAtlasCounter_.Get(), counterBytes, 0u);
        srv(4u, tessyAtlasVisible_.Get(), recordBytes, 16u);
        srv(5u, tessyAtlasInfo_.Get(), infoBytes, 8u);
        uav(6u, tessyCamDeferred_.Get(), deferBytes, 16u);
        srv(7u, tessyCamDeferred_.Get(), deferBytes, 16u);
        {
            // tessy.sdsm: the SDSM rows' counters alone (Main_SdsmCull clears them; a RAW view starts on 16 bytes).
            static_assert(kTessySunCounterOffset % 16u == 0u && kTessyAtlasCounterBytes % 16u == 0u &&
                          kTessySunCounterOffset + kTessySunCounterBytes <= kTessyRectCulledOffset, "RAW views start on 16 bytes");
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            ud.Buffer.FirstElement = (f * counterBytes + kTessySunCounterOffset) / 4u;
            ud.Buffer.NumElements = kTessySunCounterBytes / 4u;
            dev->CreateUnorderedAccessView(tessyAtlasCounter_.Get(), nullptr, &ud, Descriptor(f, 8u));
        }
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE TessyAtlas::Descriptor(UINT frame, UINT slot) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = tessyAtlasHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(frame * kTessyAtlasDescriptorsPerFrame + slot) * tessyAtlasIncr_;
    return h;
}
