// CameraIndirectGBuffer: the camera's indirect G-buffer -- its HZB inputs, the merged command order and the frame's
// commands, the expand kernel, the Tessy twins' materials and tables. (Architecture plan R8.3 split them out of
// ShadowGpuData's definition into ShadowGpuData_Camera.cpp; R19.3 made the camera's G-buffer a type of its own.)
#include "rendering/shadows/CameraIndirectGBuffer.h"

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

void CameraIndirectGBuffer::SetCameraHzb(const CameraHzbParams& params, ID3D12Resource* prevHzb, D3D12_CPU_DESCRIPTOR_HANDLE prevHzbSrv,
                                         ID3D12Resource* curHzb, D3D12_CPU_DESCRIPTOR_HANDLE curHzbSrv)
{
    camHzbParams_ = params;
    camHzbPrev_ = prevHzb;
    camHzbPrevSrv_ = prevHzbSrv;
    camHzbCur_ = curHzb;
    camHzbCurSrv_ = curHzbSrv;
}

// Tessy N5: each merged run's mesh shader twin -- the run's own desc (RTs, ALPHA_TEST, cull mode, shading model, the
// layouts, EDITOR_OBJECT_ID) with TESSY_GBUFFER_MS. A table PSO's run has none, and neither has a run whose build failed:
// their groups keep the classic draw (VgRun = ~0 sends the kernel past them).
void CameraIndirectGBuffer::EnsureTessyMaterials(Renderer* renderer, std::uint32_t numVirtualGroups)
{
    if (!tessyGbufMatsDirty_ || !renderer || !renderer->GetMaterialManager()) { return; }
    tessyGbufMatsDirty_ = false;
    tessyGbufMats_.assign(cmdRuns_.size(), nullptr);
    tessyGbufTwins_ = 0;
    tessyVgRunCpu_.assign(numVirtualGroups, ~0u);
    // The runs' command order for the kernel (t13): {first, count} per run, then cmdOrder_.
    const std::uint32_t runCount = static_cast<std::uint32_t>(cmdRuns_.size());
    tessyRunCmdsCpu_.assign(2u * runCount, 0u);
    for (std::uint32_t r = 0; r < runCount; ++r)
    {
        tessyRunCmdsCpu_[2u * r] = 2u * runCount + cmdRuns_[r].first;
        tessyRunCmdsCpu_[2u * r + 1u] = cmdRuns_[r].count;
    }
    tessyRunCmdsCpu_.insert(tessyRunCmdsCpu_.end(), cmdOrder_.begin(), cmdOrder_.end());
    if (cmdRuns_.empty() || !renderer->RhiDevice().SupportsMeshShaders()) { return; }
    auto* mm = renderer->GetMaterialManager();
    for (std::size_t r = 0; r < cmdRuns_.size(); ++r)
    {
        const GBufferCmdRun& run = cmdRuns_[r];
        if (!run.mat || !run.md || !run.mat->IsBindless()) { continue; }
        Material::GraphicsDesc gd = run.mat->GetCachedGraphicsDesc();
        gd.msEntry = "MSMain";
        gd.inputLayoutKey = "";
        gd.defines.emplace_back("TESSY_GBUFFER_MS", "1");
        auto m = mm->GetOrCreateGraphics(renderer, gd);
        if (!m || !m->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_GBUFFER_MS mesh shader PSO of G-buffer run {} FAILED (its groups stay classic)", r);
            continue;
        }
        tessyGbufMats_[r] = std::move(m);
        ++tessyGbufTwins_;
        for (std::uint32_t k = run.first; k < run.first + run.count && k < cmdOrder_.size(); ++k)
        {
            if (cmdOrder_[k] < tessyVgRunCpu_.size()) { tessyVgRunCpu_[cmdOrder_[k]] = static_cast<std::uint32_t>(r); }
        }
    }
    LOG_INFO(logging::LogCategory::RenderShadow, "tessy.gbuffer: mesh shader twins for {} of {} G-buffer PSO runs",
             tessyGbufTwins_, cmdRuns_.size());
}

// This frame's VgRun (the kernel's t5 on every row set -- a volatile table has no holes) and, with twins, every mesh
// group's SurfaceParams (the twins' t13). The rings grow only after a Rebuild (GPU idle).
bool CameraIndirectGBuffer::FillTessyForFrame(Renderer* renderer, std::uint32_t numVirtualGroups, std::uint32_t numStaticGroups,
                                              const std::vector<GroupGbuf>& groupGbuf)
{
    const UINT f = renderer ? renderer->GetCurrentFrameIndex() : render::kFrameCount;
    if (f >= render::kFrameCount || numVirtualGroups == 0) { return false; }
    if (tessyVgRunCpu_.size() != numVirtualGroups) { tessyVgRunCpu_.assign(numVirtualGroups, ~0u); }
    if (!render::EnsureFrameRing(renderer, tessyVgRun_, numVirtualGroups, sizeof(std::uint32_t), L"Tessy.VgRun")) { return false; }
    std::memcpy(tessyVgRun_.Region(f), tessyVgRunCpu_.data(), tessyVgRunCpu_.size() * sizeof(std::uint32_t));
    if (!tessyRunCmdsCpu_.empty())
    {
        if (!render::EnsureFrameRing(renderer, tessyRunCmds_, tessyRunCmdsCpu_.size(), sizeof(std::uint32_t), L"Tessy.RunCmds")) { return false; }
        std::memcpy(tessyRunCmds_.Region(f), tessyRunCmdsCpu_.data(), tessyRunCmdsCpu_.size() * sizeof(std::uint32_t));
    }
    if (tessyGbufTwins_ == 0) { return true; }
    const std::size_t groups = std::max<std::size_t>(std::min<std::size_t>(numStaticGroups, groupGbuf.size()), 1u);
    if (!render::EnsureFrameRing(renderer, tessyGroupSurface_, groups, sizeof(render::MaterialSurfaceParamsGpu), L"Tessy.GroupSurface"))
    {
        return false;
    }
    auto* dst = reinterpret_cast<render::MaterialSurfaceParamsGpu*>(tessyGroupSurface_.Region(f));
    for (std::size_t g = 0; g < groups; ++g)
    {
        if (g < groupGbuf.size() && groupGbuf[g].md) { groupGbuf[g].md->FillGBufferSurfaceParams(dst[g]); }
        else { dst[g] = render::MaterialSurfaceParamsGpu{}; }
    }
    return true;
}

void CameraIndirectGBuffer::BuildCommandOrder(std::uint32_t numVirtualGroups, std::uint32_t numStaticGroups,
                                              const std::vector<GroupGbuf>& groupGbuf, const std::vector<const Mesh*>& groupMesh)
{
    tessyGbufMatsDirty_ = true; // Tessy N5: the runs' mesh shader twins follow the runs (next PrepareCullPass)
    cmdOrder_.clear();
    cmdGeom_.clear();
    cmdRuns_.clear();
    struct Entry { Material* mat; const Mesh* mesh; std::uint32_t lod; std::uint32_t vg; };
    std::vector<Entry> entries;
    entries.reserve(numVirtualGroups);
    for (std::uint32_t g = 0; g < numStaticGroups && g < groupGbuf.size() && g < groupMesh.size(); ++g)
    {
        const GroupGbuf& gg = groupGbuf[g];
        const Mesh* mesh = groupMesh[g];
        // A textureless material merges like any other since 2026-10-23: its slots are the heap's
        // null texture and the sampler is staged regardless (MaterialData::StageGBufferBindings).
        if (!gg.mat || !gg.md || !mesh || !mesh->GetVertexBufferResource()) { continue; }
        for (std::uint32_t lod = 0; lod < render::kMaxShadowLods; ++lod)
        {
            if (!mesh->GetLodIndexBufferResource(mesh->ClampExplicitLod(lod))) { continue; }
            entries.push_back(Entry{ gg.mat, mesh, lod, g * render::kMaxShadowLods + lod });
        }
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b)
    {
        if (a.mat != b.mat) { return a.mat < b.mat; }
        if (a.mesh != b.mesh) { return a.mesh < b.mesh; }
        return a.lod < b.lod;
    });
    for (const Entry& e : entries)
    {
        if (cmdRuns_.empty() || cmdRuns_.back().mat != e.mat)
        {
            GBufferCmdRun run;
            run.mat = e.mat;
            run.md = groupGbuf[e.vg / render::kMaxShadowLods].md;
            run.first = static_cast<std::uint32_t>(cmdOrder_.size());
            run.count = 0;
            cmdRuns_.push_back(run);
        }
        ++cmdRuns_.back().count;
        cmdOrder_.push_back(e.vg);
        // The geometry views are immutable after load: written once here, copied per frame.
        ID3D12Resource* vb = e.mesh->GetVertexBufferResource();
        ID3D12Resource* ib = e.mesh->GetLodIndexBufferResource(e.mesh->ClampExplicitLod(e.lod));
        const D3D12_GPU_VIRTUAL_ADDRESS vbVA = vb->GetGPUVirtualAddress();
        const D3D12_GPU_VIRTUAL_ADDRESS ibVA = ib->GetGPUVirtualAddress();
        cmdGeom_.push_back(DirectX::XMUINT4(static_cast<std::uint32_t>(vbVA & 0xFFFFFFFFull), static_cast<std::uint32_t>(vbVA >> 32),
                                            static_cast<std::uint32_t>(vb->GetDesc().Width), e.mesh->GetVertexStride()));
        cmdGeom_.push_back(DirectX::XMUINT4(static_cast<std::uint32_t>(ibVA & 0xFFFFFFFFull), static_cast<std::uint32_t>(ibVA >> 32),
                                            static_cast<std::uint32_t>(ib->GetDesc().Width), static_cast<std::uint32_t>(e.mesh->GetIndexFormat())));
    }
    LOG_INFO(logging::LogCategory::RenderShadow, "[gbuffer.indirect] merged command order: {} commands in {} PSO runs over {} static groups",
             cmdOrder_.size(), cmdRuns_.size(), numStaticGroups);
}

bool CameraIndirectGBuffer::FillCommandsForFrame(Renderer* renderer, const std::vector<GroupGbuf>& groupGbuf)
{
    cmdFrameReady_ = false;
    cmdCountFrame_ = 0;
    // UNDER GBV, NO MERGED COMMANDS: they change the VB, the IB and two root arguments per draw inside one
    // ExecuteIndirect, which GPU-based validation cannot follow -- it says so with D3D12 id=1044 on 'GBuffer.Indirect'
    // and from then on calls its own state tracking imprecise for the rest of the frame. The per-group path below in
    // RecordIndirectGBufferDraws draws the same groups with the same PSOs and a DRAW_INDEXED-only signature, every
    // binding set on the CPU where GBV sees it. So a GBV run validates these shaders exactly instead of half-blind.
    if (rhi::Device::GbvEnabled())
    {
        LOG_INFO_ONCE(logging::LogCategory::RenderShadow,
                      "[gbuffer.indirect] GBV on: one ExecuteIndirect per group (merged bindless commands change VB/IB/root "
                      "bindings per draw, which GBV cannot track -- D3D12 id=1044)");
        return false;
    }
    if (!renderer || !render::g_rasterBindless || !gbufferIndirectFrame_ || cmdOrder_.empty() ||
        !gbufferCmdExpandMat_ || !gbufferCmdExpandMat_->GetPipelineState() ||
        !cmdStatic_.Valid() || !camCmds_.Valid())
    {
        return false;
    }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    const std::size_t n = cmdOrder_.size();
    if (cmdGeom_.size() != n * 2 || cmdStatic_.capacity < n * 3 || camCmds_.regionBytes < n * Renderer::kBindlessIndirectCommandBytes) { return false; }
    auto* dst = reinterpret_cast<DirectX::XMUINT4*>(cmdStatic_.Region(f));
    if (!dst) { return false; }
    for (std::size_t k = 0; k < n; ++k)
    {
        const std::uint32_t vg = cmdOrder_[k];
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        RenderContext ctx{};
        groupGbuf[g].md->StageGBufferSurfaceParams(renderer, ctx, 2); // per material per frame (cached), carries the texture indices
        dst[k * 3 + 0] = cmdGeom_[k * 2 + 0];
        dst[k * 3 + 1] = cmdGeom_[k * 2 + 1];
        dst[k * 3 + 2] = DirectX::XMUINT4(static_cast<std::uint32_t>(ctx.cbv[2] & 0xFFFFFFFFull),
                                          static_cast<std::uint32_t>(ctx.cbv[2] >> 32), vgLod, vg);
    }
    cmdCountFrame_ = static_cast<std::uint32_t>(n);
    cmdFrameReady_ = true;
    return true;
}

void CameraIndirectGBuffer::RecordStats(bool passB, std::uint32_t mergedCalls, std::uint32_t mergedCmds,
                                       std::uint32_t perGroupDraws) const
{
    // Two call sites on purpose: the throttle is per site, and the two passes record on different lists.
    if (passB)
    {
        LOG_INFO_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                           "[gbuffer.indirect] pass B: {} ExecuteIndirect ({} merged runs over {} commands + {} per-group), raster.bindless {}",
                           mergedCalls + perGroupDraws, mergedCalls, mergedCmds, perGroupDraws, render::g_rasterBindless ? 1 : 0);
    }
    else
    {
        LOG_INFO_THROTTLED(std::chrono::seconds(5), logging::LogCategory::RenderShadow,
                           "[gbuffer.indirect] pass A: {} ExecuteIndirect ({} merged runs over {} commands + {} per-group), raster.bindless {}",
                           mergedCalls + perGroupDraws, mergedCalls, mergedCmds, perGroupDraws, render::g_rasterBindless ? 1 : 0);
    }
}

void CameraIndirectGBuffer::RecordCommandExpand(Renderer* renderer, ID3D12GraphicsCommandList* cl, bool passB,
                                                const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav)
{
    if (!renderer || !cl || !cmdFrameReady_ || cmdCountFrame_ == 0 || !gbufferCmdExpandMat_) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    const UavRing& cmds = passB ? camCmdsB_ : camCmds_;
    if (!cmds.Valid()) { return; }
    const std::size_t argSet = passB ? 10u : 7u;  // the pass's camera args (RAW UAV)
    const std::size_t cmdSet = passB ? 13u : 12u; // the pass's commands (RAW UAV)
    struct ExpandCB { std::uint32_t count; std::uint32_t pad[3]; };
    const std::uint32_t count = cmdCountFrame_;
    RecordComputeDispatch(renderer, cl, gbufferCmdExpandMat_.get(), static_cast<UINT>(sizeof(ExpandCB)),
        [count](std::uint8_t* dst) { const ExpandCB c{ count, { 0u, 0u, 0u } }; std::memcpy(dst, &c, sizeof(c)); },
        { cmdStatic_.Srv(f) },
        { cullUav[argSet * render::kFrameCount + f], cullUav[cmdSet * render::kFrameCount + f] },
        D3D12_GPU_DESCRIPTOR_HANDLE{},
        count, 1,
        cmds.buffer.Get());
}
