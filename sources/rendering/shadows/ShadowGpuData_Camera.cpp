// ShadowGpuData: the camera's indirect G-buffer -- its two-pass HZB occlusion, the command order and the draws,
// Tessy's cluster G-buffer.
// (Architecture plan R8.3: the class's definition split by responsibility, bodies unchanged; the GPU scene itself is
// ShadowGpuData.cpp.)
#include "rendering/shadows/ShadowGpuData.h"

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

void ShadowGpuData::SetCameraHzb(const CameraHzbParams& params, ID3D12Resource* prevHzb, D3D12_CPU_DESCRIPTOR_HANDLE prevHzbSrv,
                                 ID3D12Resource* curHzb, D3D12_CPU_DESCRIPTOR_HANDLE curHzbSrv)
{
    camGbuf_.camHzbParams_ = params;
    camGbuf_.camHzbPrev_ = prevHzb;
    camGbuf_.camHzbPrevSrv_ = prevHzbSrv;
    camGbuf_.camHzbCur_ = curHzb;
    camGbuf_.camHzbCurSrv_ = curHzbSrv;
}

ShadowGpuData::CamCullPostDecisions ShadowGpuData::PrepareCamCullPostPass(RenderGraphPassContext& ctx)
{
    CamCullPostDecisions dec{};
    if (!camGbuf_.camHzbThisFrame_ || !camGbuf_.camCullPostMat_ || !camGbuf_.camHzbCur_) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    // Where the main cull left them (declared again so the point is complete on its own), plus
    // this frame's pyramid, rebuilt by Main_HzbA from pass A's depth.
    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(camGbuf_.camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camGbuf_.camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camGbuf_.camDeferred_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(camGbuf_.camHzbCur_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // A6: pass B's merged commands -- the decision RecordCamCullPost (expand) and the G-buffer B
    // pass (draws) both read.
    camGbuf_.cmdMerge_[1] = camGbuf_.cmdFrameReady_ && camGbuf_.camCmdsB_.Valid();
    if (camGbuf_.cmdMerge_[1]) { ctx.Use(camGbuf_.camCmdsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    // Tessy N5: the camera clusters' retest writes pass B's records, rows and claims into the cluster buffers (read by
    // Main_GBufferB after the consume); the deferred list rests readable since Main_ShadowCull's consume.
    dec.tessy = camGbuf_.tessyCamHzbFrame_;
    if (dec.tessy)
    {
        ctx.Use(tessyAtlas_.tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Pass B consumes the pair exactly as pass A's; the counters go out to the readout and back
    // to their resting state. The cascade post cull owns the same readback ring on frames it
    // runs; the two never run in one frame with different stamps because both copy the whole
    // 48 bytes of the same frame -- the later copy simply wins with identical content for the
    // cascade slots and this pass's for the camera slots.
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(camGbuf_.camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(camGbuf_.camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (camGbuf_.cmdMerge_[1]) { ctx.Use(camGbuf_.camCmdsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); } // A6
    if (dec.tessy) // N5: as Main_ShadowCull's consume leaves them (every cluster draw after reads them so)
    {
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }
    EnsureHzbStatsReadback(ctx.renderer);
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

void ShadowGpuData::RecordCamCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CamCullPostDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = cullCastersThisFrame_;
    const std::uint32_t numGroups = numVirtualGroups_;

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
            std::memcpy(cb1.cpu, &camGbuf_.camHzbParams_, sizeof(camGbuf_.camHzbParams_));

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ BoundsReadSrv(f), casterGroup_.Srv(0), camGbuf_.perGroupVgCam_.Srv(f), CasterLodSrv(f),
                                                          casterFade_.Srv(f), camGbuf_.camHzbCurSrv_ }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[10 * render::kFrameCount + f], cullUav_[11 * render::kFrameCount + f],
                                                          cullUav_[9 * render::kFrameCount + f], cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            camGbuf_.camCullPostMat_->Bind(cl, rc);
            // numthreads(8, 8, 1), x walks the deferred list: at most one entry per caster, and the
            // shader reads the list's length from the counters.
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, camGbuf_.camArgsB_.buffer.Get());
            if (camGbuf_.cmdMerge_[1]) { RecordGBufferCommandExpand(renderer, cl, /*passB=*/true); } // A6: pass B's merged commands
        }
    }
    // Tessy N5: the clusters pass A deferred, against this frame's pyramid -> each run's pass-B row (after pass A's).
    if (dec.tessy && camGbuf_.tessyGbufRows_ > 0u && f < render::kFrameCount)
    {
        GPU_SCOPE(cl, ProfilerScopes::kTessyCameraPost);
        struct CameraPostCB
        {
            std::uint32_t numRuns, rowFirst, recordBase, recordCap;
            float wind0[4], wind1[4];
            std::uint32_t windPad, deferCap, pad[2];
        };
        CameraPostCB c{};
        c.numRuns = camGbuf_.tessyGbufRows_;
        c.rowFirst = kTessyCameraRowSet * render::kShadowViewCeiling + camGbuf_.tessyGbufRows_ * camGbuf_.tessyCamSplit_; // after pass A's slices
        c.recordBase = kTessyCameraRowSet * kTessyAtlasRowSetCap;
        c.recordCap = kTessyAtlasRowSetCap;
        for (int i = 0; i < 4; ++i) { c.wind0[i] = dec.tessyWind0[i]; c.wind1[i] = dec.tessyWind1[i]; }
        c.windPad = std::min(tessy::g_vsmWindPad, 2u);
        c.deferCap = kTessyCamDeferCap;
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(c)), render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu)
        {
            std::memcpy(cb0.cpu, &c, sizeof(c));
            std::memcpy(cb1.cpu, &camGbuf_.camHzbParams_, sizeof(camGbuf_.camHzbParams_));
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ InstanceReadSrv(f), TessyClusterSrv(), camGbuf_.tessyVgRun_.Srv(f), camGbuf_.camHzbCurSrv_,
                                                          TessyAtlasDescriptor(f, 7u) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ TessyAtlasDescriptor(f, 0u), TessyAtlasDescriptor(f, 1u),
                                                          TessyAtlasDescriptor(f, 2u), TessyAtlasDescriptor(f, 3u) }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            camGbuf_.tessyCameraPostMat_->Bind(cl, rc);
            cl->Dispatch(camGbuf_.tessyGbufRows_, 1, 1); // one group a run
        }
    }
    renderer->EmitPoint(cl, dec.consume);
    if (dec.stats)
    {
        cl->CopyBufferRegion(hzbStatsReadback_.Get(), static_cast<UINT64>(f) * kHzbStatsBytes,
                             deferredCount_.buffer.Get(), static_cast<UINT64>(f) * deferredCount_.regionBytes, kHzbStatsBytes);
    }
    renderer->EmitPoint(cl, dec.restore);
}

bool ShadowGpuData::GBufferIndirectReady() const
{
    return eligibleCasterCount_ > 0 && camGbuf_.camArgs_.Valid() && camGbuf_.camVisibleList_.Valid() &&
           cullMat_ && cullClearMat_ && numVirtualGroups_ > 0 && IndirectDrawReady();
}

bool ShadowGpuData::RecordIndirectGBufferDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                               D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe,
                                               std::uint32_t vgBegin, std::uint32_t vgEnd, bool passB)
{
    if (!renderer || !cl || !camGbuf_.gbufferIndirectFrame_ || !camGbuf_.camArgs_.Valid() || !camGbuf_.camVisibleList_.Valid()) { return false; }
    if (numVirtualGroups_ == 0 || camGbuf_.camListCount_ == 0) { return false; }
    // S5: pass B draws the post cull's pair -- the same virtual groups, the same materials, only
    // the args + the instance stream differ. Mostly empty draws on a settled frame (measured; the
    // per-group ExecuteIndirect with InstanceCount 0 is the accepted cost of one list).
    if (passB && (!camGbuf_.camHzbThisFrame_ || !camGbuf_.camArgsB_.Valid() || !camGbuf_.camVisibleListB_.Valid())) { return false; }
    const UavRing& args = passB ? camGbuf_.camArgsB_ : camGbuf_.camArgs_;
    const UavRing& list = passB ? camGbuf_.camVisibleListB_ : camGbuf_.camVisibleList_;
    vgEnd = std::min(vgEnd, numVirtualGroups_);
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
    const D3D12_GPU_DESCRIPTOR_HANDLE tail = renderer->StageSrvUavTable({ InstanceReadSrv(f), casterFade_.Srv(f), CasterLodSrv(f) }).gpu;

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
    const UavRing& cmds = passB ? camGbuf_.camCmdsB_ : camGbuf_.camCmds_;
    const bool merged = camGbuf_.cmdFrameReady_ && camGbuf_.cmdMerge_[passB ? 1u : 0u] && cmds.Valid() && !camGbuf_.cmdRuns_.empty() &&
                        vgBegin == 0u && vgEnd >= numVirtualGroups_ && camGbuf_.cmdOrder_.size() == camGbuf_.cmdCountFrame_;
    // Per virtual group: 1 = a merged run drew it. Per THREAD and kept for its capacity (two passes can record at
    // once; as a local it was an allocation per pass per frame).
    thread_local std::vector<std::uint8_t> mergedVg;
    mergedVg.clear();
    std::uint32_t mergedCalls = 0, mergedCmds = 0, perGroupDraws = 0;
    if (merged)
    {
        mergedVg.assign(numVirtualGroups_, 0u);
        const UINT64 cmdRegionBase = static_cast<UINT64>(f) * cmds.regionBytes;
        for (std::uint32_t r = 0; r < camGbuf_.cmdRuns_.size(); ++r)
        {
            const GBufferCmdRun& run = camGbuf_.cmdRuns_[r];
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
            const bool tessyCount = !passB && camGbuf_.tessyGbufFrame_ && r < camGbuf_.tessyGbufRows_ && r < camGbuf_.tessyGbufMats_.size() && camGbuf_.tessyGbufMats_[r];
            renderer->ExecuteIndirect(cl, runSig, run.count, cmds.buffer.Get(),
                                      cmdRegionBase + static_cast<UINT64>(run.first) * Renderer::kBindlessIndirectCommandBytes,
                                      tessyCount ? tessyAtlas_.tessyAtlasArgs_.Get() : nullptr,
                                      tessyCount ? static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + kTessyCamClassicCountOffset + r * 4u : 0u);
            for (std::uint32_t k = run.first; k < run.first + run.count && k < camGbuf_.cmdOrder_.size(); ++k)
            {
                if (camGbuf_.cmdOrder_[k] < mergedVg.size()) { mergedVg[camGbuf_.cmdOrder_[k]] = 1u; }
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
        if (vg >= camGbuf_.vgCamCount_.size() || camGbuf_.vgCamCount_[vg] == 0u) { continue; }
        if (merged && vg < mergedVg.size() && mergedVg[vg]) { continue; } // A6: drawn by a merged run
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        if (g >= numStaticGroups_ || g >= groupGbuf_.size()) { continue; } // GI groups draw their own way
        const GroupGbuf& gg = groupGbuf_[g];
        const Mesh* mesh = (g < groupMesh_.size()) ? groupMesh_[g] : nullptr;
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
    if (!passB && camGbuf_.tessyGbufFrame_ && vgBegin == 0u)
    {
        GPU_SCOPE(cl, ProfilerScopes::kGBufferTessy);
        RecordTessyGBufferDraws_(renderer, cl, viewCB, wireframe, 0u, camGbuf_.tessyCamSplit_);
        drew = true;
    }
    // ...and pass B's: the clusters the post pass found visible after all, from the runs' pass-B rows.
    if (passB && camGbuf_.tessyCamHzbFrame_ && vgBegin == 0u)
    {
        GPU_SCOPE(cl, ProfilerScopes::kGBufferTessy);
        RecordTessyGBufferDraws_(renderer, cl, viewCB, wireframe, camGbuf_.tessyGbufRows_ * camGbuf_.tessyCamSplit_, 1u);
        drew = true;
    }
    // A6 readout: how many ExecuteIndirect the pass cost (the plan's acceptance number).
    RecordIndirectGBufferStats_(passB, mergedCalls, mergedCmds, perGroupDraws);
    return drew;
}

// Tessy N5: each merged run's mesh shader twin -- the run's own desc (RTs, ALPHA_TEST, cull mode, shading model, the
// layouts, EDITOR_OBJECT_ID) with TESSY_GBUFFER_MS. A table PSO's run has none, and neither has a run whose build failed:
// their groups keep the classic draw (VgRun = ~0 sends the kernel past them).
void ShadowGpuData::EnsureTessyGBufferMaterials_(Renderer* renderer)
{
    if (!camGbuf_.tessyGbufMatsDirty_ || !renderer || !renderer->GetMaterialManager()) { return; }
    camGbuf_.tessyGbufMatsDirty_ = false;
    camGbuf_.tessyGbufMats_.assign(camGbuf_.cmdRuns_.size(), nullptr);
    camGbuf_.tessyGbufTwins_ = 0;
    camGbuf_.tessyVgRunCpu_.assign(numVirtualGroups_, ~0u);
    // The runs' command order for the kernel (t13): {first, count} per run, then camGbuf_.cmdOrder_.
    const std::uint32_t runCount = static_cast<std::uint32_t>(camGbuf_.cmdRuns_.size());
    camGbuf_.tessyRunCmdsCpu_.assign(2u * runCount, 0u);
    for (std::uint32_t r = 0; r < runCount; ++r)
    {
        camGbuf_.tessyRunCmdsCpu_[2u * r] = 2u * runCount + camGbuf_.cmdRuns_[r].first;
        camGbuf_.tessyRunCmdsCpu_[2u * r + 1u] = camGbuf_.cmdRuns_[r].count;
    }
    camGbuf_.tessyRunCmdsCpu_.insert(camGbuf_.tessyRunCmdsCpu_.end(), camGbuf_.cmdOrder_.begin(), camGbuf_.cmdOrder_.end());
    if (camGbuf_.cmdRuns_.empty() || !renderer->RhiDevice().SupportsMeshShaders()) { return; }
    auto* mm = renderer->GetMaterialManager();
    for (std::size_t r = 0; r < camGbuf_.cmdRuns_.size(); ++r)
    {
        const GBufferCmdRun& run = camGbuf_.cmdRuns_[r];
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
        camGbuf_.tessyGbufMats_[r] = std::move(m);
        ++camGbuf_.tessyGbufTwins_;
        for (std::uint32_t k = run.first; k < run.first + run.count && k < camGbuf_.cmdOrder_.size(); ++k)
        {
            if (camGbuf_.cmdOrder_[k] < camGbuf_.tessyVgRunCpu_.size()) { camGbuf_.tessyVgRunCpu_[camGbuf_.cmdOrder_[k]] = static_cast<std::uint32_t>(r); }
        }
    }
    LOG_INFO(logging::LogCategory::RenderShadow, "tessy.gbuffer: mesh shader twins for {} of {} G-buffer PSO runs",
             camGbuf_.tessyGbufTwins_, camGbuf_.cmdRuns_.size());
}

// This frame's VgRun (the kernel's t5 on every row set -- a volatile table has no holes) and, with twins, every mesh
// group's SurfaceParams (the twins' t13). The rings grow only after a Rebuild (GPU idle).
bool ShadowGpuData::FillTessyGBufferForFrame_(Renderer* renderer)
{
    const UINT f = renderer ? renderer->GetCurrentFrameIndex() : render::kFrameCount;
    if (f >= render::kFrameCount || numVirtualGroups_ == 0) { return false; }
    if (camGbuf_.tessyVgRunCpu_.size() != numVirtualGroups_) { camGbuf_.tessyVgRunCpu_.assign(numVirtualGroups_, ~0u); }
    if (!EnsureRing(renderer, camGbuf_.tessyVgRun_, numVirtualGroups_, sizeof(std::uint32_t), L"Tessy.VgRun")) { return false; }
    std::memcpy(camGbuf_.tessyVgRun_.Region(f), camGbuf_.tessyVgRunCpu_.data(), camGbuf_.tessyVgRunCpu_.size() * sizeof(std::uint32_t));
    if (!camGbuf_.tessyRunCmdsCpu_.empty())
    {
        if (!EnsureRing(renderer, camGbuf_.tessyRunCmds_, camGbuf_.tessyRunCmdsCpu_.size(), sizeof(std::uint32_t), L"Tessy.RunCmds")) { return false; }
        std::memcpy(camGbuf_.tessyRunCmds_.Region(f), camGbuf_.tessyRunCmdsCpu_.data(), camGbuf_.tessyRunCmdsCpu_.size() * sizeof(std::uint32_t));
    }
    if (camGbuf_.tessyGbufTwins_ == 0) { return true; }
    const std::size_t groups = std::max<std::size_t>(std::min<std::size_t>(numStaticGroups_, groupGbuf_.size()), 1u);
    if (!EnsureRing(renderer, camGbuf_.tessyGroupSurface_, groups, sizeof(render::MaterialSurfaceParamsGpu), L"Tessy.GroupSurface"))
    {
        return false;
    }
    auto* dst = reinterpret_cast<render::MaterialSurfaceParamsGpu*>(camGbuf_.tessyGroupSurface_.Region(f));
    for (std::size_t g = 0; g < groups; ++g)
    {
        if (g < groupGbuf_.size() && groupGbuf_[g].md) { groupGbuf_[g].md->FillGBufferSurfaceParams(dst[g]); }
        else { dst[g] = render::MaterialSurfaceParamsGpu{}; }
    }
    return true;
}

// Pass A's clusters: per run with a twin, one DispatchMesh per row of the run -- its `slices` (tessy.camSplit: the
// kernel's groups, contiguous parts of the run's commands), IN ORDER, so the records are drawn in the classic draw's
// order (coplanar surfaces resolve their tie as it did); pass B's one row a run. The table is the classic draws' t4..t6
// followed by the cluster inputs, the run's row and the groups' SurfaceParams.
void ShadowGpuData::RecordTessyGBufferDraws_(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                             bool wireframe, std::uint32_t rowFirst, std::uint32_t slices)
{
    const UINT f = renderer->GetCurrentFrameIndex();
    ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
    if (f >= render::kFrameCount || !meshSig || !camGbuf_.tessyGroupSurface_.Valid()) { return; }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = renderer->StageSrvUavTable({
        InstanceReadSrv(f), casterFade_.Srv(f), CasterLodSrv(f),
        TessyAtlasDescriptor(f, 4u), MegaVertexRawSrv(), TessyMeshletSrv(), TessyClusterVertsSrv(), TessyClusterTrisSrv(),
        TessyAtlasDescriptor(f, 5u), camGbuf_.tessyGroupSurface_.Srv(f) }).gpu;
    const float viewport[2] = { static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()) };
    std::uint32_t viewportBits[2];
    std::memcpy(viewportBits, viewport, sizeof(viewportBits));
    const std::uint32_t flags = tessy::g_vsmMsCull & 1u; // kTessyMsCullSmall: the triangles that hold no pixel centre
    for (std::uint32_t r = 0; r < camGbuf_.tessyGbufRows_ && r < camGbuf_.tessyGbufMats_.size() && r < camGbuf_.cmdRuns_.size(); ++r)
    {
        Material* const m = camGbuf_.tessyGbufMats_[r].get();
        const GBufferCmdRun& run = camGbuf_.cmdRuns_[r];
        if (!m || !run.md) { continue; }
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& ctx = h.ref();
        ctx.cbv[1] = viewCB;
        run.md->StageGBufferBindings(renderer, ctx, 0, 0, /*bindless=*/true); // the sampler; the textures by index
        ctx.srvTable[4] = table;
        for (std::uint32_t s = 0; s < std::max(slices, 1u); ++s)
        {
            const std::uint32_t row = kTessyCameraRowSet * render::kShadowViewCeiling + rowFirst + r * std::max(slices, 1u) + s;
            ctx.constants[0] = { row, flags, viewportBits[0], viewportBits[1] }; // the row is the mesh shader's root constant
            if (!m->Bind(cl, ctx, wireframe)) { break; }
            renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlas_.tessyAtlasArgs_.Get(),
                static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
        }
    }
}

void ShadowGpuData::BuildGBufferCommandOrder_()
{
    camGbuf_.tessyGbufMatsDirty_ = true; // Tessy N5: the runs' mesh shader twins follow the runs (next PrepareCullPass)
    camGbuf_.cmdOrder_.clear();
    camGbuf_.cmdGeom_.clear();
    camGbuf_.cmdRuns_.clear();
    struct Entry { Material* mat; const Mesh* mesh; std::uint32_t lod; std::uint32_t vg; };
    std::vector<Entry> entries;
    entries.reserve(numVirtualGroups_);
    for (std::uint32_t g = 0; g < numStaticGroups_ && g < groupGbuf_.size() && g < groupMesh_.size(); ++g)
    {
        const GroupGbuf& gg = groupGbuf_[g];
        const Mesh* mesh = groupMesh_[g];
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
        if (camGbuf_.cmdRuns_.empty() || camGbuf_.cmdRuns_.back().mat != e.mat)
        {
            GBufferCmdRun run;
            run.mat = e.mat;
            run.md = groupGbuf_[e.vg / render::kMaxShadowLods].md;
            run.first = static_cast<std::uint32_t>(camGbuf_.cmdOrder_.size());
            run.count = 0;
            camGbuf_.cmdRuns_.push_back(run);
        }
        ++camGbuf_.cmdRuns_.back().count;
        camGbuf_.cmdOrder_.push_back(e.vg);
        // The geometry views are immutable after load: written once here, copied per frame.
        ID3D12Resource* vb = e.mesh->GetVertexBufferResource();
        ID3D12Resource* ib = e.mesh->GetLodIndexBufferResource(e.mesh->ClampExplicitLod(e.lod));
        const D3D12_GPU_VIRTUAL_ADDRESS vbVA = vb->GetGPUVirtualAddress();
        const D3D12_GPU_VIRTUAL_ADDRESS ibVA = ib->GetGPUVirtualAddress();
        camGbuf_.cmdGeom_.push_back(DirectX::XMUINT4(static_cast<std::uint32_t>(vbVA & 0xFFFFFFFFull), static_cast<std::uint32_t>(vbVA >> 32),
                                            static_cast<std::uint32_t>(vb->GetDesc().Width), e.mesh->GetVertexStride()));
        camGbuf_.cmdGeom_.push_back(DirectX::XMUINT4(static_cast<std::uint32_t>(ibVA & 0xFFFFFFFFull), static_cast<std::uint32_t>(ibVA >> 32),
                                            static_cast<std::uint32_t>(ib->GetDesc().Width), static_cast<std::uint32_t>(e.mesh->GetIndexFormat())));
    }
    LOG_INFO(logging::LogCategory::RenderShadow, "[gbuffer.indirect] merged command order: {} commands in {} PSO runs over {} static groups",
             camGbuf_.cmdOrder_.size(), camGbuf_.cmdRuns_.size(), numStaticGroups_);
}

bool ShadowGpuData::FillGBufferCommandsForFrame(Renderer* renderer)
{
    camGbuf_.cmdFrameReady_ = false;
    camGbuf_.cmdCountFrame_ = 0;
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
    if (!renderer || !render::g_rasterBindless || !camGbuf_.gbufferIndirectFrame_ || camGbuf_.cmdOrder_.empty() ||
        !camGbuf_.gbufferCmdExpandMat_ || !camGbuf_.gbufferCmdExpandMat_->GetPipelineState() ||
        !camGbuf_.cmdStatic_.Valid() || !camGbuf_.camCmds_.Valid())
    {
        return false;
    }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    const std::size_t n = camGbuf_.cmdOrder_.size();
    if (camGbuf_.cmdGeom_.size() != n * 2 || camGbuf_.cmdStatic_.capacity < n * 3 || camGbuf_.camCmds_.regionBytes < n * Renderer::kBindlessIndirectCommandBytes) { return false; }
    auto* dst = reinterpret_cast<DirectX::XMUINT4*>(camGbuf_.cmdStatic_.Region(f));
    if (!dst) { return false; }
    for (std::size_t k = 0; k < n; ++k)
    {
        const std::uint32_t vg = camGbuf_.cmdOrder_[k];
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        RenderContext ctx{};
        groupGbuf_[g].md->StageGBufferSurfaceParams(renderer, ctx, 2); // per material per frame (cached), carries the texture indices
        dst[k * 3 + 0] = camGbuf_.cmdGeom_[k * 2 + 0];
        dst[k * 3 + 1] = camGbuf_.cmdGeom_[k * 2 + 1];
        dst[k * 3 + 2] = DirectX::XMUINT4(static_cast<std::uint32_t>(ctx.cbv[2] & 0xFFFFFFFFull),
                                          static_cast<std::uint32_t>(ctx.cbv[2] >> 32), vgLod, vg);
    }
    camGbuf_.cmdCountFrame_ = static_cast<std::uint32_t>(n);
    camGbuf_.cmdFrameReady_ = true;
    return true;
}

void ShadowGpuData::RecordIndirectGBufferStats_(bool passB, std::uint32_t mergedCalls, std::uint32_t mergedCmds,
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

void ShadowGpuData::RecordGBufferCommandExpand(Renderer* renderer, ID3D12GraphicsCommandList* cl, bool passB)
{
    if (!renderer || !cl || !camGbuf_.cmdFrameReady_ || camGbuf_.cmdCountFrame_ == 0 || !camGbuf_.gbufferCmdExpandMat_) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    const UavRing& cmds = passB ? camGbuf_.camCmdsB_ : camGbuf_.camCmds_;
    if (!cmds.Valid()) { return; }
    const std::size_t argSet = passB ? 10u : 7u;  // the pass's camera args (RAW UAV)
    const std::size_t cmdSet = passB ? 13u : 12u; // the pass's commands (RAW UAV)
    struct ExpandCB { std::uint32_t count; std::uint32_t pad[3]; };
    const std::uint32_t count = camGbuf_.cmdCountFrame_;
    RecordComputeDispatch(renderer, cl, camGbuf_.gbufferCmdExpandMat_.get(), static_cast<UINT>(sizeof(ExpandCB)),
        [count](std::uint8_t* dst) { const ExpandCB c{ count, { 0u, 0u, 0u } }; std::memcpy(dst, &c, sizeof(c)); },
        { camGbuf_.cmdStatic_.Srv(f) },
        { cullUav_[argSet * render::kFrameCount + f], cullUav_[cmdSet * render::kFrameCount + f] },
        D3D12_GPU_DESCRIPTOR_HANDLE{},
        count, 1,
        cmds.buffer.Get());
}
