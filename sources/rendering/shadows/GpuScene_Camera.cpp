// GpuScene: the camera's indirect G-buffer -- its two-pass HZB occlusion, the command order and the draws,
// Tessy's cluster G-buffer.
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

GpuScene::CamCullPostDecisions GpuScene::PrepareCamCullPostPass(RenderGraphPassContext& ctx)
{
    return camGbuf_.PrepareCamCullPostPass(ctx, *this);
}

void GpuScene::RecordCamCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CamCullPostDecisions& dec)
{
    camGbuf_.RecordCamCullPost(renderer, cl, dec, *this);
}

bool GpuScene::GBufferIndirectReady() const
{
    return camGbuf_.GBufferIndirectReady(*this);
}

bool GpuScene::RecordIndirectGBufferDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                               D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe,
                                               std::uint32_t vgBegin, std::uint32_t vgEnd, bool passB)
{
    return camGbuf_.RecordIndirectGBufferDraws(renderer, cl, viewCB, wireframe, vgBegin, vgEnd, passB, *this);
}

void GpuScene::RecordTessyGBufferDraws_(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                             bool wireframe, std::uint32_t rowFirst, std::uint32_t slices)
{
    camGbuf_.RecordTessyGBufferDraws_(renderer, cl, viewCB, wireframe, rowFirst, slices, *this);
}

