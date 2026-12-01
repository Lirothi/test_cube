// ShadowCull: the post culls' pass builders, the cascade HZB's frame views, the HZB stats readback. (Architecture
// plan R8.3 split them out of ShadowGpuData's definition into ShadowGpuData_Cull.cpp; R19.5 made the culls a type
// of their own.)
#include "rendering/shadows/ShadowCull.h"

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

ShadowCull::CullPostDecisions ShadowCull::PrepareSdsmCullPostPass(RenderGraphPassContext& ctx,
                                                                  D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    // The Legacy twin's gate, minus `cascadeHzb_.Active()` (which is CascadeHzb's own CPU matrix
    // history -- SDSM has none, its matrices live in `hzbCB`).
    CullPostDecisions dec{};
    if (!hzbCullThisFrame_ || hzbCB == 0 || !cullPostMat_ || !HzbRingsValid() || !cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer->GetDevice());
    dec.stats = hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber();
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

ShadowCull::CullPostDecisions ShadowCull::PrepareCullPostPass(RenderGraphPassContext& ctx)
{
    CullPostDecisions dec{};
    if (!hzbCullThisFrame_ || !cullPostMat_ || !HzbRingsValid() || !cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    // Where the main cull left them; declared again so the point is complete on its own.
    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Pass B consumes the args + list exactly as the main pair; the counters go out to the
    // readout (a 32-byte copy) and back to their resting state.
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer->GetDevice());
    dec.stats = hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void ShadowCull::EnsureHzbStatsReadback(ID3D12Device* dev)
{
    if (hzbStatsReadback_ || !dev) { return; }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(kHzbStatsBytes) * render::kFrameCount;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowGpuData, L"ShadowGpuData.HzbStatsReadback",
                                            IID_PPV_ARGS(hzbStatsReadback_.GetAddressOf()))))
    {
        hzbStatsReadback_.Reset();
        return;
    }
    hzbStatsFrame_.fill(0);
}

void ShadowCull::PollHzbStats(std::uint64_t now)
{
    // The slot of frame N - kFrameCount: its fence passed in this frame's BeginFrame.
    if (!hzbStatsReadback_) { return; }
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (hzbStatsFrame_[s] != want || want == 0) { continue; }
        const UINT64 begin = static_cast<UINT64>(s) * kHzbStatsBytes;
        const D3D12_RANGE range{ begin, begin + kHzbStatsBytes };
        void* mapped = nullptr;
        if (FAILED(hzbStatsReadback_->Map(0, &range, &mapped)) || !mapped) { return; }
        std::memcpy(hzbStats_.data(), static_cast<const std::uint8_t*>(mapped) + begin, kHzbStatsBytes);
        const D3D12_RANGE noWrite{ 0, 0 };
        hzbStatsReadback_->Unmap(0, &noWrite);
        hzbStatsFrame_[s] = 0;
        return;
    }
}

void ShadowCull::SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber,
                                    bool wantOn, UINT contentRes, bool indirectReady)
{
    const bool ready = wantOn && renderer && cascadeHzb_.EnsureResources(renderer, contentRes);
    cascadeHzb_.SetFrameViews(lightViewProj, frameNumber, ready && indirectReady && HzbRingsValid());
}

ShadowCull::SdsmHzbState ShadowCull::SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber,
                                                      bool wantOn, UINT contentRes, bool indirectReady)
{
    SdsmHzbState s{};
    const bool ready = wantOn && renderer && cascadeHzb_.EnsureResources(renderer, contentRes);
    const bool on = ready && indirectReady && HzbRingsValid();
    cascadeHzb_.SetFrameExternalViews(frameNumber, on);
    s.on = on && cascadeHzb_.Active();
    if (!s.on) { return s; }
    // The rows FillParams would have produced, minus the matrices (the analyze has those).
    // Half the content: hzb_cull.hlsli derives mip-0 texels as view pixels >> 1, and mip 0 is a
    // quarter of the tile -- CascadeHzb::EnsureResources' own arithmetic, not a second guess.
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        s.prevValid[c] = cascadeHzb_.PrevValid(c) ? 1u : 0u;
    }
    render::CascadeHzb::GpuParams p{};
    cascadeHzb_.FillParams(p, true);
    s.viewRect[0] = p.gHzbViewRect[0];
    s.viewRect[1] = p.gHzbViewRect[1];
    s.viewRect[2] = p.gHzbViewRect[2];
    s.viewRect[3] = p.gHzbViewRect[3];
    s.hzbSize[0] = p.gHzbSize.x;
    s.hzbSize[1] = p.gHzbSize.y;
    return s;
}
