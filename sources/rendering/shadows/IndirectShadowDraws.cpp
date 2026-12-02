// IndirectShadowDraws: the shadow draws' PSO choices, the masked groups' per-frame table, the local views' args
// compaction. (Architecture plan R8.3 split them out of ShadowGpuData's definition into ShadowGpuData_Draw.cpp;
// R19.4 made the draws a type of their own.)
#include "rendering/shadows/IndirectShadowDraws.h"

#include <cstring>
#include "materials/Material.h"
#include "materials/MaterialData.h"            // the masked groups' albedo slots
#include "rendering/core/ComputeDispatch.h"    // RecordComputeDispatch, kComputeDispatchGroupSize
#include "rendering/core/RenderConstants.h"    // render::kFrameCount, kShadowViewCascades
#include "rendering/core/Renderer.h"
#include "rhi/BindlessHeap.h"                  // render::BindlessHeap::kInvalidIndex
#include "rendering/shadows/GpuScene.h" // R19.7: the scene the moved binders read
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
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/math/Frustum.h"
#include "rendering/core/GpuIdlePoint.h" // R8.1: UpdateForFrame's rebuild waits through the frame's one idle point
#include "rendering/core/RenderGraph.h" // PrepareCullPass takes a RenderGraphPassContext&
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

// R19.7: the draws' shader resources, created once with the GPU scene's (GpuScene::EnsureShaderResources' blocks,
// verbatim): the local views' args compaction, the indirect depth PSOs and their twins, the atlas clusters' mesh
// shaders. False when the plain indirect PSO failed -- the indirect path is then off.
bool IndirectShadowDraws::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    // Local-light plan S6a: the atlas local views' args compaction. Optional -- without it a view keeps one
    // ExecuteIndirect per mesh group.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_args_compact_cs.hlsl";
        cd.csEntry = "CSMain";
        localCompactMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!localCompactMat_ || !localCompactMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "shadow_args_compact_cs.hlsl did not build a PSO; local-light views keep one ExecuteIndirect per group");
            localCompactMat_.reset();
        }
    }
    // Step 5: the indirect depth-only shadow PSO. Depth-only (numRT 0, D16, LESS_EQUAL) mirroring
    // ConfigureShadowPipeline; the PosOnly_InstCasterId layout binds the mesh vertex stream (slot
    // 0) + the visible-list caster-id stream (slot 1, per-instance). Compiled now; drawn in Step 6.
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/shadow_indirect_csm.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        // S6: the two ATLAS PSOs (Legacy CSM cascades, spot, point) carry the vertex normal and
        // the SHADOW_DEPTH_BIAS permutation. The four VSM PSOs below deliberately do not -- each
        // starts from a gd.defines.clear() and the position-only layout, so the VSM page render
        // fetches position alone and this step costs it nothing at all.
        gd.defines.emplace_back("SHADOW_DEPTH_BIAS", "1");
        gd.inputLayoutKey = "PosNrm_InstCasterId";
        gd.topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.numRT = 0;
        gd.dsvFormat = DXGI_FORMAT_D16_UNORM;
        gd.depth.DepthEnable = TRUE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        gd.blend.RenderTarget[0].BlendEnable = FALSE;
        indirectShadowMat_ = mm->GetOrCreateGraphics(renderer, gd);
        // Plan S4: both atlas PSOs get the local views' linear-depth twin (the spot / point passes pick it per view).
        if (indirectShadowMat_ && indirectShadowMat_->GetPipelineState())
        {
            mm->LinkLinearDepthVariant(renderer, *indirectShadowMat_);
        }

        // C2: the SHADOW_MASKED variant — selected by IndirectShadowMaterial() whenever the
        // caster set contains alpha-masked groups (opaque groups early-out in its PS, so ONE
        // PSO serves the whole set and the single-ExecuteIndirect structure stays). CULL_NONE:
        // masked foliage is authored double-sided, and depth-only backface culling would drop
        // casters. Failure is non-fatal — masked groups just cast solid shadows.
        gd.inputLayoutKey = "PosNrmUV_InstCasterId";
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        indirectShadowMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowMaskedMat_ || !indirectShadowMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "masked indirect shadow PSO FAILED (masked casters cast solid shadows)");
            indirectShadowMaskedMat_.reset();
        }
        else
        {
            mm->LinkLinearDepthVariant(renderer, *indirectShadowMaskedMat_); // plan S4
        }

        // Pool-format twins of the two PSOs above, for the VSM per-page LOOP fallback: same shader,
        // same state, but the POOL's D32_FLOAT depth format (the Legacy atlases stay D16, and one
        // PSO cannot serve two DSV formats). Optional like the masked variant — a failure only
        // costs the loop fallback, which the single-draw path already covers.
        gd.dsvFormat = DXGI_FORMAT_D32_FLOAT;
        gd.defines.clear();
        gd.inputLayoutKey = "PosOnly_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        indirectShadowPoolMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowPoolMat_ || !indirectShadowPoolMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "pool-format indirect shadow PSO FAILED (per-page loop fallback off)");
            indirectShadowPoolMat_.reset();
        }
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.inputLayoutKey = "PosUV_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        indirectShadowPoolMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowPoolMaskedMat_ || !indirectShadowPoolMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "pool-format masked indirect shadow PSO FAILED (per-page loop fallback off)");
            indirectShadowPoolMaskedMat_.reset();
        }

        // Single-draw page render: the VSM_PAGE permutations, used only by the VSM per-page pass.
        // Identical pipeline state to the pool pair above (D32 — they also draw into the pool) — the
        // whole difference lives in the shader (page index unpacked from the caster id, projection +
        // wind read from an SRV instead of the b1 root CBV, page borders emitted as SV_ClipDistance
        // instead of a per-page scissor), so the input layouts are unchanged: the same uint arrives
        // in CASTERID, only reinterpreted. Optional — on failure IndirectShadowPageMaterial()
        // returns null and RecordPageRender stays on the per-page loop, so shadows remain correct
        // either way.
        gd.defines.clear();
        gd.defines.emplace_back("VSM_PAGE", "1");
        gd.inputLayoutKey = "PosOnly_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        indirectShadowPageMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowPageMat_ || !indirectShadowPageMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_PAGE indirect shadow PSO FAILED (single-draw page render off)");
            indirectShadowPageMat_.reset();
        }

        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.inputLayoutKey = "PosUV_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_NONE; // double-sided foliage, as above
        indirectShadowPageMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowPageMaskedMat_ || !indirectShadowPageMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_PAGE masked indirect shadow PSO FAILED (single-draw page render off)");
            indirectShadowPageMaskedMat_.reset();
        }

        // Tessy N3: the cluster twins -- the page PSOs' state, no input layout (the VS reads the mega buffers by
        // SV_VertexID / SV_InstanceID). Optional: without them every caster stays on the classic page draw.
        gd.defines.clear();
        gd.defines.emplace_back("VSM_TESSY", "1");
        gd.inputLayoutKey = "";
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        indirectShadowTessyMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowTessyMat_ || !indirectShadowTessyMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY indirect shadow PSO FAILED (tessy.vsm off)");
            indirectShadowTessyMat_.reset();
        }
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.raster.CullMode = D3D12_CULL_MODE_NONE; // double-sided foliage, as above
        indirectShadowTessyMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!indirectShadowTessyMaskedMat_ || !indirectShadowTessyMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY masked indirect shadow PSO FAILED (tessy.vsm off)");
            indirectShadowTessyMaskedMat_.reset();
        }

        // Tessy N6: the mesh shader twins of the two above (MSMain, the same state, the same table). Only with a
        // mesh shader tier; without them `tessy.raster` 1 draws through the VS path.
        if (renderer->RhiDevice().SupportsMeshShaders())
        {
            gd.defines.clear();
            gd.defines.emplace_back("VSM_TESSY", "1");
            gd.defines.emplace_back("VSM_TESSY_MS", "1");
            gd.msEntry = "MSMain";
            gd.raster.CullMode = D3D12_CULL_MODE_BACK;
            indirectShadowTessyMeshMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!indirectShadowTessyMeshMat_ || !indirectShadowTessyMeshMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY_MS mesh shader PSO FAILED (tessy.raster draws through the VS)");
                indirectShadowTessyMeshMat_.reset();
            }
            gd.defines.emplace_back("SHADOW_MASKED", "1");
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            indirectShadowTessyMeshMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!indirectShadowTessyMeshMaskedMat_ || !indirectShadowTessyMeshMaskedMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY_MS masked mesh shader PSO FAILED (tessy.raster draws through the VS)");
                indirectShadowTessyMeshMaskedMat_.reset();
            }
            gd.msEntry = nullptr;
        }

        // Tessy N4: the atlas twins -- the ATLAS PSOs' state (D16, LESS_EQUAL, the S6 bias, the S4 linear-depth twins),
        // drawn by a mesh shader. Only with a mesh shader tier: without them the atlas views stay classic.
        if (renderer->RhiDevice().SupportsMeshShaders())
        {
            gd.defines.clear();
            gd.defines.emplace_back("TESSY_ATLAS_MS", "1");
            gd.defines.emplace_back("SHADOW_DEPTH_BIAS", "1");
            gd.msEntry = "MSMain";
            gd.inputLayoutKey = "";
            gd.dsvFormat = DXGI_FORMAT_D16_UNORM;
            gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            gd.raster.CullMode = D3D12_CULL_MODE_BACK;
            tessyAtlasMeshMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (tessyAtlasMeshMat_ && tessyAtlasMeshMat_->GetPipelineState()) { mm->LinkLinearDepthVariant(renderer, *tessyAtlasMeshMat_); }
            else
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_ATLAS_MS mesh shader PSO FAILED (tessy.atlas off)");
                tessyAtlasMeshMat_.reset();
            }
            gd.defines.emplace_back("SHADOW_MASKED", "1");
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            tessyAtlasMeshMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (tessyAtlasMeshMaskedMat_ && tessyAtlasMeshMaskedMat_->GetPipelineState()) { mm->LinkLinearDepthVariant(renderer, *tessyAtlasMeshMaskedMat_); }
            else
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_ATLAS_MS masked mesh shader PSO FAILED (tessy.atlas off)");
                tessyAtlasMeshMaskedMat_.reset();
            }
            gd.msEntry = nullptr;
        }
    }
    const bool drawOk = indirectShadowMat_ && indirectShadowMat_->GetPipelineState();
    if (!drawOk)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "indirect shadow PSO creation FAILED (shader compile?)");
        indirectShadowMat_.reset();
    }
    return drawOk;
}

// R19.7: the scene's rebuild hands the per-group shadow mask in (were CollectStaticCasters_' / BuildGroupTables_'
// lines). C2: filled when a mesh is FIRST seen -- the first object using a (mesh, slot) defines the group's mask.
void IndirectShadowDraws::BeginGroupMasks()
{
    groupMaskCpu_.clear(); // per group: {albedo slot (~0 = opaque), asuint(cutoff)}
    groupMaskMd_.clear();  // A6: the masked groups' MaterialData, for the per-frame bindless refresh
    maskedGroupCount_ = 0;
    maskedAlbedoSrvs_.fill({});
    maskedAlbedoCount_ = 0;
}

bool IndirectShadowDraws::AddGroupMask(const MaterialData* md)
{
    bool overflow = false;
    DirectX::XMUINT2 gm{ 0xFFFFFFFFu, 0u };
    const MaterialData* maskMd = nullptr;
    if (md && md->alphaMask && md->hasAlbedo)
    {
        // A6: the bindless masked PSO reads the albedo by heap index, refreshed per
        // frame from maskMd (RefreshGroupMaskForFrame) -- no cap. The table PSO keeps
        // the 16-slot cap below.
        maskMd = md;
        ++maskedGroupCount_;
        const float cutoff = md->ShadowAlphaCutoff(); // a glass split's is raised: dithered glass texels
        std::memcpy(&gm.y, &cutoff, sizeof(gm.y));
        if (maskedAlbedoCount_ < kMaxMaskedGroups)
        {
            maskedAlbedoSrvs_[maskedAlbedoCount_] = md->albedo.GetSRVCPU();
            gm.x = maskedAlbedoCount_++;
        }
        else
        {
            overflow = true; // over the t3 table cap -> this group casts solid
        }
    }
    groupMaskCpu_.push_back(gm);
    groupMaskMd_.push_back(maskMd);
    return overflow;
}

void IndirectShadowDraws::FinishGroupMasks(Renderer* renderer, std::uint32_t numMeshGroups)
{
    // C2: per-group shadow-mask table (uint2; region 0, static like perGroup_). GI groups (and
    // any group past the static set) are opaque.
    groupMaskCpu_.resize(numMeshGroups, DirectX::XMUINT2{ 0xFFFFFFFFu, 0u });
    groupMaskMd_.resize(numMeshGroups, nullptr);
    hasMaskedGroups_ = maskedGroupCount_ > 0;
    groupMaskRegion_ = 0;
    if (render::EnsureFrameRing(renderer, groupMask_, std::max<size_t>(numMeshGroups, 1), sizeof(DirectX::XMUINT2), L"ShadowGpuData.GroupMask") &&
        numMeshGroups > 0)
    {
        std::memcpy(groupMask_.Region(0), groupMaskCpu_.data(), numMeshGroups * sizeof(DirectX::XMUINT2));
    }
}

void IndirectShadowDraws::Reset()
{
    ++drawTablesGeneration_;
    groupMaskCpu_.clear();         // A6: same contract as the SRV handles below (MaterialData-owned)
    groupMaskMd_.clear();
    maskedGroupCount_ = 0;
    groupMaskRegion_ = 0;
    maskedAlbedoSrvs_.fill({});    // C2: MaterialData-owned SRV handles dangle across a level unload
    maskedAlbedoCount_ = 0;
    hasMaskedGroups_ = false;
}

// S3.6 (was GpuScene::RefreshVirtualGroups' loop): every caster into its VIRTUAL group (real group * kMaxShadowLods
// + receiver LOD), this frame's.
void IndirectShadowDraws::CountVgCasters(const std::vector<std::uint32_t>& casterGroup,
                                         const std::vector<std::uint32_t>& casterLod, std::uint32_t casters,
                                         std::uint32_t meshGroups, std::uint32_t virtualGroups)
{
    vgCasterCount_.assign(virtualGroups, 0u);
    const std::uint32_t n = std::min<std::uint32_t>(casters,
        static_cast<std::uint32_t>(std::min(casterGroup.size(), casterLod.size())));
    for (std::uint32_t c = 0; c < n; ++c)
    {
        const std::uint32_t g = casterGroup[c];
        if (g >= meshGroups) { continue; }
        const std::uint32_t lod = casterLod[c] & render::kCasterLodMask;
        const std::uint32_t vg = g * render::kMaxShadowLods +
            (lod < render::kMaxShadowLods ? lod : render::kMaxShadowLods - 1u);
        ++vgCasterCount_[vg];
    }
}

bool IndirectShadowDraws::LocalCompactReady() const
{
    return localCompactMat_ && localCompactMat_->GetPipelineState();
}

// The atlas clusters' mesh shader -- the masked twin whenever masked shadows are on (the atlas views, the SDSM
// partitions, Tessy's sun draw).
Material* IndirectShadowDraws::TessyAtlasMeshMaterial() const
{
    return MaskedShadowsActive() ? tessyAtlasMeshMaskedMat_.get() : tessyAtlasMeshMat_.get();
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

// S15: SDSM draws with the LEGACY atlas PSOs -- its per-partition projection arrives as the b1
// root CBV like everyone else's, from a buffer the analyze pass wrote (SdsmShadows::ViewCbAddress).
// There is no SDSM permutation to be ready or not, so the gate is the plain indirect one.
bool IndirectShadowDraws::SdsmDrawReady(const GpuScene& scene) const
{
    return IndirectDrawReady(scene);
}

bool IndirectShadowDraws::IndirectDrawReady(const GpuScene& scene) const
{
    return indirectShadowMat_ && indirectShadowMat_->GetPipelineState() &&
           scene.CasterCount() > 0 && scene.MeshGroupCount() > 0 && !scene.GroupMeshes().empty() &&
           scene.Cull().IndirectArgs().Valid() && scene.Cull().VisibleList().Valid() && scene.Inputs().instances.Valid();
}

bool IndirectShadowDraws::RecordIndirectShadowDraws(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                                    std::uint32_t viewSlot, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                                    bool passB, bool staticRows, bool linearDepth)
{
    if (!renderer || !cl || !IndirectDrawReady(scene)) { return false; }
    // S7: the static rows exist only on a split frame, only for the compacted local views.
    if (staticRows && (passB || !localSplitFrame_ || !localCompactFrame_ || viewSlot < render::kShadowViewCascades ||
                       viewSlot - render::kShadowViewCascades >= localCompactViews_)) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    ID3D12CommandSignature* sig = renderer->RhiDevice().DrawIndexedCommandSignature();
    if (!sig) { return false; }
    // S5b: pass B's pair has cascade rows only, laid out exactly like the main pair's first rows.
    if (passB && (viewSlot >= render::CascadeHzb::kCascades || !scene.Cull().IndirectArgsB().Valid() || !scene.Cull().VisibleListB().Valid())) { return false; }
    const render::FrameUavRing& args = passB ? scene.Cull().IndirectArgsB() : scene.Cull().IndirectArgs();
    const render::FrameUavRing& list = passB ? scene.Cull().VisibleListB() : scene.Cull().VisibleList();

    // Bind the depth-only indirect PSO + root args: b1 = light viewProj, t0 = instance buffer
    // SRV for this frame's region. C2: with masked groups present, the masked PSO also reads
    // casterGroup (t1) + groupMask (t2) + the masked albedo table (t3..).
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    {
        // Once a frame for every view (draws_.drawTablesMutex_ says why).
        std::lock_guard<std::mutex> lock(drawTablesMutex_);
        const std::uint64_t frame = renderer->GetTotalFrameNumber();
        if (drawTablesFrame_ != frame || drawTablesStagedGeneration_ != drawTablesGeneration_)
        {
            drawTable3_ = {};
            if (MaskedShadowsActive())
            {
                drawTable0_ = renderer->StageSrvUavTable({ scene.InstanceReadSrv(f), scene.CasterGroupSrv(), GroupMaskSrv() }).gpu;
                // A6: the bindless masked PSO has no albedo table -- GroupMask.x is the heap index.
                if (!MaskedShadowsBindless()) { drawTable3_ = renderer->StageSrvUavTable(maskedAlbedoSrvs_, maskedAlbedoCount_).gpu; }
            }
            else
            {
                drawTable0_ = renderer->StageSrvUavTable({ scene.InstanceReadSrv(f) }).gpu; // unified copy (Step 2), else ring
            }
            drawTablesFrame_ = frame;
            drawTablesStagedGeneration_ = drawTablesGeneration_;
        }
        ctx.srvTable[0] = drawTable0_;
        if (drawTable3_.ptr != 0) { ctx.srvTable[3] = drawTable3_; }
    }
    Material* const mat = IndirectShadowMaterial();
    Material* const linear = linearDepth ? mat->LinearDepthVariant() : nullptr; // plan S4
    (linear ? linear : mat)->Bind(cl, ctx, false);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Slot 1 = this frame's visible-list region as a per-instance stream; each draw's
    // StartInstanceLocation (baked by the cull) offsets into it.
    const render::FrameUavRing& visible = staticRows ? scene.Cull().StaticVisibleList() : list; // S7: the static rows' own list
    D3D12_VERTEX_BUFFER_VIEW visVBV{};
    visVBV.BufferLocation = visible.buffer->GetGPUVirtualAddress() +
                            static_cast<UINT64>(f) * visible.regionBytes;
    visVBV.SizeInBytes = static_cast<UINT>(visible.regionBytes);
    visVBV.StrideInBytes = sizeof(std::uint32_t);
    cl->IASetVertexBuffers(1, 1, &visVBV);

    // Local-light plan S6a: an atlas local view whose rows were compacted this frame (PrepareCullPass decided it on
    // the main thread) is ONE ExecuteIndirect over its non-empty records, the mega VB/IB bound once -- not a bind and
    // a draw per mesh group that had a caster anywhere in the scene.
    if (!passB && localCompactFrame_ && viewSlot >= render::kShadowViewCascades &&
        viewSlot - render::kShadowViewCascades < localCompactViews_)
    {
        D3D12_VERTEX_BUFFER_VIEW vbv{};
        vbv.BufferLocation = scene.MegaVertexBuffer()->GetGPUVirtualAddress();
        vbv.SizeInBytes = scene.MegaVertexBytes();
        vbv.StrideInBytes = scene.MegaStride();
        cl->IASetVertexBuffers(0, 1, &vbv);
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = scene.MegaIndexBuffer()->GetGPUVirtualAddress();
        ibv.SizeInBytes = scene.MegaIndexBytes();
        ibv.Format = scene.MegaIndexFormat();
        cl->IASetIndexBuffer(&ibv);
        const std::uint32_t local = viewSlot - render::kShadowViewCascades;
        const render::FrameUavRing& cargs = staticRows ? scene.Cull().LocalStaticArgs() : scene.Cull().LocalArgs();     // S7
        const render::FrameUavRing& ccounts = staticRows ? scene.Cull().LocalStaticCounts() : scene.Cull().LocalCounts();
        renderer->ExecuteIndirect(cl, sig, scene.VirtualGroupCount(), cargs.buffer.Get(),
            static_cast<UINT64>(f) * cargs.regionBytes +
                static_cast<UINT64>(local) * scene.VirtualGroupCount() * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS),
            ccounts.buffer.Get(),
            static_cast<UINT64>(f) * ccounts.regionBytes + static_cast<UINT64>(local) * sizeof(std::uint32_t));
        // Tessy N4: the records tessy_atlas_cull_cs took out of these rows, as this view's surviving meshlets -- one
        // DispatchMesh, the same target, the view's own PerView; b0 names the view's run (row set x view).
        if (tessyAtlasFrame_)
        {
            Material* const tm = MaskedShadowsActive() ? tessyAtlasMeshMaskedMat_.get() : tessyAtlasMeshMat_.get();
            Material* const tml = (tm && linearDepth) ? tm->LinearDepthVariant() : nullptr;
            ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
            if (tm && meshSig && (!linearDepth || tml))
            {
                const D3D12_GPU_DESCRIPTOR_HANDLE table = scene.Atlas().TessyAtlasDrawTable(scene, renderer, f);
                auto tctxHandle = renderer->GetRenderContextPool()->Acquire();
                RenderContext& tctx = tctxHandle.ref();
                tctx.cbv[1] = viewCB;
                tctx.srvTable[0] = table;
                const std::uint32_t row = (staticRows ? render::kShadowViewCeiling : 0u) + local;
                // The mesh shader's triangle cull on the view's viewport (the face / spot rectangle, UpdateViewFrustums).
                const float texels = scene.Cull().ViewRectTexels(viewSlot);
                std::uint32_t texelBits;
                std::memcpy(&texelBits, &texels, sizeof(texelBits));
                tctx.constants[0] = { row, texels > 0.0f ? (tessy::g_vsmMsCull & 1u) : 0u, texelBits, texelBits };
                (tml ? tml : tm)->Bind(cl, tctx, false);
                renderer->ExecuteIndirect(cl, meshSig, 1, scene.Atlas().ArgsBuffer(),
                    static_cast<UINT64>(f) * TessyAtlas::kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
            }
        }
        return true;
    }

    const UINT64 argRegionBase = static_cast<UINT64>(f) * args.regionBytes;
    const Mesh* boundMesh = nullptr; // B3: a mesh's submesh groups are contiguous — bind once
    UINT boundLod = 0xFFFFFFFFu;
    // S3.6: one draw per (view, VIRTUAL group) = (mesh group, receiver LOD). Buckets nobody landed
    // in this frame are skipped on the CPU, so the kMaxShadowLods-fold of the group axis does NOT
    // become a kMaxShadowLods-fold of ExecuteIndirect calls — only groups whose instances actually
    // straddle two LODs cost a second draw.
    for (std::uint32_t vg = 0; vg < scene.VirtualGroupCount(); ++vg)
    {
        if (vg < vgCasterCount_.size() && vgCasterCount_[vg] == 0u) { continue; }
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        const Mesh* mesh = (g < scene.GroupMeshes().size()) ? scene.GroupMeshes()[g] : nullptr;
        if (!mesh) { continue; }
        ID3D12Resource* vb = mesh->GetVertexBufferResource();
        // The bucket's own LOD IS the receiver's LOD (UE's rule). GI groups have only LOD0 geometry
        // registered, so they stay there. No per-view term: viewLod_ is 0 for cascades by S3.6, and
        // the ranges the cull-clear seeded come from the same (group, lod) row, so IB and index
        // range can never disagree -- which is exactly how they used to.
        const UINT groupLod = (g < scene.StaticGroupCount()) ? mesh->ClampExplicitLod(vgLod) : 0u;
        ID3D12Resource* ib = mesh->GetLodIndexBufferResource(groupLod);
        if (!vb || !ib) { continue; }

        if (mesh != boundMesh || groupLod != boundLod)
        {
            D3D12_VERTEX_BUFFER_VIEW vbv{};
            vbv.BufferLocation = vb->GetGPUVirtualAddress();
            vbv.SizeInBytes = static_cast<UINT>(vb->GetDesc().Width);
            vbv.StrideInBytes = mesh->GetVertexStride();
            cl->IASetVertexBuffers(0, 1, &vbv);

            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = ib->GetGPUVirtualAddress();
            ibv.SizeInBytes = static_cast<UINT>(ib->GetDesc().Width);
            ibv.Format = mesh->GetIndexFormat();
            cl->IASetIndexBuffer(&ibv);
            boundMesh = mesh;
            boundLod = groupLod;
        }

        // One indirect draw per (view, mesh-group). InstanceCount (from the cull) may be 0 -> a
        // free no-op, so empty groups cost nothing beyond the binding. B3: the args carry the
        // group's submesh StartIndexLocation (seeded by the cull-clear from PerGroup).
        const UINT64 argOffset = argRegionBase +
            static_cast<UINT64>(viewSlot * scene.VirtualGroupCount() + vg) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        renderer->ExecuteIndirect(cl, sig, 1, args.buffer.Get(), argOffset, nullptr, 0);
    }
    return true;
}
