// CameraIndirectGBuffer: the camera's indirect G-buffer -- its HZB inputs, the merged command order and the frame's
// commands, the expand kernel, the Tessy twins' materials and tables. (Architecture plan R8.3 split them out of
// ShadowGpuData's definition into ShadowGpuData_Camera.cpp; R19.3 made the camera's G-buffer a type of its own.)
#include "rendering/shadows/CameraIndirectGBuffer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>
#include <vector>
#include "core/logging/Log.h"
#include "materials/Material.h"          // Material, MaterialManager
#include "materials/MaterialData.h"
#include "rendering/core/ComputeDispatch.h"   // RecordComputeDispatch
#include "rendering/core/RasterSettings.h"    // render::g_rasterBindless
#include "rendering/core/Renderer.h"
#include "rendering/meshes/LodSelect.h"       // render::kMaxShadowLods
#include "rendering/meshes/Mesh.h"
#include "rendering/renderables/InstanceTypes.h" // render::MaterialSurfaceParamsGpu
#include "rhi/Device.h"                       // rhi::Device::GbvEnabled
#include "rhi/RenderContext.h"
#include "rendering/shadows/GpuScene.h" // R19.7: the scene the moved binders read
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include "core/task/TaskSystem.h"
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include "core/math/Frustum.h"
#include "rendering/core/GpuIdlePoint.h" // R8.1: UpdateForFrame's rebuild waits through the frame's one idle point
#include "rendering/core/RenderGraph.h" // PrepareCullPass takes a RenderGraphPassContext&
#include "rhi/CommandListBindState.h" // A6: the merged draws bypass the bind cache
#include "rhi/GpuAlloc.h"
#include "rhi/DeferredRelease.h"      // R16.9: an outgrown ring, the old mega buffers
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kNumCascades / kNumClipmapLevels (view tiers)
#include "rendering/lighting/LightManager.h"
#include "rendering/renderables/GBufferRenderable.h" // C2: per-slot MaterialData accessor
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/IInstanceable.h"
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

CameraIndirectGBuffer::CamCullPostDecisions CameraIndirectGBuffer::PrepareCamCullPostPass(GpuScene& scene,
                                                                                          RenderGraphPassContext& ctx)
{
    CamCullPostDecisions dec{};
    if (!camHzbThisFrame_ || !camCullPostMat_ || !camHzbCur_) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    // Where the main cull left them (declared again so the point is complete on its own), plus
    // this frame's pyramid, rebuilt by Main_HzbA from pass A's depth.
    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camDeferred_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(scene.cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camHzbCur_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // A6: pass B's merged commands -- the decision RecordCamCullPost (scene, expand) and the G-buffer B
    // pass (draws) both read.
    cmdMerge_[1] = cmdFrameReady_ && camCmdsB_.Valid();
    if (cmdMerge_[1]) { ctx.Use(camCmdsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    // Tessy N5: the camera clusters' retest writes pass B's records, rows and claims into the cluster buffers (read by
    // Main_GBufferB after the consume); the deferred list rests readable since Main_ShadowCull's consume.
    dec.tessy = tessyCamHzbFrame_;
    if (dec.tessy)
    {
        scene.Atlas().UseForCull(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // the deferred list: read here
    }

    // Pass B consumes the pair exactly as pass A's; the counters go out to the readout and back
    // to their resting state. The cascade post cull owns the same readback ring on frames it
    // runs; the two never run in one frame with different stamps because both copy the whole
    // 48 bytes of the same frame -- the later copy simply wins with identical content for the
    // cascade slots and this pass's for the camera slots.
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (cmdMerge_[1]) { ctx.Use(camCmdsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); } // A6
    if (dec.tessy) // N5: as Main_ShadowCull's consume leaves them (every cluster draw after reads them so)
    {
        scene.Atlas().UseForDraws(ctx, /*camDeferred=*/false);
    }
    scene.EnsureHzbStatsReadback(ctx.renderer);
    dec.stats = scene.cull_.hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(scene.cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        scene.cull_.hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(scene.cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void CameraIndirectGBuffer::RecordCamCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                              const CamCullPostDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = scene.cull_.cullCastersThisFrame_;
    const std::uint32_t numGroups = scene.numVirtualGroups_;

    renderer->EmitPoint(cl, dec.base);
    if (numCasters > 0 && numGroups > 0)
    {
        struct CullCB { std::uint32_t numCasters, numViews, numGroups, camView; };
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CullCB)), render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu)
        {
            const CullCB c{ numCasters, 1u, numGroups, render::MaxShadowViews() }; // S9e: the camera slot follows the views
            std::memcpy(cb0.cpu, &c, sizeof(c));
            std::memcpy(cb1.cpu, &camHzbParams_, sizeof(camHzbParams_));

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ scene.BoundsReadSrv(f), scene.casterGroup_.Srv(0), perGroupVgCam_.Srv(f), scene.CasterLodSrv(f),
                                                          scene.casterFade_.Srv(f), camHzbCurSrv_ }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ scene.cull_.cullUav_[10 * render::kFrameCount + f], scene.cull_.cullUav_[11 * render::kFrameCount + f],
                                                          scene.cull_.cullUav_[9 * render::kFrameCount + f], scene.cull_.cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            camCullPostMat_->Bind(cl, rc);
            // numthreads(8, 8, 1), x walks the deferred list: at most one entry per caster, and the
            // shader reads the list's length from the counters.
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, camArgsB_.buffer.Get());
            if (cmdMerge_[1]) { scene.RecordGBufferCommandExpand(renderer, cl, /*passB=*/true); } // A6: pass B's merged commands
        }
    }
    // Tessy N5: the clusters pass A deferred, against this frame's pyramid -> each run's pass-B row (after pass A's).
    if (dec.tessy && tessyGbufRows_ > 0u && f < render::kFrameCount)
    {
        GPU_SCOPE(cl, ProfilerScopes::kTessyCameraPost);
        struct CameraPostCB
        {
            std::uint32_t numRuns, rowFirst, recordBase, recordCap;
            float wind0[4], wind1[4];
            std::uint32_t windPad, deferCap, pad[2];
        };
        CameraPostCB c{};
        c.numRuns = tessyGbufRows_;
        c.rowFirst = GpuScene::kTessyCameraRowSet * render::kShadowViewCeiling + tessyGbufRows_ * tessyCamSplit_; // after pass A's slices
        c.recordBase = GpuScene::kTessyCameraRowSet * GpuScene::kTessyAtlasRowSetCap;
        c.recordCap = GpuScene::kTessyAtlasRowSetCap;
        for (int i = 0; i < 4; ++i) { c.wind0[i] = dec.tessyWind0[i]; c.wind1[i] = dec.tessyWind1[i]; }
        c.windPad = std::min(tessy::g_vsmWindPad, 2u);
        c.deferCap = GpuScene::kTessyCamDeferCap;
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(c)), render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu)
        {
            std::memcpy(cb0.cpu, &c, sizeof(c));
            std::memcpy(cb1.cpu, &camHzbParams_, sizeof(camHzbParams_));
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ scene.InstanceReadSrv(f), scene.TessyClusterSrv(), tessyVgRun_.Srv(f), camHzbCurSrv_,
                                                          scene.Atlas().Descriptor(f, 7u) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ scene.Atlas().Descriptor(f, 0u), scene.Atlas().Descriptor(f, 1u),
                                                          scene.Atlas().Descriptor(f, 2u), scene.Atlas().Descriptor(f, 3u) }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            tessyCameraPostMat_->Bind(cl, rc);
            cl->Dispatch(tessyGbufRows_, 1, 1); // one group a run
        }
    }
    renderer->EmitPoint(cl, dec.consume);
    if (dec.stats)
    {
        cl->CopyBufferRegion(scene.cull_.hzbStatsReadback_.Get(), static_cast<UINT64>(f) * GpuScene::kHzbStatsBytes,
                             scene.cull_.deferredCount_.buffer.Get(), static_cast<UINT64>(f) * scene.cull_.deferredCount_.regionBytes, GpuScene::kHzbStatsBytes);
    }
    renderer->EmitPoint(cl, dec.restore);
}

bool CameraIndirectGBuffer::GBufferIndirectReady(const GpuScene& scene) const
{
    return scene.eligibleCasterCount_ > 0 && camArgs_.Valid() && camVisibleList_.Valid() &&
           scene.cull_.cullMat_ && scene.cull_.cullClearMat_ && scene.numVirtualGroups_ > 0 && scene.Draws().IndirectDrawReady(scene);
}

bool CameraIndirectGBuffer::RecordIndirectGBufferDraws(GpuScene& scene, Renderer* renderer,
                                                       ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                                       bool wireframe, std::uint32_t vgBegin, std::uint32_t vgEnd,
                                                       bool passB)
{
    if (!renderer || !cl || !gbufferIndirectFrame_ || !camArgs_.Valid() || !camVisibleList_.Valid()) { return false; }
    if (scene.numVirtualGroups_ == 0 || camListCount_ == 0) { return false; }
    // S5: pass B draws the post cull's pair -- the same virtual groups, the same materials, only
    // the args + the instance stream differ. Mostly empty draws on a settled frame (measured; the
    // per-group ExecuteIndirect with InstanceCount 0 is the accepted cost of one list).
    if (passB && (!camHzbThisFrame_ || !camArgsB_.Valid() || !camVisibleListB_.Valid())) { return false; }
    const UavRing& args = passB ? camArgsB_ : camArgs_;
    const UavRing& list = passB ? camVisibleListB_ : camVisibleList_;
    vgEnd = std::min(vgEnd, scene.numVirtualGroups_);
    if (vgBegin >= vgEnd) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    ID3D12CommandSignature* sig = renderer->RhiDevice().DrawIndexedCommandSignature();
    if (!sig) { return false; }

    // b0 per LOD value: the virtual group's LOD is the only per-draw constant, and there are four
    // of them -- four allocations for the whole pass, not one per draw.
    struct IndirectDrawCB { std::uint32_t groupLod; std::uint32_t pad[3]; };
    D3D12_GPU_VIRTUAL_ADDRESS lodCb[render::kMaxShadowLods] = {};
    for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
    {
        auto cb = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(IndirectDrawCB)), render::kConstantBufferAlignment);
        if (!cb.cpu) { return false; }
        const IndirectDrawCB c{ L, { 0u, 0u, 0u } };
        std::memcpy(cb.cpu, &c, sizeof(c));
        lodCb[L] = cb.gpu;
    }
    // t4..t6 for every draw: the records (the unified copy the shadow VS reads too), the fades,
    // the camera LODs (t3 is the material's emissive map, Part E). Staged once.
    const D3D12_GPU_DESCRIPTOR_HANDLE tail = renderer->StageSrvUavTable({ scene.InstanceReadSrv(f), scene.casterFade_.Srv(f), scene.CasterLodSrv(f) }).gpu;

    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // Slot 1 = the camera visible list as a per-instance stream; each draw's StartInstanceLocation
    // (seeded by the cull-clear from the camera bases) offsets into it.
    D3D12_VERTEX_BUFFER_VIEW visVBV{};
    visVBV.BufferLocation = list.buffer->GetGPUVirtualAddress() + static_cast<UINT64>(f) * list.regionBytes;
    visVBV.SizeInBytes = static_cast<UINT>(list.regionBytes);
    visVBV.StrideInBytes = sizeof(std::uint32_t);
    cl->IASetVertexBuffers(1, 1, &visVBV);

    const UINT64 argRegionBase = static_cast<UINT64>(f) * args.regionBytes;
    const Mesh* boundMesh = nullptr;
    UINT boundLod = 0xFFFFFFFFu;
    bool drew = false;

    // A6, the merged path: every run whose PSO is the bindless permutation draws with ONE
    // ExecuteIndirect from the commands the expand kernel wrote this frame; the loop below then
    // only handles what is left (table PSOs, runs without a command signature). Only a full range
    // merges -- the fan-out shape of the callers is a whole pass on one list.
    const UavRing& cmds = passB ? camCmdsB_ : camCmds_;
    const bool merged = cmdFrameReady_ && cmdMerge_[passB ? 1u : 0u] && cmds.Valid() && !cmdRuns_.empty() &&
                        vgBegin == 0u && vgEnd >= scene.numVirtualGroups_ && cmdOrder_.size() == cmdCountFrame_;
    // Per virtual group: 1 = a merged run drew it. Per THREAD and kept for its capacity (two passes can record at
    // once; as a local it was an allocation per pass per frame).
    thread_local std::vector<std::uint8_t> mergedVg;
    mergedVg.clear();
    std::uint32_t mergedCalls = 0, mergedCmds = 0, perGroupDraws = 0;
    if (merged)
    {
        mergedVg.assign(scene.numVirtualGroups_, 0u);
        const UINT64 cmdRegionBase = static_cast<UINT64>(f) * cmds.regionBytes;
        for (std::uint32_t r = 0; r < cmdRuns_.size(); ++r)
        {
            const GBufferCmdRun& run = cmdRuns_[r];
            if (!run.mat || !run.md || run.count == 0 || !run.mat->IsBindless()) { continue; }
            ID3D12CommandSignature* runSig = renderer->GetBindlessIndirectCommandSignature(run.mat);
            if (!runSig) { continue; }
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& ctx = h.ref();
            ctx.cbv[1] = viewCB;
            run.md->StageGBufferBindings(renderer, ctx, 0, 0, /*bindless=*/true); // the sampler; textures by index
            ctx.srvTable[4] = tail;
            if (!run.mat->Bind(cl, ctx, wireframe)) { continue; }
            // Tessy N5: a run the camera's clusters took whole has only empty commands left -- the kernel's count skips
            // them (0) or keeps them all (the run's exact count: ~0 drew nothing, tessy_atlas_cull_cs.hlsl says why); 824
            // empty commands cost the grove 0.045 ms.
            const bool tessyCount = !passB && tessyGbufFrame_ && r < tessyGbufRows_ && r < tessyGbufMats_.size() && tessyGbufMats_[r];
            renderer->ExecuteIndirect(cl, runSig, run.count, cmds.buffer.Get(),
                                      cmdRegionBase + static_cast<UINT64>(run.first) * Renderer::kBindlessIndirectCommandBytes,
                                      tessyCount ? scene.Atlas().ArgsBuffer() : nullptr,
                                      tessyCount ? static_cast<UINT64>(f) * GpuScene::kTessyAtlasArgsRegionBytes + GpuScene::kTessyCamClassicCountOffset + r * 4u : 0u);
            for (std::uint32_t k = run.first; k < run.first + run.count && k < cmdOrder_.size(); ++k)
            {
                if (cmdOrder_[k] < mergedVg.size()) { mergedVg[cmdOrder_[k]] = 1u; }
            }
            ++mergedCalls;
            mergedCmds += run.count;
            drew = true;
        }
        // The commands set root arguments and IA views behind the bind cache's back: the per-group
        // draws below start from a clean slate.
        render::g_clBindState.Reset();
    }
    for (std::uint32_t vg = vgBegin; vg < vgEnd; ++vg)
    {
        if (vg >= vgCamCount_.size() || vgCamCount_[vg] == 0u) { continue; }
        if (merged && vg < mergedVg.size() && mergedVg[vg]) { continue; } // A6: drawn by a merged run
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        if (g >= scene.numStaticGroups_ || g >= scene.groupGbuf_.size()) { continue; } // GI groups draw their own way
        const GroupGbuf& gg = scene.groupGbuf_[g];
        const Mesh* mesh = (g < scene.groupMesh_.size()) ? scene.groupMesh_[g] : nullptr;
        if (!gg.mat || !mesh) { continue; }
        ID3D12Resource* vb = mesh->GetVertexBufferResource();
        const UINT groupLod = mesh->ClampExplicitLod(vgLod);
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

        // The group's material exactly as the CPU per-submesh draw binds it: textures + sampler
        // (t0..t2, s0), surface params (b2); plus the view CB and the LOD constant.
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& ctx = h.ref();
        // A6: the bindless permutation takes the LOD as root constants (what the merged command
        // signature writes per command); the table permutation keeps its b0 CBV.
        const bool bindless = gg.mat->IsBindless();
        if (bindless) { ctx.constants[0] = { vgLod, 0u, 0u, 0u }; }
        else { ctx.cbv[0] = lodCb[vgLod]; }
        ctx.cbv[1] = viewCB;
        if (gg.md)
        {
            gg.md->StageGBufferBindings(renderer, ctx, 0, 0, bindless);
            gg.md->StageGBufferSurfaceParams(renderer, ctx, 2);
        }
        else
        {
            MaterialData::StageNeutralGBufferSurfaceParams(renderer, ctx, 2);
        }
        ctx.srvTable[4] = tail;
        // GBufferBindingGuard.h: a root parameter left unbound (a group with no material) is not a
        // draw to issue -- the CPU path skips that submesh the same way.
        if (!gg.mat->Bind(cl, ctx, wireframe)) { continue; }

        const UINT64 argOffset = argRegionBase + static_cast<UINT64>(vg) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        renderer->ExecuteIndirect(cl, sig, 1, args.buffer.Get(), argOffset, nullptr, 0);
        drew = true;
        ++perGroupDraws;
    }
    // Tessy N5: the clusters the camera row's kernel took from the rows above, one DispatchMesh per run. Pass A only
    // (pass B's casters stay classic), and on the call that holds the whole range (the pass records one list).
    if (!passB && tessyGbufFrame_ && vgBegin == 0u)
    {
        GPU_SCOPE(cl, ProfilerScopes::kGBufferTessy);
        RecordTessyGBufferDraws_(scene, renderer, cl, viewCB, wireframe, 0u, tessyCamSplit_);
        drew = true;
    }
    // ...and pass B's: the clusters the post pass found visible after all, from the runs' pass-B rows.
    if (passB && tessyCamHzbFrame_ && vgBegin == 0u)
    {
        GPU_SCOPE(cl, ProfilerScopes::kGBufferTessy);
        RecordTessyGBufferDraws_(scene, renderer, cl, viewCB, wireframe, tessyGbufRows_ * tessyCamSplit_, 1u);
        drew = true;
    }
    // A6 readout: how many ExecuteIndirect the pass cost (the plan's acceptance number).
    RecordStats(passB, mergedCalls, mergedCmds, perGroupDraws);
    return drew;
}

// Pass A's clusters: per run with a twin, one DispatchMesh per row of the run -- its `slices` (tessy.camSplit: the
// kernel's groups, contiguous parts of the run's commands), IN ORDER, so the records are drawn in the classic draw's
// order (coplanar surfaces resolve their tie as it did); pass B's one row a run. The table is the classic draws' t4..t6
// followed by the cluster inputs, the run's row and the groups' SurfaceParams.
void CameraIndirectGBuffer::RecordTessyGBufferDraws_(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                                     D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe,
                                                     std::uint32_t rowFirst, std::uint32_t slices)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !meshSig || !tessyGroupSurface_.Valid()) { return; }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = renderer->StageSrvUavTable({
        scene.InstanceReadSrv(f), scene.casterFade_.Srv(f), scene.CasterLodSrv(f),
        scene.Atlas().Descriptor(f, 4u), scene.MegaVertexRawSrv(), scene.TessyMeshletSrv(), scene.TessyClusterVertsSrv(), scene.TessyClusterTrisSrv(),
        scene.Atlas().Descriptor(f, 5u), tessyGroupSurface_.Srv(f) }).gpu;
    const float viewport[2] = { static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()) };
    std::uint32_t viewportBits[2];
    std::memcpy(viewportBits, viewport, sizeof(viewportBits));
    const std::uint32_t flags = tessy::g_vsmMsCull & 1u; // kTessyMsCullSmall: the triangles that hold no pixel centre
    for (std::uint32_t r = 0; r < tessyGbufRows_ && r < tessyGbufMats_.size() && r < cmdRuns_.size(); ++r)
    {
        Material* const m = tessyGbufMats_[r].get();
        const GBufferCmdRun& run = cmdRuns_[r];
        if (!m || !run.md) { continue; }
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& ctx = h.ref();
        ctx.cbv[1] = viewCB;
        run.md->StageGBufferBindings(renderer, ctx, 0, 0, /*bindless=*/true); // the sampler; the textures by index
        ctx.srvTable[4] = table;
        for (std::uint32_t s = 0; s < std::max(slices, 1u); ++s)
        {
            const std::uint32_t row = GpuScene::kTessyCameraRowSet * render::kShadowViewCeiling + rowFirst + r * std::max(slices, 1u) + s;
            ctx.constants[0] = { row, flags, viewportBits[0], viewportBits[1] }; // the row is the mesh shader's root constant
            if (!m->Bind(cl, ctx, wireframe)) { break; }
            renderer->ExecuteIndirect(cl, meshSig, 1, scene.Atlas().ArgsBuffer(),
                static_cast<UINT64>(f) * GpuScene::kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
        }
    }
}

// R19.7: the camera's shader resources, once with the GPU scene's (GpuScene::EnsureShaderResources' blocks).
void CameraIndirectGBuffer::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    // S5: the camera's HZB post cull. Optional the same way -- without it the main cull never
    // defers a camera candidate and the indirect G-buffer stays single-pass.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/cam_cull_post_cs.hlsl";
        cd.csEntry = "CSMain";
        camCullPostMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!camCullPostMat_ || !camCullPostMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "cam_cull_post_cs.hlsl did not build a PSO; camera HZB cull off");
            camCullPostMat_.reset();
        }
    }
    // A6: the merged G-buffer's expand kernel. Failure is non-fatal: one ExecuteIndirect per group stays.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gbuffer_indirect_expand_cs.hlsl";
        cd.csEntry = "CSMain";
        gbufferCmdExpandMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!gbufferCmdExpandMat_ || !gbufferCmdExpandMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "gbuffer_indirect_expand_cs.hlsl did not build a PSO; the G-buffer keeps one ExecuteIndirect per group");
            gbufferCmdExpandMat_.reset();
        }
    }
    {
        // N5: the camera clusters' post pass (the two-pass HZB occlusion's retest).
        Material::ComputeDesc pd{};
        pd.shaderFile = L"shaders/tessy_camera_post_cs.hlsl";
        pd.csEntry = "CSMain";
        tessyCameraPostMat_ = mm->GetOrCreateCompute(renderer, pd);
        if (!tessyCameraPostMat_ || !tessyCameraPostMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "tessy_camera_post_cs.hlsl did not build a PSO (the camera clusters skip the HZB test)");
            tessyCameraPostMat_.reset();
        }
    }
}

// R19.7: the camera's rings (were GpuScene::AllocateFrameBuffers_' lines), sized by the virtual groups and the casters.
void CameraIndirectGBuffer::AllocateFrameBuffers(Renderer* renderer, std::size_t groups, std::size_t casters)
{
    // S4: the camera's own args (one row of virtual groups) and visible list -- two slots per
    // caster, since a crossfading caster sits in two LOD buckets.
    render::EnsureFrameUavRing(renderer, camArgs_, groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamArgs");
    render::EnsureFrameUavRing(renderer, camVisibleList_, 2u * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.CamVisibleList");
    // S5: the camera's deferred list (one entry per caster at most) and pass B's own pair, the
    // layout of the S4 pair above.
    render::EnsureFrameUavRing(renderer, camDeferred_, casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.CamDeferred");
    render::EnsureFrameUavRing(renderer, camArgsB_, groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamArgsB");
    render::EnsureFrameUavRing(renderer, camVisibleListB_, 2u * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.CamVisibleListB");
    // A6: the merged G-buffer's commands (64 B per virtual group at most) for both passes, and the
    // CPU-written static part the expand kernel reads (3 x uint4 per command).
    render::EnsureFrameUavRing(renderer, camCmds_, groups * Renderer::kBindlessIndirectCommandBytes, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamCmds");
    render::EnsureFrameUavRing(renderer, camCmdsB_, groups * Renderer::kBindlessIndirectCommandBytes, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamCmdsB");
    render::EnsureFrameRing(renderer, cmdStatic_, std::max<size_t>(groups, 1) * 3, static_cast<UINT>(sizeof(DirectX::XMUINT4)), L"ShadowGpuData.GBufferCmdStatic");
}

// R19.7: RefreshVirtualGroups' camera buckets, frame region f, from the scene's caster tables.
void CameraIndirectGBuffer::RefreshCamGroups(Renderer* renderer, UINT f, const CasterTables& t)
{
    // S4: the camera's buckets -- eligible, unskipped casters; a crossfading one in its own tier
    // AND the next (two visible-list slots). Its own base table, so the shadow views' slices
    // (which the VSM per-page cull also reads) never learn about the second slot.
    vgCamCount_.assign(t.virtualGroups, 0u);
    camListCount_ = 0;
    if (!gbufferIndirectFrame_) { return; }
    // The casters the shadow buckets walked (IndirectShadowDraws::CountVgCasters, R19.7), the same bound.
    const std::uint32_t n = std::min<std::uint32_t>(t.casters,
        static_cast<std::uint32_t>(std::min(t.group.size(), t.lod.size())));
    const std::uint32_t nc = std::min<std::uint32_t>(n, static_cast<std::uint32_t>(std::min(t.cam.size(), t.fade.size())));
    for (std::uint32_t c = 0; c < nc; ++c)
    {
        if ((t.cam[c] & 3u) != 1u) { continue; }
        const std::uint32_t g = t.group[c];
        if (g >= t.meshGroups) { continue; }
        const std::uint32_t lod = t.lod[c] & render::kCasterLodMask;
        const std::uint32_t vg = g * render::kMaxShadowLods +
            (lod < render::kMaxShadowLods ? lod : render::kMaxShadowLods - 1u);
        ++vgCamCount_[vg];
        ++camListCount_;
        if (t.fade[c] > 0.0f && (lod + 1u) < render::kMaxShadowLods)
        {
            ++vgCamCount_[vg + 1u];
            ++camListCount_;
        }
    }
    if (!render::EnsureFrameRing(renderer, perGroupVgCam_, t.virtualGroups, 4 * sizeof(std::uint32_t),
                                 L"ShadowGpuData.PerGroupVgCam"))
    {
        return;
    }
    auto* cam = reinterpret_cast<std::uint32_t*>(perGroupVgCam_.Region(f));
    if (!cam) { return; }
    std::uint32_t camBase = 0;
    for (std::uint32_t vg = 0; vg < t.virtualGroups; ++vg)
    {
        // The ranges from the scene's groupLodMega_ again, never read back from its `dst`: write-combined upload memory,
        // and reading it back cost ~0.13 ms a frame on wind_test.
        const size_t o = static_cast<size_t>(vg) * 4u;
        cam[vg * 4 + 0] = camBase;
        cam[vg * 4 + 1] = (o + 2 < t.groupLodMega.size()) ? t.groupLodMega[o + 2] : 0u;
        cam[vg * 4 + 2] = (o + 1 < t.groupLodMega.size()) ? t.groupLodMega[o + 1] : 0u;
        cam[vg * 4 + 3] = vgCamCount_[vg];
        camBase += vgCamCount_[vg];
    }
}

void CameraIndirectGBuffer::Reset()
{
    cmdOrder_.clear();             // A6: the merged commands point at materials the level owned
    cmdGeom_.clear();
    cmdRuns_.clear();
    cmdFrameReady_ = false;
    cmdMerge_ = { false, false };
    cmdCountFrame_ = 0;
    vgCamCount_.clear();
    camListCount_ = 0;
    gbufferIndirectFrame_ = false;
    // S5: the pyramids are the renderer's and survive; the decision does not.
    camHzbThisFrame_ = false;
}

bool CameraIndirectGBuffer::CullRowReady() const
{
    return gbufferIndirectFrame_ && camArgs_.Valid() && camVisibleList_.Valid() && perGroupVgCam_.Valid() && camListCount_ > 0;
}

bool CameraIndirectGBuffer::CamHzbReady() const
{
    return camHzbParams_.gCamHzbOn != 0u &&
           camCullPostMat_ != nullptr &&
           camDeferred_.Valid() &&
           camArgsB_.Valid() &&
           camVisibleListB_.Valid() &&
           camHzbPrev_ != nullptr &&
           camHzbCur_ != nullptr &&
           camHzbPrevSrv_.ptr != 0 &&
           camHzbCurSrv_.ptr != 0;
}

// R19.7: PrepareCullPass's decision about the camera's G-buffer by clusters (Tessy N5, N7d's DAG cut), verbatim;
// `cameraPos`: the position LodSelect chose the tiers from (the cull's, from RefreshCasterLods).
void CameraIndirectGBuffer::DecideTessy(GpuScene& scene, ShadowCull::CullDecisions& dec, const DirectX::XMFLOAT3& cameraPos,
                                        RenderGraphPassContext& ctx)
{
    EnsureTessyMaterials(ctx.renderer, scene.numVirtualGroups_);
    const bool filled = scene.TessyReady() && FillTessyForFrame(ctx.renderer, scene.numVirtualGroups_, scene.numStaticGroups_, scene.groupGbuf_);
    const bool readbackWanted = scene.validator_.Idle() && !scene.IsGiIndirectActive() &&
                                ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
    const bool wireframe = ctx.renderer->GetWireframeMode();
    const std::uint32_t rows = static_cast<std::uint32_t>(cmdRuns_.size());
    // Each run culled by `split` groups (tessy.camSplit), a row each: pass A's rows are rows x split.
    const std::uint32_t split = std::clamp(tessy::g_camSplit, 1u, GpuScene::kTessyCamSplitMax);
    // N7d: the DAG's cut reaches the camera only through the clusters, so tessy.lod turns them on for itself.
    const bool dagWanted = tessy::g_lod && scene.tessyTables_.DagGroups() > 0u;
    dec.tessyGBuffer = tessy::g_enabled && (tessy::g_gbuffer || dagWanted) && dec.gbuffer && !readbackWanted && !wireframe &&
                       filled && tessyGbufTwins_ > 0 && scene.Atlas().CullKernelReady() &&
                       rows <= GpuScene::kTessyCamRunsMax && rows * split <= render::kShadowViewCeiling && scene.numVirtualGroups_ <= 0x10000u &&
                       ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
    dec.tessyCamRows = dec.tessyGBuffer ? rows : 0u;
    dec.tessyCamSplit = dec.tessyGBuffer ? split : 1u;
    tessyGbufFrame_ = dec.tessyGBuffer;
    tessyGbufRows_ = dec.tessyCamRows;
    tessyCamSplit_ = dec.tessyCamSplit;
    // The camera's two-pass HZB on: the clusters the previous pyramid hid wait for pass B (pass A's rows end where
    // pass B's begin: a run's pass-A slices and its pass-B row must fit the row set).
    dec.tessyCamHzb = tessy::g_gbufferHzb && dec.tessyGBuffer && dec.camHzb && tessyCameraPostMat_ &&
                      scene.Atlas().CamDeferredBuffer() && rows * (split + 1u) <= render::kShadowViewCeiling;
    tessyCamHzbFrame_ = dec.tessyCamHzb;
    // N7d: the camera position LodSelect selected the tiers from, and its projection of an error: pixels per unit at
    // depth 1 over lod.pixelError and lod.distanceScale (a discrete LOD of the same deviation switches where this
    // cut does -- ViewDistance + R).
    dec.tessyCamDag = dec.tessyGBuffer && dagWanted;
    tessyCamDagFrame_ = dec.tessyCamDag;
    if (!readbackWanted && dec.tessyCamDag != tessyCamDagLogged_)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the camera draws {} (frame {})",
                 dec.tessyCamDag ? "the cluster DAG's cut" : "the discrete LODs", ctx.renderer->GetTotalFrameNumber());
        tessyCamDagLogged_ = dec.tessyCamDag;
    }
    // The camera's eye and DAG threshold -- tessy.lodPixelError, the DAG's own pixel error (the discrete LODs keep
    // lod.pixelError). Kept every frame, drawn or not: the SDSM partitions and the VSM clipmap pages cut it the same way.
    tessyDagCamFrame_[0] = cameraPos.x;
    tessyDagCamFrame_[1] = cameraPos.y;
    tessyDagCamFrame_[2] = cameraPos.z;
    tessyDagCamFrame_[3] = render::g_lodPixelsPerUnit / std::max(tessy::g_lodPixelError, 1e-3f) /
                           std::max(render::g_lodDistanceScale, 1e-3f);
    if (dec.tessyCamDag)
    {
        for (int i = 0; i < 4; ++i) { dec.tessyDagCam[i] = tessyDagCamFrame_[i]; }
    }
    const char* verdict = dec.tessyGBuffer ? (tessy::g_gbuffer ? "on" : "on (tessy.lod: the DAG's cut is drawn by clusters)")
        : !tessy::g_enabled ? "off (tessy.enabled 0)"
        : !tessy::g_gbuffer && !dagWanted ? "off (tessy.gbuffer 0)"
        : !dec.gbuffer ? "classic -- the camera's indirect G-buffer is off this frame"
        : readbackWanted ? nullptr // the one validation frame: not an event
        : wireframe ? "classic -- wireframe"
        : !scene.TessyReady() ? "classic -- no caster mesh has clusters"
        : tessyGbufTwins_ == 0 ? "classic -- no G-buffer PSO run has a mesh shader twin (no mesh shader tier, raster.bindless off, or the builds failed)"
        : "classic -- the buffers, the kernel or the DispatchMesh signature are missing";
    if (verdict) { tessyGbufVerdict_ = verdict; }
    if (verdict && verdict != tessyGbufLogged_)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "tessy.gbuffer: {} (frame {})", verdict, ctx.renderer->GetTotalFrameNumber());
        tessyGbufLogged_ = verdict;
    }
}

// The main cull's base point: the camera's pair (written by the cull) and A6's merged commands of pass A.
void CameraIndirectGBuffer::UseCullRow(RenderGraphPassContext& ctx)
{
    ctx.Use(camArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // A6: the merged commands the expand kernel writes after the camera cull. The decision the
    // record bodies (RecordCull's expand, the G-buffer pass's draws) both read.
    cmdMerge_[0] = cmdFrameReady_ && camCmds_.Valid();
    if (cmdMerge_[0]) { ctx.Use(camCmds_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
}

void CameraIndirectGBuffer::UseCamHzb(RenderGraphPassContext& ctx) const
{
    // S5: the deferred list (written here), pass B's pair (seeded here, filled by the post
    // cull), last frame's pyramid (read). The previous frame slot's pyramid rests NON_PIXEL
    // (Main_Hzb's restore), so this is a no-op transition on a steady frame.
    ctx.Use(camDeferred_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camHzbPrev_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

// The main cull's consume: as Main_GBuffer's indirect pass reads them.
void CameraIndirectGBuffer::UseCullRowForDraws(RenderGraphPassContext& ctx) const
{
    ctx.Use(camArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(camVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (cmdMerge_[0]) { ctx.Use(camCmds_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); } // A6
}
