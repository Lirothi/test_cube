// ShadowGpuData: the shadow depth draws -- the indirect shadow materials, the masked casters' table, the local
// views' args, the mega buffer the page render draws from.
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

// S15: SDSM draws with the LEGACY atlas PSOs -- its per-partition projection arrives as the b1
// root CBV like everyone else's, from a buffer the analyze pass wrote (SdsmShadows::ViewCbAddress).
// There is no SDSM permutation to be ready or not, so the gate is the plain indirect one.
bool ShadowGpuData::SdsmDrawReady() const
{
    return IndirectDrawReady();
}

bool ShadowGpuData::IndirectDrawReady() const
{
    return draws_.indirectShadowMat_ && draws_.indirectShadowMat_->GetPipelineState() &&
           count_ > 0 && numMeshGroups_ > 0 && !groupMesh_.empty() &&
           cull_.indirectArgs_.Valid() && cull_.visibleList_.Valid() && instances_.Valid();
}

bool ShadowGpuData::RecordIndirectShadowDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                              std::uint32_t viewSlot, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                              bool passB, bool staticRows, bool linearDepth)
{
    if (!renderer || !cl || !IndirectDrawReady()) { return false; }
    // S7: the static rows exist only on a split frame, only for the compacted local views.
    if (staticRows && (passB || !draws_.localSplitFrame_ || !draws_.localCompactFrame_ || viewSlot < render::kShadowViewCascades ||
                       viewSlot - render::kShadowViewCascades >= draws_.localCompactViews_)) { return false; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    ID3D12CommandSignature* sig = renderer->RhiDevice().DrawIndexedCommandSignature();
    if (!sig) { return false; }
    // S5b: pass B's pair has cascade rows only, laid out exactly like the main pair's first rows.
    if (passB && (viewSlot >= render::CascadeHzb::kCascades || !cull_.indirectArgsB_.Valid() || !cull_.visibleListB_.Valid())) { return false; }
    const UavRing& args = passB ? cull_.indirectArgsB_ : cull_.indirectArgs_;
    const UavRing& list = passB ? cull_.visibleListB_ : cull_.visibleList_;

    // Bind the depth-only indirect PSO + root args: b1 = light viewProj, t0 = instance buffer
    // SRV for this frame's region. C2: with masked groups present, the masked PSO also reads
    // casterGroup (t1) + groupMask (t2) + the masked albedo table (t3..).
    auto ctxHandle = renderer->GetRenderContextPool()->Acquire();
    RenderContext& ctx = ctxHandle.ref();
    ctx.cbv[1] = viewCB;
    {
        // Once a frame for every view (draws_.drawTablesMutex_ says why).
        std::lock_guard<std::mutex> lock(draws_.drawTablesMutex_);
        const std::uint64_t frame = renderer->GetTotalFrameNumber();
        if (draws_.drawTablesFrame_ != frame || draws_.drawTablesStagedGeneration_ != draws_.drawTablesGeneration_)
        {
            draws_.drawTable3_ = {};
            if (MaskedShadowsActive())
            {
                draws_.drawTable0_ = renderer->StageSrvUavTable({ InstanceReadSrv(f), CasterGroupSrv(), GroupMaskSrv() }).gpu;
                // A6: the bindless masked PSO has no albedo table -- GroupMask.x is the heap index.
                if (!MaskedShadowsBindless()) { draws_.drawTable3_ = renderer->StageSrvUavTable(draws_.maskedAlbedoSrvs_, draws_.maskedAlbedoCount_).gpu; }
            }
            else
            {
                draws_.drawTable0_ = renderer->StageSrvUavTable({ InstanceReadSrv(f) }).gpu; // unified copy (Step 2), else ring
            }
            draws_.drawTablesFrame_ = frame;
            draws_.drawTablesStagedGeneration_ = draws_.drawTablesGeneration_;
        }
        ctx.srvTable[0] = draws_.drawTable0_;
        if (draws_.drawTable3_.ptr != 0) { ctx.srvTable[3] = draws_.drawTable3_; }
    }
    Material* const mat = IndirectShadowMaterial();
    Material* const linear = linearDepth ? mat->LinearDepthVariant() : nullptr; // plan S4
    (linear ? linear : mat)->Bind(cl, ctx, false);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Slot 1 = this frame's visible-list region as a per-instance stream; each draw's
    // StartInstanceLocation (baked by the cull) offsets into it.
    const UavRing& visible = staticRows ? cull_.staticVisibleList_ : list; // S7: the static rows' own list
    D3D12_VERTEX_BUFFER_VIEW visVBV{};
    visVBV.BufferLocation = visible.buffer->GetGPUVirtualAddress() +
                            static_cast<UINT64>(f) * visible.regionBytes;
    visVBV.SizeInBytes = static_cast<UINT>(visible.regionBytes);
    visVBV.StrideInBytes = sizeof(std::uint32_t);
    cl->IASetVertexBuffers(1, 1, &visVBV);

    // Local-light plan S6a: an atlas local view whose rows were compacted this frame (PrepareCullPass decided it on
    // the main thread) is ONE ExecuteIndirect over its non-empty records, the mega VB/IB bound once -- not a bind and
    // a draw per mesh group that had a caster anywhere in the scene.
    if (!passB && draws_.localCompactFrame_ && viewSlot >= render::kShadowViewCascades &&
        viewSlot - render::kShadowViewCascades < draws_.localCompactViews_)
    {
        D3D12_VERTEX_BUFFER_VIEW vbv{};
        vbv.BufferLocation = megaVB_.Get()->GetGPUVirtualAddress();
        vbv.SizeInBytes = megaVBBytes_;
        vbv.StrideInBytes = megaStride_;
        cl->IASetVertexBuffers(0, 1, &vbv);
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = megaIB_.Get()->GetGPUVirtualAddress();
        ibv.SizeInBytes = megaIBBytes_;
        ibv.Format = megaIndexFormat_;
        cl->IASetIndexBuffer(&ibv);
        const std::uint32_t local = viewSlot - render::kShadowViewCascades;
        const UavRing& cargs = staticRows ? cull_.localStaticArgs_ : cull_.localArgs_;     // S7
        const UavRing& ccounts = staticRows ? cull_.localStaticCounts_ : cull_.localCounts_;
        renderer->ExecuteIndirect(cl, sig, numVirtualGroups_, cargs.buffer.Get(),
            static_cast<UINT64>(f) * cargs.regionBytes +
                static_cast<UINT64>(local) * numVirtualGroups_ * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS),
            ccounts.buffer.Get(),
            static_cast<UINT64>(f) * ccounts.regionBytes + static_cast<UINT64>(local) * sizeof(std::uint32_t));
        // Tessy N4: the records tessy_atlas_cull_cs took out of these rows, as this view's surviving meshlets -- one
        // DispatchMesh, the same target, the view's own PerView; b0 names the view's run (row set x view).
        if (draws_.tessyAtlasFrame_)
        {
            Material* const tm = MaskedShadowsActive() ? draws_.tessyAtlasMeshMaskedMat_.get() : draws_.tessyAtlasMeshMat_.get();
            Material* const tml = (tm && linearDepth) ? tm->LinearDepthVariant() : nullptr;
            ID3D12CommandSignature* const meshSig = renderer->RhiDevice().DispatchMeshCommandSignature();
            if (tm && meshSig && (!linearDepth || tml))
            {
                const D3D12_GPU_DESCRIPTOR_HANDLE table = TessyAtlasDrawTable(renderer, f);
                auto tctxHandle = renderer->GetRenderContextPool()->Acquire();
                RenderContext& tctx = tctxHandle.ref();
                tctx.cbv[1] = viewCB;
                tctx.srvTable[0] = table;
                const std::uint32_t row = (staticRows ? render::kShadowViewCeiling : 0u) + local;
                // The mesh shader's triangle cull on the view's viewport (the face / spot rectangle, UpdateViewFrustums).
                const float texels = viewSlot < cull_.cpuViewRect_.size() ? cull_.cpuViewRect_[viewSlot].size.x : 0.0f;
                std::uint32_t texelBits;
                std::memcpy(&texelBits, &texels, sizeof(texelBits));
                tctx.constants[0] = { row, texels > 0.0f ? (tessy::g_vsmMsCull & 1u) : 0u, texelBits, texelBits };
                (tml ? tml : tm)->Bind(cl, tctx, false);
                renderer->ExecuteIndirect(cl, meshSig, 1, tessyAtlas_.tessyAtlasArgs_.Get(),
                    static_cast<UINT64>(f) * kTessyAtlasArgsRegionBytes + static_cast<UINT64>(row) * 12u, nullptr, 0);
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
    for (std::uint32_t vg = 0; vg < numVirtualGroups_; ++vg)
    {
        if (vg < draws_.vgCasterCount_.size() && draws_.vgCasterCount_[vg] == 0u) { continue; }
        const std::uint32_t g = vg / render::kMaxShadowLods;
        const std::uint32_t vgLod = vg % render::kMaxShadowLods;
        const Mesh* mesh = (g < groupMesh_.size()) ? groupMesh_[g] : nullptr;
        if (!mesh) { continue; }
        ID3D12Resource* vb = mesh->GetVertexBufferResource();
        // The bucket's own LOD IS the receiver's LOD (UE's rule). GI groups have only LOD0 geometry
        // registered, so they stay there. No per-view term: viewLod_ is 0 for cascades by S3.6, and
        // the ranges the cull-clear seeded come from the same (group, lod) row, so IB and index
        // range can never disagree -- which is exactly how they used to.
        const UINT groupLod = (g < numStaticGroups_) ? mesh->ClampExplicitLod(vgLod) : 0u;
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
            static_cast<UINT64>(viewSlot * numVirtualGroups_ + vg) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        renderer->ExecuteIndirect(cl, sig, 1, args.buffer.Get(), argOffset, nullptr, 0);
    }
    return true;
}
