// GpuScene: the engine's GPU scene -- the casters' instances, bounds and mesh groups, their LODs, the per-frame
// rebuild and update, the views' frustums, the descriptors. Architecture plan R8.3 split the class's definition by
// responsibility (bodies unchanged); R19 cut the parts into types of their own -- the validator
// (ShadowCullValidator.cpp), Tessy's tables and atlas (TessyClusterTables.cpp, TessyAtlas.cpp), the camera's
// indirect G-buffer (CameraIndirectGBuffer.cpp), the shadow draws (IndirectShadowDraws.cpp), the culls
// (ShadowCull.cpp) -- and R19.7 moved their binders there too, so GpuScene_Cull/_Camera/_Draw/_Tessy.cpp are gone.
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

// ---- Caster filtering + fills ----------------------------------------------

// B3: a caster object registers one caster SLOT per submesh of its mesh — the cull/args/draw
// pipeline works on (mesh, submesh-range) groups so the depth passes issue ranged draws (what
// lets Part C bind per-slot masked materials). Single-submesh meshes (every OBJ/.txt mesh)
// keep the exact pre-B3 one-slot layout.
static size_t CasterSlots(const RenderableObjectBase* obj)
{
    const RenderableObject* ro = obj ? obj->As<RenderableObject>() : nullptr;
    const Mesh* mesh = ro ? ro->GetMesh() : nullptr;
    const size_t n = mesh ? mesh->GetSubmeshCount() : 1u;
    return n > 0 ? n : 1u;
}

bool GpuScene::IsCaster(const RenderableObjectBase* obj)
{
    // Match SceneRenderQueue's visibility predicate. A visibility change changes the count seen by
    // UpdateForFrame, which rebuilds this cache before VSM or indirect draws consume it. In no-editor
    // builds ordinary level objects remain visible. GPU-instanced casters are handled separately by
    // IsGiFoldable below.
    // A mesh with Cast Shadow OFF is in the table too: the table is also the camera's indirect G-buffer, and a mesh
    // left out of it falls back to the CPU G-buffer draw (grass with its shadow switched off would cost CPU recording).
    // Its bounds carry the verdict instead (halfExtents.w = 1, FillBounds), which every shadow consumer tests --
    // shadow_cull_cs's shadow views, vsm_page_scatter_cs, the setup's brute-force fallback, the cull validator.
    // Only the switch: a type that never casts (the ocean) stays out -- its mesh would make the merged caster VB/IB
    // heterogeneous and turn VSM's single-draw page render off (measured: the per-page loop, 45 ms CPU on wind_test).
    if (!obj || !obj->IsVisible() || obj->IsGpuInstancedCaster()) { return false; }
    const RenderableObject* ro = obj->As<RenderableObject>();
    if (!ro || ro->GetMesh() == nullptr) { return false; }
    return obj->CastsShadow() || ro->ShadowSwitchedOff();
}

bool GpuScene::IsGiFoldable(const RenderableObjectBase* obj)
{
    // A GPU-instanced caster we can fold into the consolidated caster set (Step 3): it casts
    // shadow, exposes a per-instance transform SRV + non-zero instance count, and has a mesh.
    if (!obj || !obj->IsVisible() || !obj->CastsShadow() || !obj->IsGpuInstancedCaster()) { return false; }
    if (obj->GetInstanceCasterSrv().ptr == 0 || obj->GetInstanceCasterCount() == 0) { return false; }
    const RenderableObject* ro = obj->As<RenderableObject>();
    return ro && ro->GetMesh() != nullptr;
}

void GpuScene::FillInstance(const RenderableObjectBase* obj, render::InstancePerObject& out)
{
    std::memset(&out, 0, sizeof(out));
    if (!obj) { return; }

    // Instanceable casters carry the full per-instance payload; use it so the entry matches
    // the CPU-marshalled path byte-for-byte.
    if (const IInstanceable* inst = obj->As<IInstanceable>())
    {
        inst->FillInstanceData(out);
        return;
    }

    // Other casters: shadows are depth-only, so only world/prevWorld matter.
    if (const RenderableObject* ro = obj->As<RenderableObject>())
    {
        out.world = ro->GetModelMatrix().m;
        out.prevWorld = ro->GetPreviousModelMatrix().m;
        const std::uint64_t id = obj->GetEditorObjectId();
        out.objectId = id > 0xffffffffull ? 0xffffffffu : static_cast<std::uint32_t>(id);
    }
}

std::uint32_t GpuScene::MaterialSlotOf(const Mesh* mesh, size_t ordinal, size_t slotCount)
{
    // GBufferRenderable::Render's clamp: submesh -> its materialSlot, the last slot past the end.
    const std::vector<Mesh::Submesh>* subs = mesh ? &mesh->GetSubmeshes() : nullptr;
    std::uint32_t slot = (subs && ordinal < subs->size()) ? (*subs)[ordinal].materialSlot : 0u;
    if (slotCount > 0 && slot >= slotCount) { slot = static_cast<std::uint32_t>(slotCount - 1); }
    return slot;
}

void GpuScene::FillInstanceSlot(const RenderableObjectBase* obj, size_t ordinal, render::InstancePerObject& out)
{
    const GBufferRenderable* gb = obj ? obj->As<GBufferRenderable>() : nullptr;
    const RenderableObject* ro = obj ? obj->As<RenderableObject>() : nullptr;
    if (gb && ro)
    {
        std::memset(&out, 0, sizeof(out));
        gb->FillInstanceDataForSlot(out, MaterialSlotOf(ro->GetMesh(), ordinal, gb->SlotCount()));
        return;
    }
    FillInstance(obj, out);
}

// wind.hlsli WindOffset, term by term, per unit of swayAmp x gust (the offset) and of swayAmp x gust x swayFreq (the speed):
// amp = swayAmp x windStrength x (1 + kWindGroveAmp 0.25); the stiffness at its grove low (1 - kWindGroveStiff 0.2, floor
// 0.05); the bend (kWindBendSteady 1 + kWindBendOsc 0.55 x |osc| 1.5) x WindBendProfile <= 1 / stiffness, its rate 0.55 x
// d osc / dp <= 0.55 x 2.15; the leaf streaming <= kWindFoliageStream 0.9 x the bend (the leaf share <= 1); the flutter
// kWindFlutterAmp 0.15 x 1.12 at the rate kWindFlutterRate 2.7 x 1.65.
void GpuScene::NoteWindCaster(float windStrength, float trunkStiff)
{
    const float amp = std::max(windStrength, 0.0f) * 1.25f;
    const float stiffInv = 1.0f / std::max(trunkStiff * 0.8f, 0.05f);
    windOffsetK_ = std::max(windOffsetK_, amp * (1.825f * (stiffInv + 0.9f) + 0.168f));
    windSpeedK_ = std::max(windSpeedK_, amp * (0.55f * 2.15f * (stiffInv + 0.9f) + 0.15f * 2.7f * 1.65f));
}

void GpuScene::FillBounds(const RenderableObjectBase* obj, render::CasterBounds& out)
{
    std::memset(&out, 0, sizeof(out));
    if (!obj) { return; }
    const RenderableObject* ro = obj->As<RenderableObject>();
    if (!ro) { return; }

    const AABB& b = ro->GetWorldBounds();
    if (!b.IsValid()) { return; } // degenerate/absent → zeroed (cull treats as a point)

    const Math::float3 c = b.GetCenter();
    const Math::float3 e = b.GetHalfExtents();

    // DELIBERATELY not padded for the wind sway. The shadow VS does displace a swaying caster's
    // vertices beyond this static AABB (by up to ~4.7x the authored sway amplitude at the worst-case
    // gust/grove/bend stack), so in principle the per-page / per-view cull can clip a leaning frond
    // at a page edge. In practice that artifact was never observed in months of use — while the W5
    // worst-case pad (~3m/axis on wind_test) measured a permanent 2.5x on Pass_VsmPageRender GPU
    // (+1.4 ms) via caster-page coverage. Decision + numbers: docs/bug_shadow_lod_bias_perf.md.
    // If popping IS ever seen, reintroduce the pad DIRECTIONALLY (downwind XZ + small Y), not as the
    // old all-axis worst case — and bake it at level load too, or the pad hysteresis bug returns.
    out.center = DirectX::XMFLOAT4(c.x, c.y, c.z, b.GetRadius());
    // w = 1: Cast Shadow off -- in the table for the camera only (IsCaster); no shadow view takes it.
    out.halfExtents = DirectX::XMFLOAT4(e.x, e.y, e.z, obj->CastsShadow() ? 0.0f : 1.0f);
}

// Terrain chunking: bounds for ONE slot of a chunked mesh (Mesh::IsChunkedSubmeshes). Its submeshes
// tile one surface, so each gets its own world box instead of the object's — which is the whole
// point of chunking: a shadow page then rasterizes only the tiles that reach it, instead of the
// island's full LOD range once per resident page.
//
// Same conservative 8-corner transform the object bounds use (AABB::Transform), so a chunk box and
// the object box are produced by ONE piece of math; a slot with no valid box falls back to the
// object's (conservative, merely not tight).
static void FillChunkBounds(const RenderableObject* ro, size_t slot,
    const render::CasterBounds& objectBounds, render::CasterBounds& out)
{
    const Mesh* mesh = ro ? ro->GetMesh() : nullptr;
    const std::vector<AABB>* boxes = mesh ? &mesh->GetSubmeshBounds() : nullptr;
    if (!boxes || slot >= boxes->size() || !(*boxes)[slot].IsValid())
    {
        out = objectBounds;
        return;
    }
    const AABB w = (*boxes)[slot].Transform(ro->GetModelMatrix());
    if (!w.IsValid()) { out = objectBounds; return; }
    const Math::float3 c = w.GetCenter();
    const Math::float3 e = w.GetHalfExtents();
    out.center = DirectX::XMFLOAT4(c.x, c.y, c.z, w.GetRadius());
    out.halfExtents = DirectX::XMFLOAT4(e.x, e.y, e.z, objectBounds.halfExtents.w); // the object's Cast Shadow verdict
}

// ---- Public API ------------------------------------------------------------

D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::InstanceSrv(UINT frameIndex) const { return instances_.Srv(frameIndex); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::BoundsSrv(UINT frameIndex) const { return bounds_.Srv(frameIndex); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::ViewFrustumSrv(UINT frameIndex) const { return cull_.viewFrustums_.Srv(frameIndex); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::CasterGroupSrv() const { return casterGroup_.Srv(0); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::CasterMetaSrv(UINT frameIndex) const { return casterMeta_.Srv(frameIndex); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::PerGroupSrv() const { return perGroup_.Srv(0); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::GroupLodMegaSrv() const { return groupLodMegaBuf_.Srv(0); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::GroupLodOverrideSrv(UINT f) const { return groupLodOverrideBuf_.Srv(f); }
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::PerGroupVgSrv(UINT f) const { return perGroupVg_.Srv(f); }

D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::UnifiedInstanceSrv(UINT f) const
{
    return (f < render::kFrameCount) ? unifiedDescr_[f] : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::UnifiedBoundsSrv(UINT f) const
{
    return (f < render::kFrameCount) ? unifiedDescr_[render::kFrameCount + f] : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::UnifiedInstanceUav(UINT f) const
{
    return (f < render::kFrameCount) ? unifiedDescr_[2 * render::kFrameCount + f] : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::UnifiedBoundsUav(UINT f) const
{
    return (f < render::kFrameCount) ? unifiedDescr_[3 * render::kFrameCount + f] : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

// Per-caster shadow LOD (Unreal's per-primitive rule, transcribed): every caster SLOT gets the LOD
// its RECEIVER draws this frame, and the VSM scatter buckets each instance into a virtual draw
// group by it. Runs every frame; no rebuild. Two transports are refreshed here:
//   casterLod_          one byte per caster slot (bit 7 = chunk EXACT) -> vsm_page_scatter_cs
//   groupLodOverride_   per-group chunk EXACT only -> the setup shader's BRUTE-FORCE fallback and
//                       nothing else (per-group is representable there because a chunk group has
//                       exactly one instance)
//
// The receiver LOD is computed FRESH from the camera rather than read from cameraLod_: SelectLod
// only runs over VISIBLE buckets, so an off-screen instance's stored LOD is stale — and a stale
// value here is not cosmetic. The tent repro (2026-08-25): both tents boot at LOD0, the far one
// gets its real coarse LOD the first time the camera sweeps across it, and from then on any
// per-GROUP answer was poisoned for the near tent. Fresh per-instance math has no such state.
void GpuScene::RefreshCasterLods(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    const Math::float3& cameraPos, bool cameraOcclusionValid, std::uint64_t frameNumber)
{
    cull_.lastCameraPos_ = DirectX::XMFLOAT3(cameraPos.x, cameraPos.y, cameraPos.z);
    groupLodOverride_.assign(std::max<size_t>(numMeshGroups_, 1), -1);
    // count_ includes the GI tail. The default is EXACT LOD0, not plain 0: a GI group only has
    // LOD0 geometry registered (its GroupLodMega rows past lod 0 are empty), so letting the
    // scatter's max(lod, viewLod) push a GI instance into a lod>0 bucket would drop it from
    // every far clipmap. The static walk below overwrites its own slots.
    casterLod_.assign(std::max<std::uint32_t>(count_, 1u), render::kCasterLodExactBit);

    // S4: this frame's camera flags + crossfade per caster -- zero on a frame the indirect G-buffer does not run, so the
    // cull emits nothing for the camera.
    casterCamCpu_.assign(casterLod_.size(), 0u);
    casterFadeCpu_.assign(casterLod_.size(), 0.0f);

    // Walk objects EXACTLY like Rebuild does — the caster slot cursor is the mapping. UpdateForFrame
    // rebuilds on any caster-count change before this runs, so the orders agree; the bounds guard
    // below is for the one frame a mismatch could slip through, not a supported state.
    // ONE walk for the LOD table and the camera flags (2026-11-03): they were two passes over every object of the scene
    // with the same caster test, slot count and mesh lookup -- 0.40 + 0.11 ms of the render thread's Debug frame on
    // wind_test.
    std::optional<Profiler::ScopedCpu> walkScope(std::in_place, ProfilerScopes::kRefreshCasterLodsWalk);
    std::uint32_t idx = 0;
    for (const auto& objPtr : objects)
    {
        const RenderableObjectBase* obj = objPtr.get();
        if (!IsCaster(obj)) { continue; }
        const std::uint32_t slots = static_cast<std::uint32_t>(CasterSlots(obj));
        if (idx + slots > casterLod_.size()) { break; }
        const RenderableObject* ro = obj->As<RenderableObject>();
        const Mesh* mesh = ro ? ro->GetMesh() : nullptr;
        if (!mesh) { idx += slots; continue; }

        const bool chunked = mesh->IsChunkedSubmeshes();
        if (chunked)
        {
            const std::vector<std::uint8_t>& lods = ro->ChunkCameraLods();
            const auto it = meshFirstGroup_.find(mesh);
            for (std::uint32_t s = 0; s < slots; ++s)
            {
                const unsigned int lod =
                    mesh->ClampExplicitLod(s < lods.size() ? lods[s] : 0u);
                casterLod_[idx + s] = lod | render::kCasterLodExactBit;
                if (it != meshFirstGroup_.end() && it->second + s < groupLodOverride_.size())
                {
                    groupLodOverride_[it->second + s] = static_cast<std::int32_t>(lod);
                }
            }
        }
        else
        {
            const unsigned int lod = mesh->ClampExplicitLod(
                render::EffectiveDrawLod(ro->ComputeReceiverLodTier(cameraPos)));
            for (std::uint32_t s = 0; s < slots; ++s) { casterLod_[idx + s] = lod; }
        }

        // Candidates: eligible AND kept by the camera's CPU frustum cull this frame. The
        // rest carry stale verdicts and would only cost an empty ExecuteIndirect per group
        // (measured: the wall camera at K=4 issued ~all 448 groups for 7 visible objects).
        if (camGbuf_.gbufferIndirectFrame_ && obj->GBufferIndirect() && obj->CameraVisibleAt(frameNumber))
        {
            const bool occluded = cameraOcclusionValid && obj->CameraOccluded();
            const std::vector<std::uint8_t>& mask = ro->ChunkCameraVisible();
            // The CPU path's crossfade rule (RenderableObject::Render): never for a chunked
            // mesh, only when a next tier exists. Buckets stop at kMaxShadowLods.
            const unsigned int lod = casterLod_[idx] & render::kCasterLodMask;
            const float fadeWeight = ro->GetCameraLodFade();
            const bool fading = !chunked && fadeWeight > 0.0f && (lod + 1u) < mesh->GetLodCount() &&
                                (lod + 1u) < render::kMaxShadowLods;
            for (std::uint32_t s = 0; s < slots; ++s)
            {
                // A chunk's mask is its frustum AND occlusion verdict (S1 + S3a); a whole
                // object takes the history's verdict.
                const bool skip = chunked ? (s < mask.size() && mask[s] == 0u) : occluded;
                casterCamCpu_[idx + s] = 1u | (skip ? 2u : 0u);
                casterFadeCpu_[idx + s] = fading ? fadeWeight : 0.0f;
            }
        }
        idx += slots;
    }
    walkScope.reset();
    // Change detection for the page cache: any LOD move invalidates cached pages (they hold
    // the old geometry). Rebuild resizes the table, which reads as a change — correct, a new
    // caster set must flush too.
    std::optional<Profiler::ScopedCpu> uploadScope(std::in_place, ProfilerScopes::kRefreshCasterLodsUpload);
    if (casterLodPrev_ != casterLod_)
    {
        casterLodsChanged_ = true;
        casterLodPrev_ = casterLod_;
    }
    UploadCasterLods(renderer);
    uploadScope.reset();
    CPU_SCOPE(ProfilerScopes::kRefreshCasterLodsGroups);
    RefreshVirtualGroups(renderer);
}

// S3.6: bucket every caster into its VIRTUAL group (real group * kMaxShadowLods + receiver LOD) and
// publish this frame's per-bucket visible-list bases. Done on the CPU because both inputs already
// live here, and because the bucket is VIEW-INDEPENDENT: the caster LOD comes from the receiver, so
// unlike the VSM scatter there is nothing per-view to decide. The prefix sum still totals count_,
// which is why the visible list does NOT grow -- each caster occupies exactly one slot per view.
void GpuScene::RefreshVirtualGroups(Renderer* renderer)
{
    if (!renderer || numVirtualGroups_ == 0) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }

    draws_.vgCasterCount_.assign(numVirtualGroups_, 0u);
    const std::uint32_t n = std::min<std::uint32_t>(count_,
        static_cast<std::uint32_t>(std::min(casterGroupCpu_.size(), casterLod_.size())));
    for (std::uint32_t c = 0; c < n; ++c)
    {
        const std::uint32_t g = casterGroupCpu_[c];
        if (g >= numMeshGroups_) { continue; }
        const std::uint32_t lod = casterLod_[c] & render::kCasterLodMask;
        const std::uint32_t vg = g * render::kMaxShadowLods +
            (lod < render::kMaxShadowLods ? lod : render::kMaxShadowLods - 1u);
        ++draws_.vgCasterCount_[vg];
    }

    if (!EnsureRing(renderer, perGroupVg_, numVirtualGroups_, 4 * sizeof(std::uint32_t),
                    L"ShadowGpuData.PerGroupVg"))
    {
        return;
    }
    auto* dst = reinterpret_cast<std::uint32_t*>(perGroupVg_.Region(f));
    if (!dst) { return; }
    std::uint32_t base = 0;
    for (std::uint32_t vg = 0; vg < numVirtualGroups_; ++vg)
    {
        // Ranges are STATIC per (group, lod) -- groupLodMega_ already carries them, mesh-IB-relative:
        // [.1] = start within that LOD's own index buffer, [.2] = index count.
        const size_t o = static_cast<size_t>(vg) * 4u;
        const std::uint32_t count = (o + 2 < groupLodMega_.size()) ? groupLodMega_[o + 2] : 0u;
        const std::uint32_t start = (o + 1 < groupLodMega_.size()) ? groupLodMega_[o + 1] : 0u;
        dst[vg * 4 + 0] = base;
        dst[vg * 4 + 1] = count;
        dst[vg * 4 + 2] = start;
        dst[vg * 4 + 3] = draws_.vgCasterCount_[vg];
        base += draws_.vgCasterCount_[vg];
    }

    // S4: the camera's buckets -- eligible, unskipped casters; a crossfading one in its own tier
    // AND the next (two visible-list slots). Its own base table, so the shadow views' slices
    // (which the VSM per-page cull also reads) never learn about the second slot.
    camGbuf_.vgCamCount_.assign(numVirtualGroups_, 0u);
    camGbuf_.camListCount_ = 0;
    if (!camGbuf_.gbufferIndirectFrame_) { return; }
    const std::uint32_t nc = std::min<std::uint32_t>(n, static_cast<std::uint32_t>(std::min(casterCamCpu_.size(), casterFadeCpu_.size())));
    for (std::uint32_t c = 0; c < nc; ++c)
    {
        if ((casterCamCpu_[c] & 3u) != 1u) { continue; }
        const std::uint32_t g = casterGroupCpu_[c];
        if (g >= numMeshGroups_) { continue; }
        const std::uint32_t lod = casterLod_[c] & render::kCasterLodMask;
        const std::uint32_t vg = g * render::kMaxShadowLods +
            (lod < render::kMaxShadowLods ? lod : render::kMaxShadowLods - 1u);
        ++camGbuf_.vgCamCount_[vg];
        ++camGbuf_.camListCount_;
        if (casterFadeCpu_[c] > 0.0f && (lod + 1u) < render::kMaxShadowLods)
        {
            ++camGbuf_.vgCamCount_[vg + 1u];
            ++camGbuf_.camListCount_;
        }
    }
    if (!EnsureRing(renderer, camGbuf_.perGroupVgCam_, numVirtualGroups_, 4 * sizeof(std::uint32_t),
                    L"ShadowGpuData.PerGroupVgCam"))
    {
        return;
    }
    auto* cam = reinterpret_cast<std::uint32_t*>(camGbuf_.perGroupVgCam_.Region(f));
    if (!cam) { return; }
    std::uint32_t camBase = 0;
    for (std::uint32_t vg = 0; vg < numVirtualGroups_; ++vg)
    {
        // The ranges from groupLodMega_ again, never read back from `dst`: it is write-combined upload memory, and
        // reading it back cost ~0.13 ms a frame on wind_test.
        const size_t o = static_cast<size_t>(vg) * 4u;
        cam[vg * 4 + 0] = camBase;
        cam[vg * 4 + 1] = (o + 2 < groupLodMega_.size()) ? groupLodMega_[o + 2] : 0u;
        cam[vg * 4 + 2] = (o + 1 < groupLodMega_.size()) ? groupLodMega_[o + 1] : 0u;
        cam[vg * 4 + 3] = camGbuf_.vgCamCount_[vg];
        camBase += camGbuf_.vgCamCount_[vg];
    }
}

// The override table's home is a PER-FRAME ring region: it is rewritten every frame, so writing it
// into region f is the same WAR discipline the instance/bounds rings use. Sized by numMeshGroups_,
// which is what took the group cap off this table.
void GpuScene::CollectLocalMovables()
{
    localMovables_.clear();
    localMovableGi_ = count_ > staticCount_;
    const std::uint32_t n = std::min<std::uint32_t>(staticCount_, static_cast<std::uint32_t>(cpuBounds_.size()));
    for (std::uint32_t i = 0; i < n; ++i)
    {
        // UploadCasterLods' "movable" without the wind: IsDynamicCaster, or moved within kFrameCount + 1 frames. A caster
        // with its shadow off (halfExtents.w = 1) casts into no light.
        const bool flagged = i < cpuCasterMeta_.size() && (cpuCasterMeta_[i] & 1u) != 0u;
        const bool moved = i < pending_.size() && pending_[i] > 0;
        if ((flagged || moved) && cpuBounds_[i].halfExtents.w == 0.0f) { localMovables_.push_back(i); }
    }
}

bool GpuScene::LocalMovableTouches(const Math::float3& centre, float radius) const
{
    if (localMovableGi_) { return true; }
    for (const std::uint32_t i : localMovables_)
    {
        const render::CasterBounds& b = cpuBounds_[i];
        const float dx = std::max(std::abs(centre.x - b.center.x) - b.halfExtents.x, 0.0f);
        const float dy = std::max(std::abs(centre.y - b.center.y) - b.halfExtents.y, 0.0f);
        const float dz = std::max(std::abs(centre.z - b.center.z) - b.halfExtents.z, 0.0f);
        if (dx * dx + dy * dy + dz * dz <= radius * radius) { return true; }
    }
    return false;
}

void GpuScene::UploadCasterLods(Renderer* renderer)
{
    if (!renderer || groupLodOverride_.empty()) { return; }
    if (!EnsureRing(renderer, groupLodOverrideBuf_, groupLodOverride_.size(),
                    sizeof(std::int32_t), L"ShadowGpuData.GroupLodOverride"))
    {
        return;
    }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }
    if (std::uint8_t* dst = groupLodOverrideBuf_.Region(f))
    {
        std::memcpy(dst, groupLodOverride_.data(), groupLodOverride_.size() * sizeof(std::int32_t));
    }
    // The per-instance table rides its own ring with the same WAR discipline.
    if (casterLod_.empty() ||
        !EnsureRing(renderer, casterLodBuf_, casterLod_.size(),
                    sizeof(std::uint32_t), L"ShadowGpuData.CasterLod"))
    {
        return;
    }
    if (std::uint8_t* dst = casterLodBuf_.Region(f))
    {
        // Local-light plan S7: bit kCasterLocalDynamicBit of the UPLOADED copy (never casterLod_: its compare against
        // last frame is the LOD-change signal that re-renders VSM) = movable for the local shadow cache -- GI, an
        // IsDynamicCaster object, one that moved within kFrameCount + 1 frames (pending_); one that sways in the wind
        // (UE: Movable, or a WPO material with r.Shadow.CacheWPOPrimitives 0) carries kCasterLocalWindBit instead, movable
        // only for the lights inside render::g_localShadowWindRange. Every caster that changes side changes
        // the static set, so the cached pictures go stale: a move invalidates on its first frame (the old position is
        // baked in) and again when it settles (it has to be baked in at the new one).
        // Built in CPU memory and copied ONCE: the ring region is write-combined upload memory, and setting the bit
        // there (`|=` reads it back, uncached) cost 0.33 ms a frame on wind_test -- the main thread's unscoped hole
        // between Scene::PrepareViews and the graph (owner's trace, 2026-10-21).
        casterLodUpload_.assign(casterLod_.begin(), casterLod_.end());
        std::uint32_t* lods = casterLodUpload_.data();
        const std::uint32_t n = static_cast<std::uint32_t>(casterLod_.size());
        if (localDynamicPrev_.size() != n) { localDynamicPrev_.assign(n, 0u); ++localStaticVersion_; }
        bool changed = false;
        std::uint32_t movable = 0, gi = 0, flagged = 0, moved = 0, windy = 0;
        for (std::uint32_t i = 0; i < n; ++i)
        {
            const bool isGi = i >= staticCount_;
            const bool isFlagged = i < cpuCasterMeta_.size() && (cpuCasterMeta_[i] & 1u) != 0u;
            const bool isMoved = i < pending_.size() && pending_[i] > 0;
            const bool isWindy = !render::g_localShadowCacheWind && i < casterWindy_.size() && casterWindy_[i] != 0u;
            const bool dyn = isGi || isFlagged || isMoved;
            // render::g_localShadowWindRange: a caster that is movable only for its sway is static for the lights past
            // the range (shadow_cull_cs reads the view's verdict), so it keeps its own bit.
            if (dyn) { lods[i] |= render::kCasterLocalDynamicBit; }
            else if (isWindy) { lods[i] |= render::kCasterLocalWindBit; }
            // Either static set changes when a caster changes class: 0 static, 1 wind only, 2 movable.
            const std::uint8_t d = dyn ? 2u : (isWindy ? 1u : 0u);
            if (localDynamicPrev_[i] != d) { localDynamicPrev_[i] = d; changed = true; }
            movable += d != 0u ? 1u : 0u;
            gi += isGi ? 1u : 0u;
            flagged += isFlagged ? 1u : 0u;
            moved += isMoved ? 1u : 0u;
            windy += isWindy ? 1u : 0u;
        }
        std::memcpy(dst, lods, static_cast<size_t>(n) * sizeof(std::uint32_t));
        if (changed)
        {
            ++localStaticVersion_;
            LOG_DEBUG_ONCE_PER_MESSAGE(logging::LogCategory::RenderShadow,
                "local shadow cache: {} of {} casters movable (GI {}, IsDynamicCaster {}, moved {}, wind {})",
                movable, n, gi, flagged, moved, windy);
        }
        // Tessy N7e: the lamps' atlases cut the cluster DAG (tessy.lod) at tessy.lodShadowTexels -- a change of either
        // draws other geometry into every cached static picture.
        const float atlasDagKey = (tessy::g_enabled && tessy::g_atlas && tessy::g_lod && tessyTables_.DagGroups() > 0u)
                                      ? std::max(tessy::g_lodShadowTexels, 0.01f) : 0.0f;
        if (atlasDagKey != atlasDagKey_)
        {
            atlasDagKey_ = atlasDagKey;
            ++localStaticVersion_;
        }
    }
    // S4: the camera flags + crossfade tables, same ring discipline (rewritten every frame).
    if (!casterCamCpu_.empty() &&
        EnsureRing(renderer, casterCam_, casterCamCpu_.size(), sizeof(std::uint32_t), L"ShadowGpuData.CasterCam"))
    {
        if (std::uint8_t* dst = casterCam_.Region(f))
        {
            std::memcpy(dst, casterCamCpu_.data(), casterCamCpu_.size() * sizeof(std::uint32_t));
        }
    }
    if (!casterFadeCpu_.empty() &&
        EnsureRing(renderer, casterFade_, casterFadeCpu_.size(), sizeof(float), L"ShadowGpuData.CasterFade"))
    {
        if (std::uint8_t* dst = casterFade_.Region(f))
        {
            std::memcpy(dst, casterFadeCpu_.data(), casterFadeCpu_.size() * sizeof(float));
        }
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::CasterLodSrv(UINT f) const { return casterLodBuf_.Srv(f); }

// ---- S5: the camera's two-pass HZB occlusion ---------------------------------------------------

// ---- S4: the camera's indirect G-buffer -------------------------------------------------------

bool GpuScene::IsGiIndirectActive() const
{
    return render::g_giIndirectShadowsEnabled && !giCasters_.empty() &&
           cull_.giScatterMat_ && cull_.giScatterMat_->GetPipelineState();
}
bool GpuScene::IsGiFoldedActive(const RenderableObjectBase* obj) const
{
    if (!obj || !IsGiIndirectActive()) { return false; }
    for (const GiCaster& gc : giCasters_) { if (gc.obj == obj) { return true; } }
    return false;
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::InstanceReadSrv(UINT f) const
{
    const D3D12_CPU_DESCRIPTOR_HANDLE u = UnifiedInstanceSrv(f);
    return u.ptr != 0 ? u : instances_.Srv(f);
}
D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::BoundsReadSrv(UINT f) const
{
    const D3D12_CPU_DESCRIPTOR_HANDLE u = UnifiedBoundsSrv(f);
    return u.ptr != 0 ? u : bounds_.Srv(f);
}

int GpuScene::ClipmapTierShift()
{
    // Level 0's receivers lie within 2^(first + 1 - bias) cm of the camera (vsm_page_request_cs.hlsl MarkClipmap).
    const float outerM = std::exp2(static_cast<float>(vsm::g_clipmapFirstLevel + 1) - vsm::g_clipmapFrameBias) * 0.01f;
    return static_cast<int>(std::lround(std::log2(outerM / 4.0f)));
}

void GpuScene::Rebuild(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, bool sameGeometry)
{
    if (!renderer) { return; }
    ++draws_.drawTablesGeneration_; // the shadow views' staged tables name what this replaces
    // Scoped because a rebuild is never just its own cost: it resizes casterLod_, which reads as a
    // LOD change, which sets VSM forceAll -- a full page-pool re-render. In a trace that lands in
    // Pass_VsmPageRender, nowhere near here, so without this scope the cause is invisible.
    CPU_SCOPE(ProfilerScopes::kShadowCastersRebuild);

    // Snapshot the shadow LOD curve this build baked into the per-view LOD tables
    // (viewLod_/perViewGroup_/groupLodMega_). Scene compares both knobs to the live globals and
    // re-Rebuilds on a change.
    builtShadowLod_ = render::g_shadowLodBias;
    builtShadowLodBiasNearTier_ = render::g_shadowLodBiasNearTier;
    builtShadowLodTierStride_ = render::ShadowLodTierStride();
    builtClipmapTierShift_ = ClipmapTierShift();

    size_t casterCount = 0;
    for (const auto& obj : objects)
    {
        if (IsCaster(obj.get())) { casterCount += CasterSlots(obj.get()); }
    }

    if (!EnsureRing(renderer, instances_, casterCount, sizeof(render::InstancePerObject), L"ShadowGpuData.Instances") ||
        !EnsureRing(renderer, bounds_, casterCount, sizeof(render::CasterBounds), L"ShadowGpuData.Bounds"))
    {
        count_ = 0;
        cpuInstances_.clear();
        cpuBounds_.clear();
        pending_.clear();
        return;
    }

    staticCount_ = static_cast<std::uint32_t>(casterCount);
    cpuInstances_.assign(casterCount, render::InstancePerObject{});
    cpuBounds_.assign(casterCount, render::CasterBounds{});
    pending_.assign(casterCount, 0);
    // The material-content version each caster's mirror was last filled from. Rebuild fills every
    // record below, so seeding these from the objects happens there; 0 here only sizes the array.
    cpuMaterialVersion_.assign(casterCount, 0u);
    CasterSet cs; // R19.6b: what the caster stages hand each other
    CollectStaticCasters_(objects, casterCount, cs); // (1)

    FoldGiCasters_(objects, casterCount, cs); // (2)

    BuildGroupTables_(renderer, casterCount, cs); // (3)-(4): group meshes, ranges, per-view LOD, the static uploads, the masks

    BuildMegaLayout_(cs.staticGroups); // R19.6b: the mega layout (Tessy's tables need its starts)
    // Tessy N2: needs the mega-absolute starts the block above wrote.
    tessyTables_.Build(cs.meshPath, { .megaWanted = megaWanted_, .numMeshGroups = numMeshGroups_, .numStaticGroups = numStaticGroups_,
                                   .groupMesh = groupMesh_, .groupLodMega = groupLodMega_, .dagBase = tessyDagBase_,
                                   .glassOnly = [this](std::uint32_t g) { return g < groupGbuf_.size() && groupGbuf_[g].glassOnly; } });

    // Per-(group,lod) mega ranges -> their SRV. Written LAST because the mega block above patches
    // groupLodMega_ in place (absolute starts + base vertex). Static region 0: it only changes when
    // the caster set is rebuilt, which is when this runs.
    if (numMeshGroups_ > 0 &&
        EnsureRing(renderer, groupLodMegaBuf_, groupLodMega_.size() / 4u,
                   4 * sizeof(std::uint32_t), L"ShadowGpuData.GroupLodMega"))
    {
        if (std::uint8_t* dst = groupLodMegaBuf_.Region(0))
        {
            std::memcpy(dst, groupLodMega_.data(), groupLodMega_.size() * sizeof(std::uint32_t));
        }
    }
    // The LOD tables are per-frame, but they must be VALID before the first RefreshCasterLods of
    // the new caster set — a rebuild can land between two frames' refreshes. Neutral defaults:
    // no chunk override, every caster at LOD0 (never coarser than any receiver for one frame).
    groupLodOverride_.assign(std::max<size_t>(numMeshGroups_, 1), -1);
    casterLod_.assign(std::max<std::uint32_t>(count_, 1u), render::kCasterLodExactBit); // EXACT LOD0 (see RefreshCasterLods)
    UploadCasterLods(renderer);

    // Prime ALL ring regions — after this a static scene re-uploads nothing.
    if (casterCount > 0)
    {
        for (UINT f = 0; f < render::kFrameCount; ++f)
        {
            std::memcpy(instances_.Region(f), cpuInstances_.data(), casterCount * sizeof(render::InstancePerObject));
            std::memcpy(bounds_.Region(f), cpuBounds_.data(), casterCount * sizeof(render::CasterBounds));
        }
    }

    AllocateFrameBuffers_(renderer); // R19.6b: the cull's, the camera's and the unified buffers, their descriptors
    validator_.Restart(); // re-validate after a caster-set change
    // S7: a new caster set -- every cached local-light picture is stale. Not after a capacity-only rebuild: the casters
    // draw what they drew, and the Lamps' capacity growth (two doublings while the camera turned) refilled every light.
    if (!sameGeometry) { ++localStaticVersion_; }
    // ...and every cached VSM page (ComputePageRenderDecisions: forceAll once). It used to follow from the caster-LOD
    // table changing size, but a Cast Shadow switch keeps the mesh in the table (IsCaster) and only flips its bounds'
    // verdict: the pages it should now darken -- or stop darkening -- would stay as cached.
    casterLodsChanged_ = true;

    constexpr std::uint32_t kMaxGroups = vsm::kMaxMeshGroups; // the log line's "cast from local lights"
    char buf[352];
    std::snprintf(buf, sizeof(buf),
        "[ShadowGpuData] rebuilt: %u casters (%u static + %u GI in %zu objs%s), %u mesh-groups "
        "(%u chunked of %u meshes; %u cast from local lights); %.2f KB instance + %.2f KB bounds x%u regions.\n",
        count_, staticCount_, count_ - staticCount_, giCasters_.size(),
        cs.giCapped ? ", CAPPED" : "", numMeshGroups_, cs.chunkedMeshes, static_cast<std::uint32_t>(cs.meshToGroup.size()),
        // NOT a cap on the group count any more (directional shadows have none) — it is how many
        // groups the local-light per-page cull can still address. Printing it as "cap N" read like a
        // hard limit the moment a level went past it.
        (numMeshGroups_ < kMaxGroups) ? numMeshGroups_ : kMaxGroups,
        (instances_.capacity * sizeof(render::InstancePerObject)) / 1024.0,
        (bounds_.capacity * sizeof(render::CasterBounds)) / 1024.0,
        render::kFrameCount);
    // The group count is the number this whole feature is capped by (VSM_MAX_SETUP_GROUPS), so a
    // re-bake's effect on the caster set can be READ (session log) rather than assumed.
    logging::WriteRaw(logging::LogLevel::Info, logging::LogCategory::RenderShadow, buf);
    logFramesRemaining_ = 5;
}

// R19.6b: Rebuild's stage (1) -- the STATIC casters: per-caster records, mesh groups (first-seen), the groups' G-buffer
// identity and shadow mask. Body unchanged but for its locals, which are `cs`'s now.
void GpuScene::CollectStaticCasters_(const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, size_t casterCount,
                                     CasterSet& cs)
{
    // S4: eligibility is re-decided below for every object in the registry; everything else (a
    // non-caster, a GI object, an object that just stopped casting) must read as CPU-drawn.
    casterEligible_.assign(casterCount, 0u);
    for (const auto& o : objects) { if (o) { o->SetGBufferIndirect(false); } }

    // (1) STATIC casters: fill per-caster data + assign mesh-groups (the cull groups draws by mesh,
    // so the indirect arg/count buffers are sized per (view, mesh-group)). B3: one caster SLOT per
    // (object, submesh) and one group per (mesh, submesh) — a mesh's groups are allocated
    // contiguously first-seen, so group(mesh, s) = cs.meshToGroup[mesh] + s. All of an object's slots
    // share its instance data/bounds (per-submesh bounds are a future refinement).
    cs.casterMesh.assign(casterCount, nullptr);
    cs.casterSub.assign(casterCount, 0u);      // submesh ordinal within cs.casterMesh
    cs.staticDynamic.assign(casterCount, 0u); // per static caster: IsDynamicCaster (VSM page-cache invalidation)
    // Local-light plan S7: per caster, the object sways in the wind (its BASE strength -- the distance fade would flip a
    // caster at the fade radius between static and movable as the camera moves, and every flip empties the cache).
    casterWindy_.assign(casterCount, 0u);
    // C2: per-group shadow-mask table, filled when a mesh is FIRST seen — the first object using
    // a (mesh, slot) defines the group's mask (an object overriding a shared mesh's slot keeps
    // the first object's shadow mask; same shared-mesh semantics as the mega buffer / RT BLAS).
    std::vector<DirectX::XMUINT2>& groupMaskCpu = draws_.groupMaskCpu_; // per group: {albedo slot (~0 = opaque), asuint(cutoff)}
    groupMaskCpu.clear();
    draws_.groupMaskMd_.clear(); // A6: the masked groups' MaterialData, for the per-frame bindless refresh
    draws_.maskedGroupCount_ = 0;
    draws_.maskedAlbedoSrvs_.fill({});
    draws_.maskedAlbedoCount_ = 0;
    hasWindCasters_ = false; // W5: recomputed below over the static set + the folded GI objects
    windSpeedK_ = 0.0f;
    windOffsetK_ = 0.0f;
    std::uint32_t nextGroup = 0;
    size_t idx = 0;
    for (const auto& objPtr : objects)
    {
        RenderableObjectBase* obj = objPtr.get();
        if (!IsCaster(obj)) { continue; }
        const RenderableObject* ro = obj->As<RenderableObject>();
        const Mesh* mesh = ro ? ro->GetMesh() : nullptr; // non-null: IsCaster requires it
        const size_t slots = CasterSlots(obj);
        if (mesh && cs.meshToGroup.find(mesh) == cs.meshToGroup.end())
        {
            cs.meshToGroup.emplace(mesh, nextGroup);
            cs.meshPath.emplace(mesh, ro ? ro->GetGeometryPath() : std::string()); // Tessy N2: named when it has no clusters
            if (mesh->IsChunkedSubmeshes()) { ++cs.chunkedMeshes; }
            GBufferRenderable* gb = obj->As<GBufferRenderable>();
            for (size_t s = 0; s < slots; ++s)
            {
                // S4: the group's G-buffer identity = this FIRST object's material slot for the
                // submesh (textures + surface params) and its indirect PSO.
                {
                    GroupGbuf gg{};
                    if (gb)
                    {
                        const std::uint32_t slot = MaterialSlotOf(mesh, s, gb->SlotCount());
                        gg.md = gb->GetMaterialDataForSlot(slot);
                        gg.mat = gb->IndirectGraphicsMaterialForSlot(slot); // null for a glass-only slot
                        // Glass with no opaque texel (GBufferRenderable::SlotIsGlassOnly): the group draws
                        // nothing anywhere -- its index count is zeroed below for the camera and every
                        // shadow view; the slot's glass is drawn by Main_Translucent.
                        gg.glassOnly = gb->SlotIsGlassOnly(slot);
                    }
                    cs.groupGbuf.push_back(gg);
                }
                DirectX::XMUINT2 gm{ 0xFFFFFFFFu, 0u };
                const MaterialData* md = gb ? gb->GetMaterialDataForSlot(s) : nullptr;
                const MaterialData* maskMd = nullptr;
                if (md && md->alphaMask && md->hasAlbedo)
                {
                    // A6: the bindless masked PSO reads the albedo by heap index, refreshed per
                    // frame from maskMd (RefreshGroupMaskForFrame) -- no cap. The table PSO keeps
                    // the 16-slot cap below.
                    maskMd = md;
                    ++draws_.maskedGroupCount_;
                    const float cutoff = md->ShadowAlphaCutoff(); // a glass split's is raised: dithered glass texels
                    std::memcpy(&gm.y, &cutoff, sizeof(gm.y));
                    if (draws_.maskedAlbedoCount_ < kMaxMaskedGroups)
                    {
                        draws_.maskedAlbedoSrvs_[draws_.maskedAlbedoCount_] = md->albedo.GetSRVCPU();
                        gm.x = draws_.maskedAlbedoCount_++;
                    }
                    else
                    {
                        cs.maskedOverflow = true; // over the t3 table cap -> this group casts solid
                    }
                }
                groupMaskCpu.push_back(gm);
                draws_.groupMaskMd_.push_back(maskMd);
            }
            nextGroup += static_cast<std::uint32_t>(slots);
        }
        render::InstancePerObject inst{};
        render::CasterBounds bnd{};
        const GBufferRenderable* gbFoliage = obj->As<GBufferRenderable>();
        FillInstance(obj, inst);
        FillBounds(obj, bnd);
        // W5: a wind caster animates in the VERTEX shader — its transform never changes, so the
        // mover-based "nothing changed" tests would freeze its shadow. Remember that we have one.
        // Only a mesh that CASTS: grass with its shadow switched off must not keep VSM redrawing for the wind.
        if (inst.windStrength > 0.0f && obj->CastsShadow())
        {
            hasWindCasters_ = true;
            NoteWindCaster(inst.windStrength, inst.windTrunkStiff);
        }
        const std::uint32_t dyn = obj->IsDynamicCaster() ? 1u : 0u;
        const bool chunked = mesh && mesh->IsChunkedSubmeshes();
        // S4: the object draws through the indirect G-buffer when EVERY submesh's slot has the
        // indirect PSO and the same MaterialData as the group's first object -- otherwise a
        // second object overriding a shared mesh's material would draw with the first one's
        // textures. All-or-nothing per object, so the CPU tail and the indirect pass never split
        // one object between them.
        bool eligible = gbFoliage != nullptr && mesh != nullptr;
        if (eligible)
        {
            const std::uint32_t g0 = cs.meshToGroup[mesh];
            for (size_t s = 0; s < slots && eligible; ++s)
            {
                const std::uint32_t slot = MaterialSlotOf(mesh, s, gbFoliage->SlotCount());
                const GroupGbuf& gg = cs.groupGbuf[g0 + s];
                if (gbFoliage->SlotIsGlassOnly(slot))
                {
                    eligible = gg.glassOnly; // nothing to draw, as long as the group draws nothing too
                    continue;
                }
                Material* mat = gbFoliage->IndirectGraphicsMaterialForSlot(slot);
                eligible = mat != nullptr && mat == gg.mat && gbFoliage->GetMaterialDataForSlot(slot) == gg.md;
            }
        }
        obj->SetGBufferIndirect(eligible);
        for (size_t s = 0; s < slots; ++s)
        {
            // S4: each caster id is one submesh, and since S4 its record carries THAT submesh's
            // slot params (the shadow VS reads world/wind only, so the shadow path is unchanged;
            // the per-slot foliage weight the shadow VS does read is the slot's, as before).
            FillInstanceSlot(obj, s, cpuInstances_[idx]);
            // The rebuild primes EVERY ring region from this record, so a record carrying motion
            // (prev != world: the object moved on the last sync -- dragged, then Ctrl+D) would put
            // that motion into all of them for good. Give it the same settle window a mover gets
            // in UpdateForFrame, and the refills converge prev onto world in every region.
            if (std::memcmp(&cpuInstances_[idx].world, &cpuInstances_[idx].prevWorld,
                    sizeof(cpuInstances_[idx].world)) != 0)
            {
                pending_[idx] = static_cast<std::uint8_t>(render::kFrameCount + 1);
            }
            cpuBounds_[idx] = bnd;
            if (chunked) { FillChunkBounds(ro, s, bnd, cpuBounds_[idx]); }
            // Seed the version this record was filled from, or the first UpdateForFrame after any
            // rebuild would see a mismatch on EVERY caster and re-fill the whole scene once.
            if (idx < cpuMaterialVersion_.size())
            {
                const GBufferRenderable* gbVer = obj->As<GBufferRenderable>();
                cpuMaterialVersion_[idx] = gbVer ? gbVer->MaterialContentVersion() : 0u;
            }
            cs.casterMesh[idx] = mesh;
            cs.casterSub[idx] = static_cast<std::uint32_t>(s);
            cs.staticDynamic[idx] = dyn;
            casterWindy_[idx] = (gbFoliage && gbFoliage->GetWindStrength() > 0.0f) ? 1u : 0u; // S7
            casterEligible_[idx] = eligible ? 1u : 0u;
            ++idx;
        }
    }
    cs.staticGroups = nextGroup;
    // Chunked-terrain LOD: keep the mesh -> first-group mapping so the per-frame override refresh
    // (RefreshChunkGroupLods) can address a chunk's group without re-deriving the layout.
    meshFirstGroup_ = cs.meshToGroup;
}

// R19.6b: Rebuild's stage (2) -- the GI casters folded in after the static set (one group per object, the group cap).
void GpuScene::FoldGiCasters_(const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, size_t casterCount, CasterSet& cs)
{
    // (2) GI→VSM reservation (Step 3): fold each GPU-instanced caster's instances into the caster
    // set as an id sub-range [giBase, giBase+count) after the static casters, one mesh-group per GI
    // object (all its instances share one mesh). Still DORMANT: the cull count stays at Nstatic
    // (see RecordCull), so these ids/groups are allocated + wired but never visited or drawn yet —
    // Step 4 runs the scatter + bumps the cull count. Respect the 64-group cap (VSM_MAX_SETUP_GROUPS):
    // over-cap GI objects are left unfolded and keep drawing via the CPU RenderShadow tail (Step 5).
    constexpr std::uint32_t kMaxGroups = vsm::kMaxMeshGroups; // == VSM_MAX_SETUP_GROUPS in the shader
    giCasters_.clear();
    giFoldableInstances_ = 0;
    std::uint32_t totalCount = static_cast<std::uint32_t>(casterCount);
    std::uint32_t numGroups = cs.staticGroups;
    for (const auto& objPtr : objects)
    {
        RenderableObjectBase* obj = objPtr.get();
        if (!IsGiFoldable(obj)) { continue; }
        const std::uint32_t giCount = obj->GetInstanceCasterCount();
        giFoldableInstances_ += giCount;
        if (numGroups >= kMaxGroups) { cs.giCapped = true; continue; } // over cap -> CPU tail (Step 5)
        const RenderableObject* ro = obj->As<RenderableObject>();
        const Mesh* mesh = ro ? ro->GetMesh() : nullptr; // non-null: IsGiFoldable requires it
        if (!mesh) { continue; }

        GiCaster gc{};
        gc.obj = obj;
        gc.giBase = totalCount;
        gc.count = giCount;
        const AABB& mb = mesh->GetBoundingBox();
        if (mb.IsValid())
        {
            const Math::float3 c = mb.GetCenter();
            const Math::float3 e = mb.GetHalfExtents();
            gc.aabbCenter = DirectX::XMFLOAT4(c.x, c.y, c.z, 0.0f);
            gc.aabbExtent = DirectX::XMFLOAT4(e.x, e.y, e.z, 0.0f);
        }
        if (const GBufferRenderable* giGb = obj->As<GBufferRenderable>())
        {
            if (giGb->CurrentDrawParams().windStrength > 0.0f) // W5
            {
                hasWindCasters_ = true;
                NoteWindCaster(giGb->CurrentDrawParams().windStrength, giGb->GetWindTrunkStiffness());
            }
        }
        giCasters_.push_back(gc);
        cs.giGroupMesh.push_back(mesh);
        cs.giGroupIndexCount.push_back(static_cast<std::uint32_t>(mesh->GetIndexCount()));
        totalCount += giCount;
        ++numGroups;
    }

    count_ = totalCount;
    numMeshGroups_ = numGroups;
    numVirtualGroups_ = numMeshGroups_ * render::kMaxShadowLods; // S3.6: one bucket per (group, receiver LOD)
    numStaticGroups_ = cs.staticGroups; // groups below this are static (LOD-biased); the rest are GI (LOD0)
    // S4: per-group G-buffer identity (static groups; GI groups draw through their own path).
    groupGbuf_ = std::move(cs.groupGbuf);
    groupGbuf_.resize(numMeshGroups_);
    eligibleCasterCount_ = 0;
    for (std::uint8_t e : casterEligible_) { eligibleCasterCount_ += e; }
}

// R19.6b: Rebuild's stages (3)-(4) -- group -> mesh, the groups' caster counts and index ranges, the per-view LOD, the
// per-(group, LOD) ranges, the static cull inputs' uploads, the mask table.
void GpuScene::BuildGroupTables_(Renderer* renderer, size_t casterCount, CasterSet& cs)
{
    std::vector<DirectX::XMUINT2>& groupMaskCpu = draws_.groupMaskCpu_; // per group: {albedo slot (~0 = opaque), asuint(cutoff)}
    // (3) group id -> Mesh*: static groups from the first-seen map (B3: a mesh's submesh groups
    // are contiguous and all map to it), then one per folded GI object.
    groupMesh_.assign(numMeshGroups_, nullptr);
    for (const auto& kv : cs.meshToGroup)
    {
        const size_t slots = std::max<size_t>(kv.first->GetSubmeshCount(), 1u);
        for (size_t s = 0; s < slots && kv.second + s < cs.staticGroups; ++s)
        {
            groupMesh_[kv.second + s] = kv.first;
        }
    }
    for (size_t j = 0; j < cs.giGroupMesh.size(); ++j)
    {
        groupMesh_[cs.staticGroups + j] = cs.giGroupMesh[j];
    }

    // (4) Per-group caster count + index range, per-caster group id, and per-caster dynamic flag
    // (all sized to the TOTAL count_). casterDynamicId feeds the VSM page-cache invalidation: 1 for
    // GI (always animating) + any static caster whose object reports IsDynamicCaster.
    // B3: static groups are (mesh, submesh) ranges — index count + START come from the LOD0
    // submesh table (the GPU shadow paths always draw LOD0). GI groups stay whole-buffer.
    std::vector<std::uint32_t> groupCount(numMeshGroups_, 0);
    std::vector<std::uint32_t> groupIndexCount(numMeshGroups_, 0);
    std::vector<std::uint32_t> groupStartIndex(numMeshGroups_, 0);
    std::vector<std::uint32_t> casterGroupId(std::max<std::uint32_t>(count_, 1u), 0);
    // Per-caster meta word: bit0 = dynamic (VSM page-cache invalidation); bits 1+ = the object's
    // slot count, stored ONLY on its FIRST slot (0 on continuation slots). The VSM per-page cull
    // tests bounds once per OBJECT and applies the result to all its slots — B3 multiplied the
    // caster count by submeshes, and without this the (pages x casters) plane tests scale with it.
    std::vector<std::uint32_t> casterMeta(std::max<std::uint32_t>(count_, 1u), 0);
    for (size_t i = 0; i < casterCount; ++i)
    {
        const Mesh* mesh = cs.casterMesh[i];
        const std::uint32_t g = (mesh ? cs.meshToGroup[mesh] : 0u) + cs.casterSub[i];
        casterGroupId[i] = g;
        // Chunked meshes break the "one object, one box, N slots" rule on purpose: every chunk owns
        // its own bounds, so every chunk must LEAD ITSELF (slot count 1) or the cull would test the
        // first chunk's box and hand the verdict to all 35 others — the exact opposite of chunking.
        const std::uint32_t slots = (mesh && mesh->IsChunkedSubmeshes())
            ? 1u
            : ((cs.casterSub[i] == 0u && mesh)
                ? static_cast<std::uint32_t>(std::max<size_t>(mesh->GetSubmeshCount(), 1u))
                : 0u);
        // Only a caster that casts can dirty a page by its sway (a Cast Shadow off one is in no page's list).
        const bool windy = i < casterWindy_.size() && casterWindy_[i] != 0u &&
                           i < cpuBounds_.size() && cpuBounds_[i].halfExtents.w == 0.0f; // FillBounds: w 1 = Cast Shadow off
        casterMeta[i] = (slots << kCasterMetaSlotShift) | (windy ? kCasterMetaWind : 0u) |
                        ((cs.staticDynamic[i] & 1u) != 0u ? kCasterMetaDynamic : 0u);
        if (g < numMeshGroups_) { ++groupCount[g]; }
    }
    // perGroup_ carries LOD0 ranges + the visible-list base. Only its base (.x) is read at draw time
    // now (by shadow_cull_cs); the per-VIEW LOD ranges live in perViewGroup_ / groupLodMega_ below.
    for (const auto& kv : cs.meshToGroup)
    {
        const auto& subs = kv.first->GetSubmeshes();
        const size_t slots = std::max<size_t>(subs.size(), 1u);
        for (size_t s = 0; s < slots && kv.second + s < cs.staticGroups; ++s)
        {
            const std::uint32_t g = kv.second + static_cast<std::uint32_t>(s);
            if (s < subs.size())
            {
                groupIndexCount[g] = subs[s].indexCount;
                groupStartIndex[g] = subs[s].indexOffset;
            }
            else
            {
                groupIndexCount[g] = static_cast<std::uint32_t>(kv.first->GetIndexCount());
            }
            // A glass-only slot's group: no triangles in the Rung0 / Legacy args (shadow_cull_clear_cs).
            if (g < groupGbuf_.size() && groupGbuf_[g].glassOnly) { groupIndexCount[g] = 0u; }
        }
    }
    for (size_t j = 0; j < giCasters_.size(); ++j)
    {
        const std::uint32_t g = cs.staticGroups + static_cast<std::uint32_t>(j);
        const GiCaster& gc = giCasters_[j];
        for (std::uint32_t c = 0; c < gc.count; ++c) { casterGroupId[gc.giBase + c] = g; casterMeta[gc.giBase + c] = (1u << kCasterMetaSlotShift) | kCasterMetaDynamic; } // each GI instance: own 1-slot object, dynamic
        groupCount[g] = gc.count;
        groupIndexCount[g] = cs.giGroupIndexCount[j];
    }
    // Prefix-sum group caster counts -> each group's base slice offset within a view's region (sum
    // of counts == count_, so a group's visible run never overflows its slice). A GI group's base
    // equals its giBase (GI ids are contiguous immediately after all static casters).
    std::vector<std::uint32_t> groupBase(numMeshGroups_, 0);
    for (std::uint32_t g = 1; g < numMeshGroups_; ++g)
    {
        groupBase[g] = groupBase[g - 1] + groupCount[g - 1];
    }

    // --- Per-view shadow LOD (tunable tier stride + g_shadowLodBias) -----------------------------------
    // Cull-view layout: [cascades | spots | point-faces | clipmap | the atlas modes' extra spots and faces]
    // (render::ShadowView*Slot, local-light shadow plan S9). A view's tier picks a base LOD
    // (near = fine, far = coarse); the global bias shifts it. Locals use the near tier. The final LOD
    // is clamped per mesh by the tables below (a mesh may have fewer LODs than the view asks for).
    const int lodCap = static_cast<int>(render::kMaxShadowLods) - 1;
    const std::uint32_t maxViews = render::MaxShadowViews(); // S9e: the view capacity this rebuild is sized for
    viewLod_.assign(maxViews, 0u);
    {
        constexpr std::uint32_t kCasc = vsm::kNumCascades;                       // [0, 4)
        constexpr std::uint32_t kClipmapBegin = render::ShadowViewClipmapSlot(0u);
        // The tier curve means metres: tier 0 holds receivers within 4 m. Levels finer than that share it.
        const int tierShift = builtClipmapTierShift_;
        for (std::uint32_t v = 0; v < maxViews; ++v)
        {
            std::uint32_t tier;
            if (v < kCasc)                       { tier = v; }                  // CSM cascade index (near->far)
            else if (v < kClipmapBegin)          { tier = 0u; }                 // local light -> near tier
            else if (v < render::kVsmShadowViews) { tier = static_cast<std::uint32_t>(std::max(static_cast<int>(v - kClipmapBegin) + tierShift, 0)); } // VSM clipmap level (near->far)
            else                                 { tier = 0u; }                 // S9: the atlas modes' extra locals
            // The bias is a shift of the TIER curve, and a local light has no tier -- it is pinned
            // at 0 and then biased anyway, which is how a spot ended up rasterizing its casters two
            // levels coarser than the camera drew them. On thin shells that is self-shadow blobs:
            // measured on demo.json's tent, bias 0 is clean, bias 1 smudges it, bias 2 covers it in
            // dark patches, and Legacy CSM is clean at every setting. Locals shadow exactly the
            // near-field geometry the camera is closest to, so there is no distance to hide a
            // coarser caster behind. Cascades and clipmaps keep the bias -- that is where the tier
            // curve is real and where the triangles it saves actually live.
            // Applies to the NEAREST tier of ANY view kind, not just locals: a local light is
            // pinned at tier 0, and so is clipmap level 0, and it was the clipmap that was
            // biasing the tent (toggling locals alone moved the canvas metric by 0 px across 5
            // interleaved samples -- 3076 vs 3076).
            const bool nearTier = (tier == 0u);
            int lod = render::ShadowTierBaseLod(tier)
                    + ((nearTier && !render::g_shadowLodBiasNearTier) ? 0 : render::g_shadowLodBias);
            lod = lod < 0 ? 0 : (lod > lodCap ? lodCap : lod);
            // S3.6: CSM CASCADES take no per-view LOD at all. UE has no per-cascade coarsening
            // either -- r.Shadow.LODDistanceFactor.CascadeScale defaults to 0 and the shadow depth
            // pass reuses CurrentView.PrimitivesLODMask, i.e. the LOD the CAMERA picked. Our caster
            // LOD now comes from the receiver (casterLod_ -> virtual groups), so a tier curve on top
            // could only push the caster COARSER than its receiver, which is the tent-smudge family.
            // viewLod_ still serves VSM, which reads only the local (+4) and clipmap entries.
            if (v < kCasc) { lod = 0; }
            viewLod_[v] = static_cast<std::uint32_t>(lod);
        }
    }

    // Chunked-terrain LOD note: the per-view tables below carry the PLAIN view LOD. Chunk groups
    // get their ABSOLUTE per-frame camera-tier override later (UpdateForFrame -> groupLodOverride_
    // -> the VSM setup CB), so the caster always matches what the camera drew — Rebuild bakes
    // nothing camera-dependent. The Rung0-args/Legacy-indirect fallback keeps the view LOD for
    // chunk groups (documented divergence: only the VSM page path and the Legacy per-submesh CPU
    // loop can be per-chunk).
    const auto biasedLod = [&](std::uint32_t v, std::uint32_t) -> std::uint32_t
    {
        return v < viewLod_.size() ? viewLod_[v] : 0u;
    };

    // --- Per (view, group) draw ranges at that view's LOD (seeds the cull-clear args -> Legacy + Rung0).
    // For a static submesh group, use the mesh's clamped view LOD; GI groups stay whole-buffer LOD0.
    // Layout mirrors the args: index = view * numMeshGroups_ + group. `base` (visible-list slice) is
    // view-independent but replicated per view so the cull-clear reads one struct.
    // S3.6: the per-(view, group) LOD range table is GONE. With the caster LOD coming from the
    // receiver, the range depends on (group, lod) only -- the view axis carried no information,
    // and the one place that read it indexed by group anyway (see shadow_cull_clear_cs).

    // --- Per (group, lod) draw ranges, mesh-IB-relative (the VSM setup CB's gGroupLodMega). Filled for
    // EVERY group/lod here so the non-mega fallback works; the mega block below adds the absolute mega
    // start (.x) + baseVertex (.w). Entry = {megaAbsStart, lodRelStart, indexCount, baseVertex}.
    groupLodMega_.assign(static_cast<size_t>(numMeshGroups_) * render::kMaxShadowLods * 4u, 0u);
    for (std::uint32_t g = 0; g < numMeshGroups_; ++g)
    {
        const Mesh* m = (g < groupMesh_.size()) ? groupMesh_[g] : nullptr;
        const bool isStatic = (m && g < cs.staticGroups);
        std::uint32_t sOrd = 0;
        if (isStatic) { const auto it = cs.meshToGroup.find(m); sOrd = (it != cs.meshToGroup.end()) ? (g - it->second) : 0u; }
        for (std::uint32_t L = 0; L < render::kMaxShadowLods; ++L)
        {
            std::uint32_t lodRel = 0u, count = groupIndexCount[g]; // GI / no-LOD default = whole LOD0
            if (isStatic)
            {
                const UINT cl = m->ClampExplicitLod(L);
                // The EXPLICIT LOD's submesh table, as its index buffer below: SubmeshesForLod applies the runtime
                // overrides (lod.forced / lod.enabled 0), and a Rebuild taken under one put that LOD's submesh offsets
                // on every LOD's buffer -- the local views drew another part of the mesh (Tessy N4 found it).
                const auto& subs = *m->GetLodDrawInfo(cl).submeshes;
                if (sOrd < subs.size()) { lodRel = subs[sOrd].indexOffset; count = subs[sOrd].indexCount; }
                else                    { lodRel = 0u; count = m->GetLodIndexCount(cl); }
                // A glass-only slot's group: no triangles for the VSM pages or the camera's indirect G-buffer.
                if (g < groupGbuf_.size() && groupGbuf_[g].glassOnly) { count = 0u; }
            }
            const size_t o = (static_cast<size_t>(g) * render::kMaxShadowLods + L) * 4u;
            groupLodMega_[o + 1] = lodRel;
            groupLodMega_[o + 2] = count;
        }
    }

    // S3.6 keeps a CPU copy: the per-frame virtual-group bucketing needs caster -> group without
    // reading back the GPU buffer.
    casterGroupCpu_ = casterGroupId;

    // Upload the static cull inputs (region 0; never rewritten after Rebuild). CasterGroup is sized
    // to the TOTAL count_ so Step 4's cull (numCasters=count_) can read the GI ids' group.
    if (EnsureRing(renderer, casterGroup_, std::max<std::uint32_t>(count_, 1u), sizeof(std::uint32_t), L"ShadowGpuData.CasterGroup") &&
        count_ > 0)
    {
        std::memcpy(casterGroup_.Region(0), casterGroupId.data(), count_ * sizeof(std::uint32_t));
    }
    // Per-caster meta (dynamic flag + first-slot object slot count; region 0, static after Rebuild).
    if (EnsureRing(renderer, casterMeta_, std::max<std::uint32_t>(count_, 1u), sizeof(std::uint32_t), L"ShadowGpuData.CasterMeta") &&
        count_ > 0)
    {
        // Every region, not just 0: the SRV is per-frame now and a frame that has not been
        // republished yet must still read a valid table.
        for (UINT f = 0; f < render::kFrameCount; ++f)
        {
            if (auto* dst = casterMeta_.Region(f))
            {
                std::memcpy(dst, casterMeta.data(), count_ * sizeof(std::uint32_t));
            }
        }
        cpuCasterMeta_ = casterMeta;
    }
    // B3: uint4 per group — {visible-list base, index count, start index, caster count}. The clear
    // CS seeds the indirect args' StartIndexLocation from .z so submesh groups draw their range;
    // .w sizes the per-LOD instance buckets in the VSM scatter (each of a group's kMaxShadowLods
    // buckets must be able to hold the WHOLE group, since an instance can land in any one of them).
    if (EnsureRing(renderer, perGroup_, std::max<size_t>(numMeshGroups_, 1), 4 * sizeof(std::uint32_t), L"ShadowGpuData.PerGroup") &&
        numMeshGroups_ > 0)
    {
        auto* pg = reinterpret_cast<std::uint32_t*>(perGroup_.Region(0));
        for (std::uint32_t g = 0; g < numMeshGroups_; ++g)
        {
            pg[g * 4 + 0] = groupBase[g];
            pg[g * 4 + 1] = groupIndexCount[g];
            pg[g * 4 + 2] = groupStartIndex[g];
            pg[g * 4 + 3] = groupCount[g];
        }
    }

    // C2: per-group shadow-mask table (uint2; region 0, static like perGroup_). GI groups (and
    // any group past the static set) are opaque.
    groupMaskCpu.resize(numMeshGroups_, DirectX::XMUINT2{ 0xFFFFFFFFu, 0u });
    draws_.groupMaskMd_.resize(numMeshGroups_, nullptr);
    draws_.hasMaskedGroups_ = draws_.maskedGroupCount_ > 0;
    BuildGBufferCommandOrder_(); // A6: groupGbuf_ and groupMesh_ are final here
    if (cs.maskedOverflow)
    {
        LOG_WARNING(logging::LogCategory::RenderShadow,
                    "masked shadow groups exceed the albedo table cap; excess groups cast solid shadows on the table path (the bindless path has no cap)");
    }
    draws_.groupMaskRegion_ = 0;
    if (EnsureRing(renderer, draws_.groupMask_, std::max<size_t>(numMeshGroups_, 1), sizeof(DirectX::XMUINT2), L"ShadowGpuData.GroupMask") &&
        numMeshGroups_ > 0)
    {
        std::memcpy(draws_.groupMask_.Region(0), groupMaskCpu.data(), numMeshGroups_ * sizeof(DirectX::XMUINT2));
    }
}

// R19.6b: Rebuild's mega-buffer layout stage (body unchanged). `staticGroups`: the groups below it are static (all LODs).
void GpuScene::BuildMegaLayout_(std::uint32_t staticGroups)
{
    // Rung 2 mega-buffer layout: concatenate all group meshes into one VB + one IB so the VSM
    // per-page render binds geometry once + issues a single ExecuteIndirect(maxCount=groups) per
    // page. Only when every group shares a vertex stride + R32 index format (the MeshManager/PNTUV
    // case); else megaWanted_ stays false and the VSM path keeps its per-group binding. The GPU copy
    // itself is deferred to EnsureMegaBuffer (needs a command list). Offsets are in vertices/indices.
    // Don't free megaVB_/megaIB_ here: Rebuild can run mid-game (editor spawn/delete, not GPU-idle),
    // and a freed buffer might still be referenced by an in-flight frame. Clearing megaReady_ makes
    // RecordPageRender fall back to per-group binding; EnsureMegaBuffer (GPU-idle level load only)
    // frees + reallocates. So a mid-game caster change just drops the mega opt until the next load.
    megaWanted_ = megaBuilt_ = megaReady_ = false;
    tessyTables_.Invalidate(); // Tessy N2: the tables follow the mega buffers (EnsureMegaBuffer uploads both)
    megaVBBytes_ = megaIBBytes_ = megaStride_ = 0;
    tessyDagBase_.clear();
    megaIndexFormat_ = DXGI_FORMAT_R32_UINT;
    baseVertex_.assign(numMeshGroups_, 0u);
    startIndex_.assign(numMeshGroups_, 0u);
    megaCopy_.clear();
    // NO group cap here any more. This used to bail above vsm::kMaxMeshGroups because the VSM setup
    // shader addressed the per-(group,lod) ranges through a CB array of that fixed size; they are an
    // SRV now (groupLodMegaBuf_ -> t9), sized by numMeshGroups_. The mega layout itself never had a
    // 64 dependency -- it iterates megaCopy_ per UNIQUE MESH, and baseVertex_/startIndex_ are sized
    // by the group count. Keeping the gate would have cost the >64 case its fast path for nothing.
    if (numMeshGroups_ > 0)
    {
        // Per-view shadow LOD: lay the mega buffer out per UNIQUE mesh — one VB copy + its LOD index
        // buffers concatenated ([LOD0|LOD1|...]) — so different shadow views draw different LODs of the
        // same mesh from one buffer. A static mesh contributes all its LODs; a GI-only mesh just LOD0.
        // The per-(group, lod) start/count/baseVertex land in groupLodMega_ for the VSM setup shader.
        bool uniform = true;
        UINT stride0 = 0;
        DXGI_FORMAT fmt0 = DXGI_FORMAT_UNKNOWN;
        std::unordered_map<const Mesh*, std::uint32_t> meshSlot; // mesh -> megaCopy_ ordinal
        for (std::uint32_t g = 0; g < numMeshGroups_; ++g)
        {
            const Mesh* m = groupMesh_[g];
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
            for (std::uint32_t g = 0; g < numMeshGroups_; ++g)
            {
                const Mesh* m = groupMesh_[g];
                const std::uint32_t mo = meshSlot[m];
                baseVertex_[g] = meshBaseVertex[mo];
                startIndex_[g] = meshLodIBBase[mo][0];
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

// R19.6b: Rebuild's GPU-driven buffer stage (body unchanged) -- sized by the caster set it just built.
void GpuScene::AllocateFrameBuffers_(Renderer* renderer)
{
    // Step 3: allocate the GPU-driven indirect-execution buffers, sized per (view, mesh-group).
    // Worst case: every caster visible in every view (visible list) and one draw per
    // (view, mesh-group) (args), one draw count per view. Still unused (no descriptors).
    // Plan S9e: the view CAPACITY (render::MaxShadowViews), which Scene::ReconcileShadowCapacity grows -- by rebuilding
    // this whole set, so the rows below always match the layout the frame uploads.
    const size_t numViews = render::MaxShadowViews();
    builtViews_ = static_cast<std::uint32_t>(numViews);
    // S3.6: the indirect args are indexed per (view, VIRTUAL group).
    const size_t groups = std::max<size_t>(numVirtualGroups_, 1);
    const size_t casters = std::max<size_t>(count_, 1); // TOTAL (static + GI): visible-list + unified width
    // P12.1. This buffer USED to declare NON_PIXEL_SHADER_RESOURCE and drifted: --canonical-check
    // reported it off-canonical on some levels and not others, and flipping the label alone merely
    // reversed the report. The cause is that it had TWO last-touchers, not one. RecordCull closes
    // by leaving it in INDIRECT_ARGUMENT (below), while VirtualShadowMap::PrepareRenderPass borrows
    // it as an SRV -- so whichever ran last decided the resting state, and whether the VSM page
    // render pass exists at all depends on VsmActive() && IsAllocated() && no skip-when-still. Hence
    // one level rested INDIRECT_ARGUMENT and another NON_PIXEL_SHADER_RESOURCE.
    //
    // The fix is the rule its two siblings below already follow: DECLARE THE STATE THE OWNER LEAVES
    // IT IN, and make every borrower hand it back. This is an indirect-argument buffer, the cull
    // ends there, and VSM now restores it at its consume point (VirtualShadowMap.cpp). Compare
    // VSM.PageDrawArgs, which declares INDIRECT_ARGUMENT and never drifted.
    EnsureUavRing(renderer, cull_.indirectArgs_, numViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.IndirectArgs");
    EnsureUavRing(renderer, cull_.visibleList_, numViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.VisibleList");
    EnsureUavRing(renderer, cull_.indirectCounts_, numViews * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.IndirectCounts");
    // Local-light plan S6a: the atlas local views' compacted rows (non-empty records, mega offsets) and their counts,
    // written by shadow_args_compact_cs after the cull, read by ExecuteIndirect -- they rest where the draws read them.
    // Both are RAW views per region, and a RAW view's first element must sit on 16 bytes: 138 views x 4 B = 552 put
    // region 1 of the counts at element 138, which the debug layer rejects (and Release crashed on), so round up.
    {
        const size_t localViews = numViews - render::kShadowViewCascades;
        const auto align16 = [](size_t bytes) { return (bytes + 15u) & ~static_cast<size_t>(15u); };
        EnsureUavRing(renderer, cull_.localArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalArgs");
        EnsureUavRing(renderer, cull_.localCounts_, align16(localViews * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalCounts");
        // S7: the same pair again for the local views' STATIC casters (the cull's split rows) and its compacted twin.
        EnsureUavRing(renderer, cull_.staticArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.StaticArgs");
        EnsureUavRing(renderer, cull_.staticVisibleList_, align16(localViews * casters * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.StaticVisibleList");
        EnsureUavRing(renderer, cull_.localStaticArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalStaticArgs");
        EnsureUavRing(renderer, cull_.localStaticCounts_, align16(localViews * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalStaticCounts");
    }
    // S5b: the cascade HZB cull's buffers -- cascade rows only, otherwise the layout of the pair
    // above. The counters rest in UAV (the cull-clear zeroes them every frame, tested or not).
    {
        const size_t hzbViews = render::CascadeHzb::kCascades;
        EnsureUavRing(renderer, cull_.deferredList_, hzbViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.DeferredList");
        EnsureUavRing(renderer, cull_.deferredCount_, kHzbStatsBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.DeferredCount");
        EnsureUavRing(renderer, cull_.indirectArgsB_, hzbViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.IndirectArgsB");
        EnsureUavRing(renderer, cull_.visibleListB_, hzbViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.VisibleListB");
    }
    // S4: the camera's own args (one row of virtual groups) and visible list -- two slots per
    // caster, since a crossfading caster sits in two LOD buckets.
    EnsureUavRing(renderer, camGbuf_.camArgs_, groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamArgs");
    EnsureUavRing(renderer, camGbuf_.camVisibleList_, 2u * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.CamVisibleList");
    // S5: the camera's deferred list (one entry per caster at most) and pass B's own pair, the
    // layout of the S4 pair above.
    EnsureUavRing(renderer, camGbuf_.camDeferred_, casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.CamDeferred");
    EnsureUavRing(renderer, camGbuf_.camArgsB_, groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamArgsB");
    EnsureUavRing(renderer, camGbuf_.camVisibleListB_, 2u * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.CamVisibleListB");
    // A6: the merged G-buffer's commands (64 B per virtual group at most) for both passes, and the
    // CPU-written static part the expand kernel reads (3 x uint4 per command).
    EnsureUavRing(renderer, camGbuf_.camCmds_, groups * Renderer::kBindlessIndirectCommandBytes, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamCmds");
    EnsureUavRing(renderer, camGbuf_.camCmdsB_, groups * Renderer::kBindlessIndirectCommandBytes, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.CamCmdsB");
    EnsureRing(renderer, camGbuf_.cmdStatic_, std::max<size_t>(groups, 1) * 3, static_cast<UINT>(sizeof(DirectX::XMUINT4)), L"ShadowGpuData.GBufferCmdStatic");
    // Step 2 (GI→VSM): DEFAULT-heap mirrors of instances_/bounds_, sized to `casters` per region.
    // RecordCull copies the ring's region into these each frame (verbatim at this step; Step 4 also
    // scatters GI casters into them). Their per-region SRVs feed the cull (bounds) + indirect VS (t0).
    EnsureUavRing(renderer, instancesUnified_, casters * sizeof(render::InstancePerObject), kInstancesReadState, L"ShadowGpuData.InstancesUnified");
    EnsureUavRing(renderer, boundsUnified_, casters * sizeof(render::CasterBounds), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"ShadowGpuData.BoundsUnified");
    // Instantiate the shared DRAW_INDEXED indirect command signature so it exists post-load.
    renderer->RhiDevice().DrawIndexedCommandSignature();
    // Step 4: per-region UAVs for the cull outputs (depend on the just-decided sizes).
    RebuildCullDescriptors(renderer);
    RebuildUnifiedDescriptors(renderer); // Step 2: per-region SRVs onto the unified buffers
}

std::uint32_t GpuScene::UpdateForFrame(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects, GpuIdlePoint& idle)
{
    if (!renderer) { return 0; }
    CPU_SCOPE(ProfilerScopes::kShadowGpuUpdate);

    size_t newStatic = 0; // caster SLOTS (B3: one per (object, submesh)) — must match Rebuild's count
    std::uint32_t newGiInstances = 0;
    size_t movers = 0;
    casterWalk_.clear();
    for (const auto& objPtr : objects)
    {
        const RenderableObjectBase* obj = objPtr.get();
        if (IsCaster(obj))
        {
            const size_t slots = CasterSlots(obj); // B3: an object owns `slots` consecutive caster ids
            casterWalk_.push_back(CasterWalk{ obj, static_cast<std::uint32_t>(newStatic), static_cast<std::uint32_t>(slots) });
            newStatic += slots;
            const RenderableObject* ro = obj->As<RenderableObject>();
            if (ro && ro->MovedThisFrame()) { ++movers; }
        }
        else if (IsGiFoldable(obj)) { newGiInstances += obj->GetInstanceCasterCount(); }
    }

    // First use, or the caster set changed (level switch / editor spawn-delete) → full rebuild.
    // Track BOTH the static count and the total foldable GI instance count: a GI spawn/delete leaves
    // the static count unchanged but must re-run Rebuild (else groupMesh_/giCasters_ dangle). The
    // instances_/bounds_ rings are sized to the static count only (GI lives in the unified buffers).
    if (!instances_.Valid() || !bounds_.Valid() || newStatic != staticCount_ ||
        newGiInstances != giFoldableInstances_ ||
        newStatic > instances_.capacity || newStatic > bounds_.capacity)
    {
        // Rebuild re-creates the rings it outgrows, and all kFrameCount regions live in one buffer: the frames still
        // in flight -- on either queue -- read the old one. Wait for them first, as Scene::RebuildShadowCasters does.
        // Without it, switching the 104 bulbs of wind_test's "Lamps" group on mid-session freed GpuScene.Bounds
        // under the GPU: a DRED page fault on the freed buffer, DEVICE_HUNG about 1 time in 3 early in a session with
        // async compute (2026-10-27). Since R16.9 an outgrown ring goes to render::deferred, but the wait stays: a ring
        // that still FITS is written in place -- instances_, bounds_ and casterMeta_ in every region (the priming),
        // casterGroup_, perGroup_, draws_.groupMask_ and groupLodMegaBuf_ in their static region 0 -- under the frames that
        // read it, and Scene::RebuildShadowMegaBuffer re-makes the mega buffers right after on the strength of this
        // wait (its copies take the mesh buffers' implicit promotion). Dropping it needs fresh buffers for those
        // writes first (R16.10's table).
        // Mid-session caster-set changes are editor edits; the first build has nothing in flight to wait for.
        // The Rebuild drops the mega buffers too, and only an upload batch makes them: Scene takes the request right
        // after this call (TakeMegaRebuildRequest). Until 2026-10-30 nothing did -- after the owner's "Lamps" switch-on
        // the local views lost their compaction and Tessy's atlas path for 13 s, until some full rebuild came along.
        const bool midSession = instances_.Valid() || bounds_.Valid();
        if (midSession) { idle.Ensure(); } // R8.1: the frame's one GPU-idle point (the reconciles may have waited already)
        Rebuild(renderer, objects);
        megaRebuildRequest_ = midSession;
        forceContentRefresh_ = false; // this frame's mover signal already covers the rebuild
        lastMoverCount_ = count_; // full rebuild -> treat everything as changed (don't skip VSM)
        return count_;
    }
    // (Chunked-terrain LOD overrides are refreshed by Scene AFTER PrepareViews — this function
    // runs BEFORE the frame's SelectLod, and reading last frame's tiers here would let the caster
    // lag the camera by one frame exactly on LOD-transition frames.)

    const UINT region = renderer->GetCurrentFrameIndex();
    if (region >= render::kFrameCount) { return 0; }
    auto* instBase = reinterpret_cast<render::InstancePerObject*>(instances_.Region(region));
    auto* boundBase = reinterpret_cast<render::CasterBounds*>(bounds_.Region(region));

    std::atomic<std::uint32_t> uploadedSum{ 0 };
    // W8: the distance fade scales windStrength from the CAMERA, so a swaying caster changes without
    // ever moving — and Step 7 below deliberately skips anything that has not moved, which would
    // leave the shadow swaying at full amplitude while the tree faded out. Re-check wind casters too,
    // but ONLY while the fade is actually enabled: with it off (the default) this is a single bool
    // and the O(movers) property is untouched.
    const bool windFadeActive = vfx::g_windFadeEnd > vfx::g_windFadeStart;
    // One caster. It writes only its own ids and reads only its own object, so the casters can go side by side.
    const auto updateCaster = [&](size_t walkIndex)
    {
        const RenderableObjectBase* obj = casterWalk_[walkIndex].object;
        const std::uint32_t idx = casterWalk_[walkIndex].firstId;
        const size_t slots = casterWalk_[walkIndex].slots;

        // Step 7: only movers are recomputed + re-uploaded. A static caster is skipped entirely
        // (no fill, no compare) — the per-frame cost is O(movers), not O(casters). The move
        // signal tracks transform changes, which is all a depth-only shadow entry depends on.
        const RenderableObject* ro = obj->As<RenderableObject>();
        bool windFadeChanged = false;
        if (windFadeActive)
        {
            const GBufferRenderable* gbW = obj->As<GBufferRenderable>();
            if (gbW && gbW->GetWindStrength() > 0.0f)
            {
                // Quantised so a slowly panning camera does not re-upload every caster every frame
                // (uploaded > 0 also drives the VSM "content changed" signal).
                const float now = gbW->EffectiveWindStrength(gbW->GetWindStrength());
                windFadeChanged = std::abs(now - cpuInstances_[idx].windStrength) > (1.0f / 255.0f);
            }
        }
        // S4 fallout: the move signal is NOT the whole change signal any more. This mirror feeds
        // the indirect G-buffer too, and a camera record carries baseColor / metalRough / texFlags
        // / mrMultiply / emissive -- so an editor material edit on a STANDING mesh was never
        // re-uploaded and never appeared. One integer compare per caster; the O(movers) property
        // that Step 7 exists for is about the FILL and the UPLOAD, and both still only happen on a
        // real change.
        const GBufferRenderable* gbMat = obj->As<GBufferRenderable>();
        const std::uint32_t matVersion = gbMat ? gbMat->MaterialContentVersion() : 0u;
        const bool materialChanged = idx < cpuMaterialVersion_.size() &&
                                     cpuMaterialVersion_[idx] != matVersion;
        const bool contentChanged = (ro && ro->MovedThisFrame()) || windFadeChanged || materialChanged;
        // ONE MORE FILL IS OWED AFTER A MOVER STOPS, and leaving it out is a permanent artefact
        // rather than a transient one. FillInstanceSlot writes prevWorld straight from the object,
        // and on the frame the move happens prev is still the OLD transform -- correct, that is the
        // motion vector. But the record is never filled again once `MovedThisFrame()` goes false,
        // so prevWorld stays at that old transform forever while world sits at the new one. The
        // G-buffer then reports the same jump every single frame, DLSS believes the object is flying
        // and keeps smearing it: an object that was nudged once loses its surface detail for the
        // rest of the session. (Reported 2026-09-15: palm trunks go soft after moving them.)
        //
        // `pending_` already tracks "changed recently" for kFrameCount + 1 frames to walk the change
        // through every ring region (see where it is armed below for the + 1), so it is exactly the
        // window in which prev has to converge -- refill during it, but do NOT re-arm it, or the
        // object would refill itself forever.
        const bool settling = !contentChanged && idx < pending_.size() && pending_[idx] > 0;
        if (contentChanged || settling)
        {
            render::CasterBounds objectBounds{};
            FillBounds(obj, objectBounds);
            // Terrain today is static, so this branch never runs for a chunked mesh — but leaving
            // the object box here would silently un-chunk a mesh the moment one ever moved, and the
            // bug would look like a pure performance regression with a correct image.
            const Mesh* movedMesh = ro ? ro->GetMesh() : nullptr;
            const bool chunkedMover = movedMesh && movedMesh->IsChunkedSubmeshes();
            for (size_t s = 0; s < slots; ++s) // S4: each submesh slot's own record (see Rebuild)
            {
                FillInstanceSlot(obj, s, cpuInstances_[idx + s]);
                cpuBounds_[idx + s] = objectBounds;
                if (chunkedMover) { FillChunkBounds(ro, s, objectBounds, cpuBounds_[idx + s]); }
                // Stamped per slot so every one of an object's caster ids agrees, the way the
                // bounds above do -- a version left on slot 0 alone would re-fill this object
                // every frame forever.
                if (idx + s < cpuMaterialVersion_.size()) { cpuMaterialVersion_[idx + s] = matVersion; }
            }
            if (contentChanged)
            {
                // kFrameCount + 1, NOT kFrameCount: the window has to outlast the region written on
                // THIS frame. That record is the only one filled while prev was still the old
                // transform; with kFrameCount refills the next two frames rewrite the other two
                // regions and this one is never touched again, so every third frame the G-buffer
                // reported the whole move as motion. DLSS then rejected the object's history one
                // frame in three -- a clone dragged into place flickered over its trunk and fronds
                // for the rest of the session, while the CPU path (prevWorld read from the object
                // every frame) and --set=gbuffer.indirect:0 stayed clean. Measured 2026-09-23 on
                // wind_test, wind frozen: 5.2 % of view pixels changing frame to frame vs 0.75 %.
                for (size_t s = 0; s < slots; ++s)
                {
                    pending_[idx + s] = static_cast<std::uint8_t>(render::kFrameCount + 1);
                }
            }
        }
        // pending>0 propagates a recent change across all kFrameCount ring regions (even after
        // the object stops moving), so every region converges to the latest transform.
        std::uint32_t written = 0;
        for (size_t s = 0; s < slots; ++s)
        {
            if (pending_[idx + s] > 0)
            {
                instBase[idx + s] = cpuInstances_[idx + s];
                boundBase[idx + s] = cpuBounds_[idx + s];
                --pending_[idx + s];
                ++written;
            }
        }
        return written;
    };
    // The render thread stands on this, and a heap of moving bodies is thousands of movers while the workers have nothing to do yet (2026-11-04, owner: "what is this hole at the start
    // of the render frame?"). A level that stands still keeps the plain loop: a dispatch costs more than the few flags it would read. A block adds to the sum once: a caster doing it
    // would have every worker fighting over that one cache line.
    constexpr size_t kSideBySideFrom = 512;
    constexpr size_t kCastersABlock = 256;
    const size_t blocks = (casterWalk_.size() + kCastersABlock - 1) / kCastersABlock;
    const auto updateBlock = [&](size_t block)
    {
        const size_t end = std::min(casterWalk_.size(), (block + 1) * kCastersABlock);
        std::uint32_t written = 0;
        for (size_t i = block * kCastersABlock; i < end; ++i) { written += updateCaster(i); }
        if (written != 0) { uploadedSum.fetch_add(written, std::memory_order_relaxed); }
    };
    if (movers + lastMoverCount_ >= kSideBySideFrom) { TaskSystem::ParallelFor(blocks, updateBlock, 1); }
    else
    {
        for (size_t block = 0; block < blocks; ++block) { updateBlock(block); }
    }
    const std::uint32_t uploaded = uploadedSum.load(std::memory_order_relaxed);

    if (logFramesRemaining_ > 0)
    {
        // The five frames after a rebuild only (the counter above), never a standing per-frame line.
        --logFramesRemaining_;
        LOG_DEBUG(logging::LogCategory::RenderShadow, "frame update: {}/{} casters re-uploaded", uploaded, count_);
    }

    // Step 4 (docs/vsm_page_caching_plan.md): republish the caster meta for THIS frame with the
    // movers' dynamic bit set. `pending_ > 0` is already exactly "this caster changed recently" --
    // it is what propagates a transform across every ring region -- so it is the mover signal, and
    // it stays set for kFrameCount + 1 frames: as long as the stale pages live, plus the one frame
    // the prevWorld settle needs (one extra re-render of a stopped object's pages, nothing more).
    //
    // The page setup CS already dirties a page when a DYNAMIC caster overlaps it (`dynamicOverlap`
    // from the scatter pass). Until now a moved STATIC caster could not reach that path, so the only
    // way to invalidate its pages was `forceAll` -- the whole resident pool, for one object. This is
    // what made dragging a mesh in the editor cost ~195 ms a frame against a 0.38 ms baseline.
    if (!cpuCasterMeta_.empty() && count_ > 0)
    {
        CPU_SCOPE(ProfilerScopes::kShadowGpuCasterMeta);
        const UINT frameSlot = renderer->GetCurrentFrameIndex();
        if (auto* metaDst = reinterpret_cast<std::uint32_t*>(casterMeta_.Region(frameSlot)))
        {
            const std::uint32_t n = std::min<std::uint32_t>(count_,
                static_cast<std::uint32_t>(cpuCasterMeta_.size()));
            for (std::uint32_t i = 0; i < n; ++i)
            {
                // bit 0 = dynamic, bits 1.. = slot count (see Rebuild). OR, never overwrite: an
                // object that reports IsDynamicCaster must stay dynamic when it is standing still.
                const std::uint32_t moved = (i < pending_.size() && pending_[i] > 0) ? 1u : 0u;
                metaDst[i] = cpuCasterMeta_[i] | moved;
            }
        }
    }

    if (forceContentRefresh_)
    {
        // Editor live-apply can keep identical transforms while replacing masked texture SRVs.
        // Treat content as changed once so VSM runs and refreshes every resident cached page.
        lastMoverCount_ = std::max<std::uint32_t>(count_, 1u);
        forceContentRefresh_ = false;
    }
    else
    {
        lastMoverCount_ = uploaded;
    }
    return uploaded;
}

void GpuScene::SetActiveViewCount(std::uint32_t views)
{
    // S9e: never past the rows the last rebuild made (a capacity growth rebuilds them before the frame that uses it).
    cull_.activeViews_ = std::clamp<std::uint32_t>(views, render::kVsmShadowViews, std::max(builtViews_, render::kVsmShadowViews));
}

void GpuScene::UpdateViewFrustums(Renderer* renderer, const Frustum* const* frustums, size_t count,
                                       const render::LocalViewCull* const* local)
{
    if (!renderer) { return; }
    if (count == 0 || !frustums)
    {
        cull_.viewFrustumCount_ = 0;
        return;
    }

    if (!EnsureRing(renderer, cull_.viewFrustums_, count, sizeof(render::ShadowViewFrustum), L"ShadowGpuData.ViewFrustums"))
    {
        cull_.viewFrustumCount_ = 0;
        return;
    }
    cull_.viewFrustumCount_ = static_cast<std::uint32_t>(count);

    // Build into a CPU mirror (kept for Step 4 validation), then upload to this frame's region.
    // The frustum buffer is fully rewritten each frame (views move every frame). An inactive/
    // invalid slot gets a reject-all sentinel plane (0,0,0,-1): signedDist=-1, projRadius=0 ->
    // culled, so the cull emits zero for that slot (matches a cleared shadow view).
    cull_.cpuViewFrustums_.assign(count, render::ShadowViewFrustum{});
    for (size_t i = 0; i < count; ++i)
    {
        render::ShadowViewFrustum vf{};
        const Frustum* f = frustums[i];
        if (f && f->IsValid() && render::IsLocalShadowView(static_cast<unsigned>(i)))
        {
            // Plan S9e: a spot / point face -- its 6 planes, the light's sphere and cone, UE's hull (the shader reads them
            // by these slots). A perspective light view has exactly 6 planes; more would be dropped, which only culls less.
            const DirectX::XMFLOAT4 acceptAll(0.0f, 0.0f, 0.0f, 1.0f);
            const Math::float4* p = f->Planes();
            const int n = std::min<int>(f->PlaneCount(), static_cast<int>(render::kLocalViewFrustumPlanes));
            for (int j = 0; j < static_cast<int>(render::kLocalViewFrustumPlanes); ++j)
            {
                vf.planes[j] = j < n ? DirectX::XMFLOAT4(p[j].x, p[j].y, p[j].z, p[j].w) : acceptAll;
            }
            const render::LocalViewCull none{};
            const render::LocalViewCull& lc = (local && local[i]) ? *local[i] : none;
            vf.planes[render::kLocalViewSphereSlot] = lc.sphere;
            vf.planes[render::kLocalViewConeSlot] = lc.cone;
            for (std::uint32_t j = 0; j < render::kLocalViewHullPlanes; ++j)
            {
                vf.planes[render::kLocalViewHullFirst + j] = j < lc.hullCount ? lc.hull[j] : acceptAll;
            }
        }
        else if (f && f->IsValid())
        {
            // S14: PlaneCount() real planes (6 for a box/perspective view, up to 12 for a cascade's
            // convex cull volume), the rest padded with the accept-all plane (0,0,0,+1): signedDist
            // = +1, projRadius = 0 -> passes, so the shader can loop the full fixed array.
            const Math::float4* p = f->Planes();
            const int n = std::min<int>(f->PlaneCount(), static_cast<int>(render::kShadowViewPlanes));
            for (int j = 0; j < n; ++j)
            {
                vf.planes[j] = DirectX::XMFLOAT4(p[j].x, p[j].y, p[j].z, p[j].w);
            }
            for (int j = n; j < static_cast<int>(render::kShadowViewPlanes); ++j)
            {
                vf.planes[j] = DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 1.0f);
            }
        }
        else
        {
            vf.planes[0] = DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, -1.0f);
        }
        cull_.cpuViewFrustums_[i] = vf;
    }

    const UINT region = renderer->GetCurrentFrameIndex();
    if (region < render::kFrameCount)
    {
        auto* base = reinterpret_cast<render::ShadowViewFrustum*>(cull_.viewFrustums_.Region(region));
        std::memcpy(base, cull_.cpuViewFrustums_.data(), count * sizeof(render::ShadowViewFrustum));
    }
    // Tessy N7e: per view, the eye (the light) and its texels per unit at distance 1 over tessy.lodShadowTexels -- the
    // lamps' atlases cut the cluster DAG by it (tessy_atlas_cull_cs ViewDag); w 0 = no cut (not a local view, VSM).
    if (EnsureRing(renderer, cull_.viewDag_, count, sizeof(DirectX::XMFLOAT4), L"ShadowGpuData.ViewDag"))
    {
        cull_.cpuViewDag_.assign(count, DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f });
        const float texels = std::max(tessy::g_lodShadowTexels, 0.01f);
        for (size_t i = 0; i < count; ++i)
        {
            if (!local || !local[i] || !render::IsLocalShadowView(static_cast<unsigned>(i))) { continue; }
            DirectX::XMFLOAT4 d = local[i]->dag;
            d.w /= texels;
            cull_.cpuViewDag_[i] = d;
        }
        if (region < render::kFrameCount)
        {
            std::memcpy(cull_.viewDag_.Region(region), cull_.cpuViewDag_.data(), count * sizeof(DirectX::XMFLOAT4));
        }
    }
    // Tessy: per view, the matrix the lamp's atlas draw projects with and its viewport -- the cluster cull drops a cluster
    // whose box holds no texel centre of it (tessy_atlas_cull_cs ViewRects; size 0 = no test: not a lamp's view).
    static_assert(sizeof(TessyViewRectGpu) == 80, "tessy_atlas_cull_cs.hlsl TessyViewRect");
    if (EnsureRing(renderer, cull_.viewRect_, count, sizeof(TessyViewRectGpu), L"ShadowGpuData.ViewRect"))
    {
        cull_.cpuViewRect_.assign(count, TessyViewRectGpu{});
        for (size_t i = 0; i < count; ++i)
        {
            if (!local || !local[i] || !render::IsLocalShadowView(static_cast<unsigned>(i))) { continue; }
            cull_.cpuViewRect_[i].viewProj = local[i]->viewProj;
            cull_.cpuViewRect_[i].size = DirectX::XMFLOAT4(local[i]->rectTexels, local[i]->rectTexels, 0.0f, 0.0f);
        }
        if (region < render::kFrameCount)
        {
            std::memcpy(cull_.viewRect_.Region(region), cull_.cpuViewRect_.data(), count * sizeof(TessyViewRectGpu));
        }
    }
}

// ---- Step 4: GPU cull dispatch + validation --------------------------------

void GpuScene::EnsureShaderResources(Renderer* renderer)
{
    if (shaderResourcesTried_) { return; }
    shaderResourcesTried_ = true;
    if (!renderer || !renderer->GetMaterialManager()) { return; }

    auto* mm = renderer->GetMaterialManager();
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_clear_cs.hlsl";
        cd.csEntry = "CSMain";
        cull_.cullClearMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_cs.hlsl";
        cd.csEntry = "CSMain";
        cull_.cullMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // S5b: the cascade HZB post cull. Optional -- without it the main cull never defers.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_post_cs.hlsl";
        cd.csEntry = "CSMain";
        cull_.cullPostMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!cull_.cullPostMat_ || !cull_.cullPostMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "shadow_cull_post_cs.hlsl did not build a PSO; cascade HZB cull off");
            cull_.cullPostMat_.reset();
        }
    }
    // S5: the camera's HZB post cull. Optional the same way -- without it the main cull never
    // defers a camera candidate and the indirect G-buffer stays single-pass.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/cam_cull_post_cs.hlsl";
        cd.csEntry = "CSMain";
        camGbuf_.camCullPostMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!camGbuf_.camCullPostMat_ || !camGbuf_.camCullPostMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "cam_cull_post_cs.hlsl did not build a PSO; camera HZB cull off");
            camGbuf_.camCullPostMat_.reset();
        }
    }
    // A6: the merged G-buffer's expand kernel. Failure is non-fatal: one ExecuteIndirect per group stays.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gbuffer_indirect_expand_cs.hlsl";
        cd.csEntry = "CSMain";
        camGbuf_.gbufferCmdExpandMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!camGbuf_.gbufferCmdExpandMat_ || !camGbuf_.gbufferCmdExpandMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "gbuffer_indirect_expand_cs.hlsl did not build a PSO; the G-buffer keeps one ExecuteIndirect per group");
            camGbuf_.gbufferCmdExpandMat_.reset();
        }
    }
    // Local-light plan S6a: the atlas local views' args compaction. Optional -- without it a view keeps one
    // ExecuteIndirect per mesh group.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_args_compact_cs.hlsl";
        cd.csEntry = "CSMain";
        draws_.localCompactMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!draws_.localCompactMat_ || !draws_.localCompactMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "shadow_args_compact_cs.hlsl did not build a PSO; local-light views keep one ExecuteIndirect per group");
            draws_.localCompactMat_.reset();
        }
    }
    // Step 4 (GI→VSM): the GI-scatter compute that folds each GPU-instanced object's per-instance
    // transforms into the unified caster buffers. Optional — a failure just leaves GI on the CPU tail.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_gi_scatter_cs.hlsl";
        cd.csEntry = "CSMain";
        cull_.giScatterMat_ = mm->GetOrCreateCompute(renderer, cd);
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
        draws_.indirectShadowMat_ = mm->GetOrCreateGraphics(renderer, gd);
        // Plan S4: both atlas PSOs get the local views' linear-depth twin (the spot / point passes pick it per view).
        if (draws_.indirectShadowMat_ && draws_.indirectShadowMat_->GetPipelineState())
        {
            mm->LinkLinearDepthVariant(renderer, *draws_.indirectShadowMat_);
        }

        // C2: the SHADOW_MASKED variant — selected by IndirectShadowMaterial() whenever the
        // caster set contains alpha-masked groups (opaque groups early-out in its PS, so ONE
        // PSO serves the whole set and the single-ExecuteIndirect structure stays). CULL_NONE:
        // masked foliage is authored double-sided, and depth-only backface culling would drop
        // casters. Failure is non-fatal — masked groups just cast solid shadows.
        gd.inputLayoutKey = "PosNrmUV_InstCasterId";
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        draws_.indirectShadowMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowMaskedMat_ || !draws_.indirectShadowMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "masked indirect shadow PSO FAILED (masked casters cast solid shadows)");
            draws_.indirectShadowMaskedMat_.reset();
        }
        else
        {
            mm->LinkLinearDepthVariant(renderer, *draws_.indirectShadowMaskedMat_); // plan S4
        }

        // Pool-format twins of the two PSOs above, for the VSM per-page LOOP fallback: same shader,
        // same state, but the POOL's D32_FLOAT depth format (the Legacy atlases stay D16, and one
        // PSO cannot serve two DSV formats). Optional like the masked variant — a failure only
        // costs the loop fallback, which the single-draw path already covers.
        gd.dsvFormat = DXGI_FORMAT_D32_FLOAT;
        gd.defines.clear();
        gd.inputLayoutKey = "PosOnly_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        draws_.indirectShadowPoolMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowPoolMat_ || !draws_.indirectShadowPoolMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "pool-format indirect shadow PSO FAILED (per-page loop fallback off)");
            draws_.indirectShadowPoolMat_.reset();
        }
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.inputLayoutKey = "PosUV_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        draws_.indirectShadowPoolMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowPoolMaskedMat_ || !draws_.indirectShadowPoolMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "pool-format masked indirect shadow PSO FAILED (per-page loop fallback off)");
            draws_.indirectShadowPoolMaskedMat_.reset();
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
        draws_.indirectShadowPageMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowPageMat_ || !draws_.indirectShadowPageMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_PAGE indirect shadow PSO FAILED (single-draw page render off)");
            draws_.indirectShadowPageMat_.reset();
        }

        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.inputLayoutKey = "PosUV_InstCasterId";
        gd.raster.CullMode = D3D12_CULL_MODE_NONE; // double-sided foliage, as above
        draws_.indirectShadowPageMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowPageMaskedMat_ || !draws_.indirectShadowPageMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_PAGE masked indirect shadow PSO FAILED (single-draw page render off)");
            draws_.indirectShadowPageMaskedMat_.reset();
        }

        // Tessy N3: the cluster twins -- the page PSOs' state, no input layout (the VS reads the mega buffers by
        // SV_VertexID / SV_InstanceID). Optional: without them every caster stays on the classic page draw.
        gd.defines.clear();
        gd.defines.emplace_back("VSM_TESSY", "1");
        gd.inputLayoutKey = "";
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        draws_.indirectShadowTessyMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowTessyMat_ || !draws_.indirectShadowTessyMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY indirect shadow PSO FAILED (tessy.vsm off)");
            draws_.indirectShadowTessyMat_.reset();
        }
        gd.defines.emplace_back("SHADOW_MASKED", "1");
        gd.raster.CullMode = D3D12_CULL_MODE_NONE; // double-sided foliage, as above
        draws_.indirectShadowTessyMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
        if (!draws_.indirectShadowTessyMaskedMat_ || !draws_.indirectShadowTessyMaskedMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY masked indirect shadow PSO FAILED (tessy.vsm off)");
            draws_.indirectShadowTessyMaskedMat_.reset();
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
            draws_.indirectShadowTessyMeshMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!draws_.indirectShadowTessyMeshMat_ || !draws_.indirectShadowTessyMeshMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY_MS mesh shader PSO FAILED (tessy.raster draws through the VS)");
                draws_.indirectShadowTessyMeshMat_.reset();
            }
            gd.defines.emplace_back("SHADOW_MASKED", "1");
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            draws_.indirectShadowTessyMeshMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!draws_.indirectShadowTessyMeshMaskedMat_ || !draws_.indirectShadowTessyMeshMaskedMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "VSM_TESSY_MS masked mesh shader PSO FAILED (tessy.raster draws through the VS)");
                draws_.indirectShadowTessyMeshMaskedMat_.reset();
            }
            gd.msEntry = nullptr;
        }

        // Tessy N4: the atlas twins -- the ATLAS PSOs' state (D16, LESS_EQUAL, the S6 bias, the S4 linear-depth twins),
        // drawn by a mesh shader. Only with a mesh shader tier: without them the atlas views stay classic.
        {
            Material::ComputeDesc cd{};
            cd.shaderFile = L"shaders/tessy_atlas_cull_cs.hlsl";
            cd.csEntry = "CSMain";
            tessyAtlas_.tessyAtlasCullMat_ = mm->GetOrCreateCompute(renderer, cd);
            if (!tessyAtlas_.tessyAtlasCullMat_ || !tessyAtlas_.tessyAtlasCullMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "tessy_atlas_cull_cs.hlsl did not build a PSO (tessy.atlas off)");
                tessyAtlas_.tessyAtlasCullMat_.reset();
            }
            // The camera row's twin: a handful of groups (the G-buffer's PSO runs), thousands of tests each.
            cd.defines.emplace_back("TESSY_CULL_THREADS", "1024");
            tessyAtlas_.tessyCameraCullMat_ = mm->GetOrCreateCompute(renderer, cd);
            if (!tessyAtlas_.tessyCameraCullMat_ || !tessyAtlas_.tessyCameraCullMat_->GetPipelineState())
            {
                LOG_WARNING(logging::LogCategory::RenderShadow, "tessy_atlas_cull_cs.hlsl (1024 threads) did not build a PSO: the camera row takes the 256-thread kernel");
                tessyAtlas_.tessyCameraCullMat_.reset();
            }
            // N5: the camera clusters' post pass (the two-pass HZB occlusion's retest).
            Material::ComputeDesc pd{};
            pd.shaderFile = L"shaders/tessy_camera_post_cs.hlsl";
            pd.csEntry = "CSMain";
            camGbuf_.tessyCameraPostMat_ = mm->GetOrCreateCompute(renderer, pd);
            if (!camGbuf_.tessyCameraPostMat_ || !camGbuf_.tessyCameraPostMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "tessy_camera_post_cs.hlsl did not build a PSO (the camera clusters skip the HZB test)");
                camGbuf_.tessyCameraPostMat_.reset();
            }
        }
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
            draws_.tessyAtlasMeshMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (draws_.tessyAtlasMeshMat_ && draws_.tessyAtlasMeshMat_->GetPipelineState()) { mm->LinkLinearDepthVariant(renderer, *draws_.tessyAtlasMeshMat_); }
            else
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_ATLAS_MS mesh shader PSO FAILED (tessy.atlas off)");
                draws_.tessyAtlasMeshMat_.reset();
            }
            gd.defines.emplace_back("SHADOW_MASKED", "1");
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            draws_.tessyAtlasMeshMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (draws_.tessyAtlasMeshMaskedMat_ && draws_.tessyAtlasMeshMaskedMat_->GetPipelineState()) { mm->LinkLinearDepthVariant(renderer, *draws_.tessyAtlasMeshMaskedMat_); }
            else
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_ATLAS_MS masked mesh shader PSO FAILED (tessy.atlas off)");
                draws_.tessyAtlasMeshMaskedMat_.reset();
            }
            // The cluster view (tessy::g_debugView): the same mesh shader in colour over the lit frame -- the scene colour
            // and the deferred depth (reversed-Z: GREATER_EQUAL, read only), nudged toward the camera by the slope so the
            // very triangles the G-buffer drew pass the test; no shadow bias, no linear depth.
            gd.defines.clear();
            gd.defines.emplace_back("TESSY_ATLAS_MS", "1");
            gd.defines.emplace_back("TESSY_VIEW", "1");
            gd.numRT = 1;
            gd.rtvFormats[0] = renderer->GetSceneColorFormat();
            gd.dsvFormat = render::kDeferredDepthFormat;
            gd.depth.DepthEnable = TRUE;
            gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            gd.raster.CullMode = D3D12_CULL_MODE_BACK;
            gd.raster.DepthBias = 16;
            gd.raster.SlopeScaledDepthBias = 1.0f;
            tessyAtlas_.tessyViewMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!tessyAtlas_.tessyViewMat_ || !tessyAtlas_.tessyViewMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_VIEW mesh shader PSO FAILED (no cluster view)");
                tessyAtlas_.tessyViewMat_.reset();
            }
            gd.defines.emplace_back("SHADOW_MASKED", "1");
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            tessyAtlas_.tessyViewMaskedMat_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!tessyAtlas_.tessyViewMaskedMat_ || !tessyAtlas_.tessyViewMaskedMat_->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::RenderShadow, "TESSY_VIEW masked mesh shader PSO FAILED (no cluster view)");
                tessyAtlas_.tessyViewMaskedMat_.reset();
            }
            gd.msEntry = nullptr;
        }
    }

    const bool cullOk = cull_.cullClearMat_ && cull_.cullClearMat_->GetPipelineState() &&
                        cull_.cullMat_ && cull_.cullMat_->GetPipelineState();
    const bool drawOk = draws_.indirectShadowMat_ && draws_.indirectShadowMat_->GetPipelineState();
    if (!cullOk)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "cull compute PSO creation FAILED (shader compile?)");
        cull_.cullClearMat_.reset();
        cull_.cullMat_.reset();
    }
    if (!drawOk)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "indirect shadow PSO creation FAILED (shader compile?)");
        draws_.indirectShadowMat_.reset();
    }
    if (!cull_.giScatterMat_ || !cull_.giScatterMat_->GetPipelineState())
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "GI-scatter PSO creation FAILED (GI stays on the CPU tail)");
        cull_.giScatterMat_.reset();
    }
    if (cullOk && drawOk)
    {
        LOG_INFO(logging::LogCategory::RenderShadow, "shaders ready: cull (clear+cull) + indirect-shadow PSOs created");
    }
}

void GpuScene::RebuildCullDescriptors(Renderer* renderer)
{
    cull_.cullUav_.fill({});
    cull_.cullUavHeap_.Reset();
    if (!renderer || !renderer->GetDevice()) { return; }
    if (!cull_.indirectArgs_.Valid() || !cull_.visibleList_.Valid() || !cull_.indirectCounts_.Valid()) { return; }

    ID3D12Device* dev = renderer->GetDevice();
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = static_cast<UINT>(kCullUavSets * render::kFrameCount);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowGpuData, L"ShadowGpuData.CullUavHeap", IID_PPV_ARGS(cull_.cullUavHeap_.GetAddressOf()))) || !cull_.cullUavHeap_)
    {
        cull_.cullUavHeap_.Reset();
        return;
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = cull_.cullUavHeap_->GetCPUDescriptorHandleForHeapStart();
    auto slotHandle = [&](UINT slot) { D3D12_CPU_DESCRIPTOR_HANDLE h{ base.ptr + static_cast<SIZE_T>(slot) * incr }; return h; };

    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        // args: RAW UAV covering region f (byte-addressable for InterlockedAdd + Store).
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cull_.indirectArgs_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(cull_.indirectArgs_.regionBytes / 4);
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(f);
            dev->CreateUnorderedAccessView(cull_.indirectArgs_.buffer.Get(), nullptr, &ud, h);
            cull_.cullUav_[f] = h;
        }
        // visibleList: structured uint UAV, region f.
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cull_.visibleList_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(cull_.visibleList_.regionBytes / 4);
            ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(render::kFrameCount + f);
            dev->CreateUnorderedAccessView(cull_.visibleList_.buffer.Get(), nullptr, &ud, h);
            cull_.cullUav_[render::kFrameCount + f] = h;
        }
        // counts: structured uint UAV, region f.
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cull_.indirectCounts_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(cull_.indirectCounts_.regionBytes / 4);
            ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(2 * render::kFrameCount + f);
            dev->CreateUnorderedAccessView(cull_.indirectCounts_.buffer.Get(), nullptr, &ud, h);
            cull_.cullUav_[2 * render::kFrameCount + f] = h;
        }
        // S5b: the cascade HZB cull's four. A ring that failed to allocate leaves its slot at the
        // args UAV, so a table is never bound with a hole (dec.hzb is false then and the shader
        // does not touch u2/u3 beyond the counters, which alias the args harmlessly).
        const auto structuredUint = [&](const UavRing& ring, std::size_t set)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(static_cast<UINT>(set * render::kFrameCount + f));
            if (ring.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_UNKNOWN;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (ring.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(ring.regionBytes / 4);
                ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
                dev->CreateUnorderedAccessView(ring.buffer.Get(), nullptr, &ud, h);
                cull_.cullUav_[set * render::kFrameCount + f] = h;
            }
            else
            {
                cull_.cullUav_[set * render::kFrameCount + f] = cull_.cullUav_[f];
            }
        };
        structuredUint(cull_.deferredList_, 3);
        structuredUint(cull_.deferredCount_, 4);
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(5 * render::kFrameCount + f);
            if (cull_.indirectArgsB_.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cull_.indirectArgsB_.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(cull_.indirectArgsB_.regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(cull_.indirectArgsB_.buffer.Get(), nullptr, &ud, h);
                cull_.cullUav_[5 * render::kFrameCount + f] = h;
            }
            else
            {
                cull_.cullUav_[5 * render::kFrameCount + f] = cull_.cullUav_[f];
            }
        }
        structuredUint(cull_.visibleListB_, 6);
        // S4: the camera's args (RAW) + visible list.
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(7 * render::kFrameCount + f);
            if (camGbuf_.camArgs_.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (camGbuf_.camArgs_.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(camGbuf_.camArgs_.regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(camGbuf_.camArgs_.buffer.Get(), nullptr, &ud, h);
                cull_.cullUav_[7 * render::kFrameCount + f] = h;
            }
            else
            {
                cull_.cullUav_[7 * render::kFrameCount + f] = cull_.cullUav_[f];
            }
        }
        structuredUint(camGbuf_.camVisibleList_, 8);
        // S5: the camera's deferred list, pass B's args (RAW) + visible list.
        structuredUint(camGbuf_.camDeferred_, 9);
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(10 * render::kFrameCount + f);
            if (camGbuf_.camArgsB_.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (camGbuf_.camArgsB_.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(camGbuf_.camArgsB_.regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(camGbuf_.camArgsB_.buffer.Get(), nullptr, &ud, h);
                cull_.cullUav_[10 * render::kFrameCount + f] = h;
            }
            else
            {
                cull_.cullUav_[10 * render::kFrameCount + f] = cull_.cullUav_[f];
            }
        }
        structuredUint(camGbuf_.camVisibleListB_, 11);
        // A6: the merged G-buffer's command buffers (RAW; the expand kernel writes them).
        const auto rawUav = [&](const UavRing& ring, std::size_t set)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(static_cast<UINT>(set * render::kFrameCount + f));
            if (ring.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (ring.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(ring.regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(ring.buffer.Get(), nullptr, &ud, h);
                cull_.cullUav_[set * render::kFrameCount + f] = h;
            }
            else
            {
                cull_.cullUav_[set * render::kFrameCount + f] = cull_.cullUav_[f];
            }
        };
        rawUav(camGbuf_.camCmds_, 12);
        rawUav(camGbuf_.camCmdsB_, 13);
        rawUav(cull_.localArgs_, 14);   // S6a
        rawUav(cull_.localCounts_, 15);
        rawUav(cull_.staticArgs_, 16);  // S7
        structuredUint(cull_.staticVisibleList_, 17);
        rawUav(cull_.localStaticArgs_, 18);
        rawUav(cull_.localStaticCounts_, 19);
    }
}

void GpuScene::RebuildUnifiedDescriptors(Renderer* renderer)
{
    unifiedDescr_.fill({});
    unifiedSrvHeap_.Reset();
    if (!renderer || !renderer->GetDevice()) { return; }
    if (!instancesUnified_.Valid() || !boundsUnified_.Valid() || count_ == 0) { return; }

    ID3D12Device* dev = renderer->GetDevice();
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 4 * render::kFrameCount; // [0..k)=inst SRV, [k..2k)=bounds SRV, [2k..3k)=inst UAV, [3k..4k)=bounds UAV
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowGpuData, L"ShadowGpuData.UnifiedSrvHeap", IID_PPV_ARGS(unifiedSrvHeap_.GetAddressOf()))) || !unifiedSrvHeap_)
    {
        unifiedSrvHeap_.Reset();
        return;
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = unifiedSrvHeap_->GetCPUDescriptorHandleForHeapStart();
    auto slotHandle = [&](UINT slot) { D3D12_CPU_DESCRIPTOR_HANDLE h{ base.ptr + static_cast<SIZE_T>(slot) * incr }; return h; };

    // Region f is spaced by the buffer's physical regionBytes (>= count_*stride when the allocation
    // was reused from a larger prior level); NumElements is the live count_ (covers static + GI).
    const UINT instStride = static_cast<UINT>(sizeof(render::InstancePerObject));
    const UINT boundStride = static_cast<UINT>(sizeof(render::CasterBounds));
    const UINT64 instElemsPerRegion = instancesUnified_.regionBytes / instStride;
    const UINT64 boundElemsPerRegion = boundsUnified_.regionBytes / boundStride;

    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        // instance SRV (region f)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.FirstElement = static_cast<UINT64>(f) * instElemsPerRegion;
            sd.Buffer.NumElements = count_;
            sd.Buffer.StructureByteStride = instStride;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(f);
            dev->CreateShaderResourceView(instancesUnified_.buffer.Get(), &sd, h);
            unifiedDescr_[f] = h;
        }
        // bounds SRV (region f)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.FirstElement = static_cast<UINT64>(f) * boundElemsPerRegion;
            sd.Buffer.NumElements = count_;
            sd.Buffer.StructureByteStride = boundStride;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(render::kFrameCount + f);
            dev->CreateShaderResourceView(boundsUnified_.buffer.Get(), &sd, h);
            unifiedDescr_[render::kFrameCount + f] = h;
        }
        // instance UAV (region f) — Step 4 scatter write target
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * instElemsPerRegion;
            ud.Buffer.NumElements = count_;
            ud.Buffer.StructureByteStride = instStride;
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(2 * render::kFrameCount + f);
            dev->CreateUnorderedAccessView(instancesUnified_.buffer.Get(), nullptr, &ud, h);
            unifiedDescr_[2 * render::kFrameCount + f] = h;
        }
        // bounds UAV (region f)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * boundElemsPerRegion;
            ud.Buffer.NumElements = count_;
            ud.Buffer.StructureByteStride = boundStride;
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(3 * render::kFrameCount + f);
            dev->CreateUnorderedAccessView(boundsUnified_.buffer.Get(), nullptr, &ud, h);
            unifiedDescr_[3 * render::kFrameCount + f] = h;
        }
    }
}

// pass-flow S7a: `WillUseUnifiedBuffers` and `WillRecordValidationReadback` are GONE. They existed
// only so a Prepare and a Record could not disagree about what this frame does; PrepareCullPass now
// decides both inline and hands the answers to RecordCull in CullDecisions, so there is nothing
// left for a second evaluation to get wrong.

// ---- S15: the SDSM directional re-cull -------------------------------------------------------

// ---- S5b: the cascade HZB post cull ---------------------------------------------------------

void GpuScene::PollValidation(Renderer* renderer)
{
    if (renderer) { validator_.Poll(renderer->GetTotalFrameNumber(), cull_.indirectArgs_.regionBytes, camGbuf_.camArgs_.regionBytes); }
}

void GpuScene::Reset()
{
    ++draws_.drawTablesGeneration_;
    // Retain the GPU buffers + SRV descriptors across a level unload (a pass may reference an
    // SRV while frames are in flight). Only CPU-side state is dropped; the next Rebuild reuses
    // the allocations when their capacity still suffices.
    count_ = 0;
    staticCount_ = 0;
    cull_.viewFrustumCount_ = 0;
    numMeshGroups_ = 0;
    numVirtualGroups_ = 0;
    cpuInstances_.clear();
    cpuBounds_.clear();
    pending_.clear();
    cull_.cpuViewFrustums_.clear();
    groupMesh_.clear();
    giCasters_.clear();            // GI reservation dropped; next Rebuild re-enumerates + refreshes obj*
    giFoldableInstances_ = 0;
    megaCopy_.clear();             // mesh pointers dangle across a level unload
    tessyDagBase_.clear();         // N7: so do these
    draws_.groupMaskCpu_.clear();         // A6: same contract as the SRV handles below (MaterialData-owned)
    draws_.groupMaskMd_.clear();
    draws_.maskedGroupCount_ = 0;
    draws_.groupMaskRegion_ = 0;
    camGbuf_.cmdOrder_.clear();             // A6: the merged commands point at materials the level owned
    camGbuf_.cmdGeom_.clear();
    camGbuf_.cmdRuns_.clear();
    camGbuf_.cmdFrameReady_ = false;
    camGbuf_.cmdMerge_ = { false, false };
    camGbuf_.cmdCountFrame_ = 0;
    draws_.maskedAlbedoSrvs_.fill({});    // C2: MaterialData-owned SRV handles dangle across a level unload
    draws_.maskedAlbedoCount_ = 0;
    draws_.hasMaskedGroups_ = false;
    forceContentRefresh_ = false;
    megaWanted_ = megaReady_ = false; // groupMesh_ gone; next Rebuild frees + rebuilds the mega buffers
    tessyTables_.Reset();                          // Tessy N2: the tables go with them (the GPU copies stay until replaced)
    validator_.Reset(); // R19.1: the check, its camera row and its deferred entries
    logFramesRemaining_ = 5;
    // S5b: the pyramids hold the OLD level's tiles; the next frames' culls treat every caster as
    // visible until a fresh build lands (two-pass makes even a stale pyramid safe, but there is no
    // reason to test against it).
    cull_.cascadeHzb_.Invalidate();
    cull_.hzbCullThisFrame_ = false;
    cull_.hzbStats_.fill(0);
    // S4: the group materials point into the objects being dropped.
    groupGbuf_.clear();
    casterEligible_.clear();
    casterCamCpu_.clear();
    casterFadeCpu_.clear();
    camGbuf_.vgCamCount_.clear();
    eligibleCasterCount_ = 0;
    camGbuf_.camListCount_ = 0;
    camGbuf_.gbufferIndirectFrame_ = false;
    // S5: the pyramids are the renderer's and survive; the decision does not.
    camGbuf_.camHzbThisFrame_ = false;
}

void GpuScene::EnsureMegaBuffer(Renderer* renderer, ID3D12GraphicsCommandList* cl)
{
    if (!renderer || !renderer->GetDevice() || !cl || megaBuilt_ || !megaWanted_) { return; }
    megaBuilt_ = true; // one-shot: never re-attempt (a failed alloc falls back to per-group binding)

    auto makeBuf = [&](UINT bytes, GpuResource& out, const wchar_t* name) -> bool
    {
        // Reset now unregisters as well as frees — the previous ComPtr::Reset() dropped the
        // prior level's buffer while leaving its registry entry behind (measured: net 2 -> 5).
        // EnsureMegaBuffer runs GPU-idle (a load, or after UpdateForFrame's wait); the old buffer goes to the service
        // anyway (R16.9), so a caller without that wait cannot free it under a frame in flight.
        render::deferred::Retire(std::move(out), "shadow mega buffer");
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
        return; // fall back to per-group binding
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
    if (tessyTables_.Upload(renderer->GetDevice(), renderer->Declarations(), cl,
                            { .ready = megaReady_, .vb = megaVB_.Get(), .vbBytes = megaVBBytes_, .ib = megaIB_.Get(), .ibBytes = megaIBBytes_ }))
    {
        tessyAtlas_.EnsureResources(renderer->GetDevice(), renderer->Declarations()); // N4: once, fixed sizes
    }
}

// R19.7: what GpuScene_Cull.cpp and GpuScene_Tessy.cpp still defined.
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

// R19.5: the stats readback is ShadowCull's; these two keep the old names for the passes that still call them.
void GpuScene::EnsureHzbStatsReadback(Renderer* renderer)
{
    cull_.EnsureHzbStatsReadback(renderer ? renderer->GetDevice() : nullptr);
}

void GpuScene::PollHzbStats(Renderer* renderer)
{
    if (renderer) { cull_.PollHzbStats(renderer->GetTotalFrameNumber()); }
}

void GpuScene::PollTessyAtlasStats(Renderer* renderer)
{
    if (renderer) { tessyAtlas_.PollStats(renderer->GetTotalFrameNumber()); }
}

D3D12_CPU_DESCRIPTOR_HANDLE GpuScene::TessySrv(UINT slot) const
{
    return megaReady_ ? tessyTables_.Srv(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
}
