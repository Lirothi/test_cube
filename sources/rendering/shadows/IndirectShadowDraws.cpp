// IndirectShadowDraws: the shadow draws' PSO choices, the masked groups' per-frame table, the local views' args
// compaction. (Architecture plan R8.3 split them out of ShadowGpuData's definition into ShadowGpuData_Draw.cpp;
// R19.4 made the draws a type of their own.)
#include "rendering/shadows/IndirectShadowDraws.h"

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

// C2: the masked variant serves the whole caster set whenever any group is alpha-masked (its PS
// early-outs for opaque groups); falls back to the null-PS PSO otherwise or when it failed.
Material* IndirectShadowDraws::IndirectShadowMaterial() const
{
    return MaskedShadowsActive() ? indirectShadowMaskedMat_.get() : indirectShadowMat_.get();
}

// Same masked-selection rule, pool-format (D32) twins — the VSM per-page loop draws into the pool.
Material* IndirectShadowDraws::IndirectShadowPoolMaterial() const
{
    return MaskedShadowsActive() ? indirectShadowPoolMaskedMat_.get() : indirectShadowPoolMat_.get();
}

Material* IndirectShadowDraws::IndirectShadowTessyMaterial() const
{
    return MaskedShadowsActive() ? indirectShadowTessyMaskedMat_.get() : indirectShadowTessyMat_.get();
}

Material* IndirectShadowDraws::IndirectShadowTessyMeshMaterial() const
{
    return MaskedShadowsActive() ? indirectShadowTessyMeshMaskedMat_.get() : indirectShadowTessyMeshMat_.get();
}

Material* IndirectShadowDraws::IndirectShadowPageMaterial() const
{
    return MaskedShadowsActive() ? indirectShadowPageMaskedMat_.get() : indirectShadowPageMat_.get();
}

bool IndirectShadowDraws::MaskedShadowsActive() const
{
    if (!hasMaskedGroups_ || !indirectShadowMaskedMat_ || !indirectShadowMaskedMat_->GetPipelineState()) { return false; }
    // A6: the table PSO can only serve the first kMaxMaskedGroups masked groups; the bindless one
    // serves them all by heap index.
    return MaskedShadowsBindless() ? maskedGroupCount_ > 0 : maskedAlbedoCount_ > 0;
}

bool IndirectShadowDraws::MaskedShadowsBindless() const
{
    return indirectShadowMaskedMat_ && indirectShadowMaskedMat_->IsBindless();
}

void IndirectShadowDraws::RefreshGroupMaskForFrame(Renderer* renderer, std::uint32_t numMeshGroups)
{
    groupMaskRegion_ = 0; // the static table-path copy, written at Rebuild
    if (!renderer || !MaskedShadowsBindless() || !groupMask_.Valid() || numMeshGroups == 0 ||
        groupMaskCpu_.size() < numMeshGroups || groupMaskMd_.size() < numMeshGroups)
    {
        return;
    }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    auto* dst = reinterpret_cast<DirectX::XMUINT2*>(groupMask_.Region(f));
    if (!dst) { return; }
    for (std::uint32_t g = 0; g < numMeshGroups; ++g)
    {
        DirectX::XMUINT2 gm = groupMaskCpu_[g];
        if (const MaterialData* md = groupMaskMd_[g])
        {
            const std::uint32_t index = md->albedo.BindlessIndex();
            gm.x = index != render::BindlessHeap::kInvalidIndex ? index : 0xFFFFFFFFu; // no slot = casts solid
        }
        dst[g] = gm;
    }
    groupMaskRegion_ = f;
}

void IndirectShadowDraws::RecordLocalArgsCompact(Renderer* renderer, ID3D12GraphicsCommandList* cl, std::uint32_t views,
                                                 bool staticRows, std::uint32_t numVirtualGroups,
                                                 D3D12_CPU_DESCRIPTOR_HANDLE groupLodMegaSrv,
                                                 const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav)
{
    if (!renderer || !cl || views == 0u || !localCompactMat_) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    struct CompactCB { std::uint32_t numGroups, firstView, numViews, pad; };
    // The main rows are indexed by view slot; S7's static rows already by slot - kShadowViewCascades.
    const CompactCB c{ numVirtualGroups, staticRows ? 0u : render::kShadowViewCascades, views, 0u };
    const std::size_t src = staticRows ? 16u : 0u;
    const std::size_t outArgs = staticRows ? 18u : 14u;
    const std::size_t outCounts = staticRows ? 19u : 15u;
    // One 64-thread group per view: the helper divides both extents by its 8x8 group.
    RecordComputeDispatch(renderer, cl, localCompactMat_.get(), static_cast<UINT>(sizeof(CompactCB)),
        [c](std::uint8_t* dst) { std::memcpy(dst, &c, sizeof(c)); },
        { groupLodMegaSrv },
        { cullUav[src * render::kFrameCount + f], cullUav[outArgs * render::kFrameCount + f],
          cullUav[outCounts * render::kFrameCount + f] },
        D3D12_GPU_DESCRIPTOR_HANDLE{},
        views * kComputeDispatchGroupSize, kComputeDispatchGroupSize);
}
