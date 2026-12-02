// GpuScene: the per-frame GPU culls -- the shadow views' and the camera's rows (PrepareCullPass / RecordCull),
// the sun's SDSM partitions, the cascades' light-space HZB pass B, its stats.
// (Architecture plan R8.3: the class's definition split by responsibility, bodies unchanged; the GPU scene itself is
// GpuScene.cpp.)
#include "rendering/shadows/GpuScene.h"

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

GpuScene::CullDecisions GpuScene::PrepareCullPass(RenderGraphPassContext& ctx)
{
    return cull_.PrepareCullPass(ctx, *this);
}

void GpuScene::RecordCull(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                               const CullDecisions& dec)
{
    cull_.RecordCull(renderer, cl, dec, *this);
}

GpuScene::DirectionalCullDecisions GpuScene::PrepareDirectionalCullPass(
    RenderGraphPassContext& ctx, D3D12_CPU_DESCRIPTOR_HANDLE planeSrv, std::uint32_t views,
    D3D12_GPU_VIRTUAL_ADDRESS hzbCB, bool hzb)
{
    return cull_.PrepareDirectionalCullPass(ctx, planeSrv, views, hzbCB, hzb, *this);
}

void GpuScene::RecordSdsmCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                       const CullPostDecisions& dec, D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    cull_.RecordSdsmCullPost(renderer, cl, dec, hzbCB, *this);
}

void GpuScene::RecordDirectionalCull(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                          const DirectionalCullDecisions& dec)
{
    cull_.RecordDirectionalCull(renderer, cl, dec, *this);
}

std::uint32_t GpuScene::CountCpuTailCasters(
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects) const
{
    std::uint32_t n = 0;
    for (const auto& objPtr : objects)
    {
        const RenderableObjectBase* obj = objPtr.get();
        if (!obj || !obj->IsGpuInstancedCaster()) { continue; }
        if (IsGiFoldedActive(obj)) { continue; }
        if (!obj->IsVisible() || !obj->CastsShadow()) { continue; }
        n += std::max<std::uint32_t>(1u, obj->GetInstanceCasterCount());
    }
    return n;
}

void GpuScene::RecordCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullPostDecisions& dec)
{
    cull_.RecordCullPost(renderer, cl, dec, *this);
}

// R19.5: the stats readback is ShadowCull's; these two keep the old names for the passes that still call them.
void GpuScene::EnsureHzbStatsReadback(Renderer* renderer)
{
    cull_.EnsureHzbStatsReadback(renderer ? renderer->GetDevice() : nullptr);
}

void GpuScene::PollHzbStats(Renderer* renderer)
{
    if (renderer) { cull_.PollHzbStats(renderer->GetTotalFrameNumber()); }
}
