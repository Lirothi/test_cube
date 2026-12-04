// CasterMegaBuffer: the casters' merged geometry (architecture plan R19.8a) -- its layout, the one-time GPU build,
// Tessy's cluster tables over it, the per-(group, LOD) ranges' upload. Out of GpuScene.cpp, bodies unchanged but for
// what GpuScene hands in (the group meshes and counts) and EnsureMegaBuffer's answer.
#include "rendering/shadows/CasterMegaBuffer.h"

#include <array>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/logging/Log.h"
#include "rendering/core/Renderer.h"
#include "rhi/GpuAlloc.h"
#include "rhi/DeferredRelease.h"      // R16.9: the old mega buffers
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::kMaxShadowLods
#include "rendering/shadows/ShadowSettings.h" // render::g_megaBufferSelfTest (--mega-selftest)

D3D12_CPU_DESCRIPTOR_HANDLE CasterMegaBuffer::GroupLodMegaSrv() const { return groupLodMegaBuf_.Srv(0); }

D3D12_CPU_DESCRIPTOR_HANDLE CasterMegaBuffer::TessySrv(UINT slot) const
{
    return megaReady_ ? tessyTables_.Srv(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

// R19.6b: Rebuild's mega-buffer layout stage (body unchanged but for the group meshes and count handed in).
void CasterMegaBuffer::BuildLayout(const std::vector<const Mesh*>& groupMesh, std::uint32_t numMeshGroups,
                                   std::uint32_t staticGroups)
{
    // Rung 2 mega-buffer layout: concatenate all group meshes into one VB + one IB so the VSM
    // per-page render binds geometry once + issues a single ExecuteIndirect(maxCount=groups) per
    // page. Only when every group shares a vertex stride + R32 index format (the MeshManager/PNTUV
    // case); else megaWanted_ stays false and the level runs SDSM (VSM draws its pages from this
    // buffer only: RenderScene::ReconcileShadowMode). The GPU copy itself is deferred to
    // EnsureMegaBuffer (needs a command list). Offsets are in vertices/indices.
    // Don't free megaVB_/megaIB_ here: Rebuild can run mid-game (editor spawn/delete, not GPU-idle),
    // and a freed buffer might still be referenced by an in-flight frame. EnsureMegaBuffer frees +
    // reallocates on a GPU-idle upload batch: the level load's, or RenderScene::RebuildShadowMegaBuffer
    // in the same frame as a mid-game Rebuild (TakeMegaRebuildRequest).
    megaWanted_ = megaBuilt_ = megaReady_ = false;
    tessyTables_.Invalidate(); // Tessy N2: the tables follow the mega buffers (EnsureMegaBuffer uploads both)
    megaVBBytes_ = megaIBBytes_ = megaStride_ = 0;
    tessyDagBase_.clear();
    megaIndexFormat_ = DXGI_FORMAT_R32_UINT;
    megaCopy_.clear();
    // NO group cap here any more. This used to bail above vsm::kMaxMeshGroups because the VSM setup
    // shader addressed the per-(group,lod) ranges through a CB array of that fixed size; they are an
    // SRV now (groupLodMegaBuf_ -> t9), sized by the group count. The mega layout itself never had a
    // 64 dependency -- it iterates megaCopy_ per UNIQUE MESH. Keeping the gate would have cost the >64 case its
    // fast path for nothing.
    if (numMeshGroups > 0)
    {
        // Per-view shadow LOD: lay the mega buffer out per UNIQUE mesh — one VB copy + its LOD index
        // buffers concatenated ([LOD0|LOD1|...]) — so different shadow views draw different LODs of the
        // same mesh from one buffer. A static mesh contributes all its LODs; a GI-only mesh just LOD0.
        // The per-(group, lod) start/count/baseVertex land in groupLodMega_ for the VSM setup shader.
        bool uniform = true;
        UINT stride0 = 0;
        DXGI_FORMAT fmt0 = DXGI_FORMAT_UNKNOWN;
        std::unordered_map<const Mesh*, std::uint32_t> meshSlot; // mesh -> megaCopy_ ordinal
        for (std::uint32_t g = 0; g < numMeshGroups; ++g)
        {
            const Mesh* m = groupMesh[g];
            ID3D12Resource* vb = m ? m->GetVertexBufferResource() : nullptr;
            ID3D12Resource* ib = m ? m->GetIndexBufferResource() : nullptr; // LOD0 exists for any mesh
            if (!vb || !ib) { uniform = false; break; }
            if (meshSlot.empty()) { stride0 = m->GetVertexStride(); fmt0 = m->GetIndexFormat(); }
            else if (m->GetVertexStride() != stride0 || m->GetIndexFormat() != fmt0) { uniform = false; break; }
            if (meshSlot.find(m) == meshSlot.end())
            {
                // Static-used meshes carry all LODs; GI-only meshes just LOD0 (they draw whole-buffer).
                // Static groups precede GI groups, so first-see order classifies correctly.
                const UINT lodCount = (g < staticGroups) ? m->GetLodCount() : 1u;
                meshSlot.emplace(m, static_cast<std::uint32_t>(megaCopy_.size()));
                const bool dag = g < staticGroups && m->HasDag() && m->GetDagIndexBufferResource() != nullptr; // N7
                megaCopy_.push_back(MegaCopy{ m, static_cast<UINT>(vb->GetDesc().Width), lodCount, dag });
            }
        }
        if (uniform && stride0 > 0 && fmt0 == DXGI_FORMAT_R32_UINT) // consolidated path is R32-only
        {
            const UINT idxBytes = 4u;
            std::vector<std::uint32_t> meshBaseVertex(megaCopy_.size(), 0u); // in vertices, into megaVB_
            // meshLodIBBase[m][L] = index offset of mesh m's LOD-L IB within megaIB_ (kMaxShadowLods deep;
            // entries past lodCount reuse the coarsest present LOD's base, matching ClampExplicitLod).
            std::vector<std::array<std::uint32_t, render::kMaxShadowLods>> meshLodIBBase(megaCopy_.size());
            UINT voff = 0, ioff = 0;
            for (size_t mi = 0; mi < megaCopy_.size(); ++mi)
            {
                const MegaCopy& mc = megaCopy_[mi];
                meshBaseVertex[mi] = voff / stride0; // exact: width is stride*count
                UINT lodBase = ioff / idxBytes;
                std::uint32_t lastBase = lodBase;
                for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
                {
                    if (L < mc.lodCount)
                    {
                        meshLodIBBase[mi][L] = lodBase;
                        lastBase = lodBase;
                        lodBase += mc.mesh->GetLodIndexCount(L); // advance past this LOD's IB
                    }
                    else { meshLodIBBase[mi][L] = lastBase; } // clamp: coarsest present LOD
                }
                if (mc.dag) // N7: the cluster DAG's index buffer after the LODs
                {
                    tessyDagBase_[mc.mesh] = lodBase;
                    lodBase += mc.mesh->GetDagIndexCount();
                }
                voff += mc.vbBytes;
                ioff += (lodBase - (ioff / idxBytes)) * idxBytes; // total indices of all this mesh's LODs
            }
            // Add the mega-absolute start (.x) + baseVertex (.w) to each group's per-LOD entries (the
            // lod-relative start + count were filled mesh-relative in the pre-pass above). GI groups use
            // the mesh's LOD0 base at every LOD index (they draw the whole LOD0 buffer). megaStart =
            // this LOD's mega base + the lod-relative submesh offset already stored in .y.
            for (std::uint32_t g = 0; g < numMeshGroups; ++g)
            {
                const Mesh* m = groupMesh[g];
                const std::uint32_t mo = meshSlot[m];
                const bool isStatic = (g < staticGroups);
                for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
                {
                    const UINT cl = m->ClampExplicitLod(L);
                    const size_t o = (static_cast<size_t>(g) * render::kMaxShadowLods + L) * 4u;
                    const std::uint32_t lodBase = isStatic ? meshLodIBBase[mo][cl] : meshLodIBBase[mo][0];
                    groupLodMega_[o + 0] = lodBase + groupLodMega_[o + 1]; // mega base + lod-relative start
                    groupLodMega_[o + 3] = meshBaseVertex[mo];
                }
            }
            megaVBBytes_ = voff; megaIBBytes_ = ioff;
            megaStride_ = stride0; megaIndexFormat_ = fmt0;
            megaWanted_ = (megaVBBytes_ > 0 && megaIBBytes_ > 0);
        }
        else
        {
            megaCopy_.clear();
        }
    }
}

void CasterMegaBuffer::BuildTables(const std::unordered_map<const Mesh*, std::string>& meshPath,
                                   const std::vector<const Mesh*>& groupMesh, std::uint32_t numMeshGroups,
                                   std::uint32_t numStaticGroups, const std::function<bool(std::uint32_t)>& glassOnly)
{
    tessyTables_.Build(meshPath, { .megaWanted = megaWanted_, .numMeshGroups = numMeshGroups, .numStaticGroups = numStaticGroups,
                                   .groupMesh = groupMesh, .groupLodMega = groupLodMega_, .dagBase = tessyDagBase_,
                                   .glassOnly = glassOnly });
}

void CasterMegaBuffer::UploadGroupLodRanges(Renderer* renderer, std::uint32_t numMeshGroups)
{
    // Per-(group,lod) mega ranges -> their SRV. Written LAST because BuildLayout patches
    // groupLodMega_ in place (absolute starts + base vertex). Static region 0: it only changes when
    // the caster set is rebuilt, which is when this runs.
    if (numMeshGroups > 0 &&
        render::EnsureFrameRing(renderer, groupLodMegaBuf_, groupLodMega_.size() / 4u,
                   4 * sizeof(std::uint32_t), L"ShadowGpuData.GroupLodMega"))
    {
        if (std::uint8_t* dst = groupLodMegaBuf_.Region(0))
        {
            std::memcpy(dst, groupLodMega_.data(), groupLodMega_.size() * sizeof(std::uint32_t));
        }
    }
}

void CasterMegaBuffer::Reset()
{
    megaCopy_.clear();             // mesh pointers dangle across a level unload
    tessyDagBase_.clear();         // N7: so do these
    megaWanted_ = megaReady_ = false; // the group meshes are gone; the next Rebuild frees + rebuilds the mega buffers
    tessyTables_.Reset();          // Tessy N2: the tables go with them (the GPU copies stay until replaced)
}

bool CasterMegaBuffer::EnsureMegaBuffer(Renderer* renderer, ID3D12GraphicsCommandList* cl)
{
    if (!renderer || !renderer->GetDevice() || !cl || megaBuilt_ || !megaWanted_) { return false; }
    megaBuilt_ = true; // one-shot: never re-attempt (a failed alloc: VSM runs SDSM, the atlas binds per group)
    // --mega-selftest[=<n>]: this load's buffers are refused -- every load's, or only the first n (the load after them
    // has its buffer again). Counted per load, not per buffer: both of a load's are refused or neither.
    static int s_selfTestLoads = 0;
    const bool refuseForSelfTest = render::g_megaBufferSelfTest &&
        (render::g_megaBufferSelfTestLoads == 0 || ++s_selfTestLoads <= render::g_megaBufferSelfTestLoads);

    auto makeBuf = [&](UINT bytes, GpuResource& out, const wchar_t* name) -> bool
    {
        // Reset now unregisters as well as frees — the previous ComPtr::Reset() dropped the
        // prior level's buffer while leaving its registry entry behind (measured: net 2 -> 5).
        // EnsureMegaBuffer runs GPU-idle (a load, or after UpdateForFrame's wait); the old buffer goes to the service
        // anyway (R16.9), so a caller without that wait cannot free it under a frame in flight.
        render::deferred::Retire(std::move(out), "shadow mega buffer");
        if (refuseForSelfTest)
        {
            return false; // --mega-selftest: refused where a failed allocation is
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        HRESULT hr = gpu::CreateCommittedResource(renderer->GetDevice(),
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, MemTag::ShadowGpuData, name, IID_PPV_ARGS(buf.GetAddressOf()));
        if (FAILED(hr) || !buf) { return false; }
        // Geometry is never transitioned, so it rests where it is created.
        out.Attach(renderer->Declarations(), std::move(buf), D3D12_RESOURCE_STATE_COMMON, name);
        return true;
    };
    if (!makeBuf(megaVBBytes_, megaVB_, L"ShadowGpuData.MegaVB") ||
        !makeBuf(megaIBBytes_, megaIB_, L"ShadowGpuData.MegaIB"))
    {
        megaVB_.Reset(); megaIB_.Reset();
        // An event per load: what the casters lose without it (review of wave 4, item 4: this road was silent).
        LOG_WARNING(logging::LogCategory::RenderShadow,
                    "shadow mega buffer: {:.1f} + {:.1f} MB not allocated{} -- the casters draw by mesh group: VSM falls "
                    "back to SDSM, the atlas without compaction, no Tessy",
                    static_cast<double>(megaVBBytes_) / (1024.0 * 1024.0), static_cast<double>(megaIBBytes_) / (1024.0 * 1024.0),
                    refuseForSelfTest ? " (--mega-selftest)" : "");
        return false; // MegaOffCode 2: VSM falls back to SDSM, the atlas binds per group
    }

    // Concatenate each group's mesh VB/IB into the mega buffers. This runs on the GPU-idle
    // level-load CL, where the mesh buffers (created in COMMON) + the freshly-created mega buffers
    // are all in COMMON, so the copies rely on implicit COMMON->COPY_SOURCE / COMMON->COPY_DEST
    // promotion — no barriers, and robust whether a mesh is fresh this load or a cached reuse. The
    // load CL's execute+fence (before any frame renders) is the write->read sync; the mega buffers
    // decay back to COMMON and the per-page draw's IA bind promotes them to VERTEX_/INDEX_BUFFER.
    // B3: one copy per UNIQUE mesh (submesh groups share their mesh's slice).
    UINT voff = 0, ioff = 0;
    for (const MegaCopy& mc : megaCopy_)
    {
        ID3D12Resource* vb = mc.mesh ? mc.mesh->GetVertexBufferResource() : nullptr;
        if (vb) { cl->CopyBufferRegion(megaVB_.Get(), voff, vb, 0, mc.vbBytes); }
        voff += mc.vbBytes;
        // Concatenate this mesh's LOD index buffers ([LOD0|LOD1|...]); layout in Rebuild matched this
        // order (meshLodIBBase). Each LOD IB is COMMON (Mesh::AddLod) so the copy implicitly promotes.
        for (std::uint32_t L = 0; mc.mesh && L < mc.lodCount; ++L)
        {
            ID3D12Resource* ib = mc.mesh->GetLodIndexBufferResource(L);
            const UINT bytes = mc.mesh->GetLodIndexCount(L) * 4u; // R32 indices
            if (ib && bytes > 0) { cl->CopyBufferRegion(megaIB_.Get(), ioff, ib, 0, bytes); }
            ioff += bytes;
        }
        if (mc.mesh && mc.dag) // N7: the cluster DAG's indices (COMMON, as the LOD IBs)
        {
            const UINT bytes = mc.mesh->GetDagIndexCount() * 4u;
            if (bytes > 0) { cl->CopyBufferRegion(megaIB_.Get(), ioff, mc.mesh->GetDagIndexBufferResource(), 0, bytes); }
            ioff += bytes;
        }
    }
    megaReady_ = true;
    // Tessy N2: the tables go up with the buffers they index; true tells GpuScene to make the atlas's resources.
    return tessyTables_.Upload(renderer->GetDevice(), renderer->Declarations(), cl,
                               { .ready = megaReady_, .vb = megaVB_.Get(), .vbBytes = megaVBBytes_, .ib = megaIB_.Get(), .ibBytes = megaIBBytes_ });
}
