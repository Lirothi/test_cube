// GpuScene: Tessy -- the atlas's cull and draw, the sun's cluster cull and draw, the
// cluster view, the atlas's stats. (The cluster tables are TessyClusterTables.cpp since R19.2a.)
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

void GpuScene::RecordTessySunCull_(Renderer* renderer, ID3D12GraphicsCommandList* cl, const DirectionalCullDecisions& dec,
                                        bool empty)
{
    tessyAtlas_.RecordTessySunCull_(renderer, cl, dec, empty, *this);
}

void GpuScene::RecordTessySunDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t partition,
                                       D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    tessyAtlas_.RecordTessySunDraw(renderer, cl, partition, viewCB, *this);
}

void GpuScene::PollTessyAtlasStats(Renderer* renderer)
{
    if (renderer) { tessyAtlas_.PollStats(renderer->GetTotalFrameNumber()); }
}

D3D12_GPU_DESCRIPTOR_HANDLE GpuScene::TessyAtlasDrawTable(Renderer* renderer, UINT f)
{
    return tessyAtlas_.TessyAtlasDrawTable(renderer, f, *this);
}

bool GpuScene::RecordTessyView(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    return tessyAtlas_.RecordTessyView(renderer, cl, viewCB, *this);
}

void GpuScene::RecordTessyAtlasCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullDecisions& dec,
                                         std::uint32_t rowSet, D3D12_CPU_DESCRIPTOR_HANDLE frustumSrv, bool empty,
                                         D3D12_CPU_DESCRIPTOR_HANDLE partitionSrv, float sunTexels)
{
    tessyAtlas_.RecordTessyAtlasCull(renderer, cl, dec, rowSet, frustumSrv, empty, partitionSrv, sunTexels, *this);
}

D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::TessySrv(UINT slot) const
{
    return megaReady_ ? tessyTables_.Srv(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
