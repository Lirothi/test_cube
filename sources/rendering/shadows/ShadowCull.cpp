// ShadowCull: the post culls' pass builders, the cascade HZB's frame views, the HZB stats readback. (Architecture
// plan R8.3 split them out of ShadowGpuData's definition into ShadowGpuData_Cull.cpp; R19.5 made the culls a type
// of their own.)
#include "rendering/shadows/ShadowCull.h"

#include <cstring>
#include "rendering/core/RenderGraph.h" // the pass builders take a RenderGraphPassContext&
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rhi/GpuAlloc.h"               // gpu::CreateCommittedResource, MemTag
#include "rendering/shadows/GpuScene.h" // R19.7: the scene the moved binders read
#include "core/logging/Log.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include <algorithm>
#include <array>
#include "core/math/Frustum.h"
#include "rendering/core/ComputeDispatch.h"
#include "rendering/renderables/GBufferRenderable.h" // C2: per-slot MaterialData accessor
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/InstanceTypes.h" // Tessy N5: MaterialSurfaceParamsGpu by mesh group
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N4: tessy::g_atlas
#include "shaders/shared/shadow_cull.h" // ShadowCullCB's fields, once (R5.3)

// R19.7: moved with the cull's binders from GpuScene_Cull.cpp.
// shadow_cull_cs.hlsl's CullParams (the cull-clear reads its first three words). S4: camView is the camera's slot in
// the frustum ring (the last one, past the shadow views), or ~0 when the camera row is off. S7: localSplit -- the cull
// splits the local views' static casters into their own rows. S9e: the clipmap slots (the views past the cascades that
// are NOT local), the first GI caster (exempt from the radius threshold) and that threshold: the camera's position and
// (r.Shadow.RadiusThreshold x LODDistanceFactor)^2, 0 = off.
// render::g_localShadowWindRange: windRigid -- one bit per view slot, set for a local view whose light is past the range
// (its wind-only casters go to its static rows).
struct ShadowCullCB
{
    // shaders/shared/shadow_cull.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float4 = shader_shared::float4;
    using uint = shader_shared::uint;
    using uint4 = shader_shared::uint4;
    SHADOW_CULL_FIELDS((render::kShadowViewCeiling + 127u) / 128u)
};
static_assert(sizeof(ShadowCullCB::gWindRigid) == sizeof(ShadowCull::ViewMask), "a ViewMask is gWindRigid's rows");
static_assert(sizeof(ShadowCullCB) == 48 + sizeof(ShadowCull::ViewMask) + 8,
              "ShadowCullCB mirrors shadow_cull_cs.hlsl's CullParams (gRowGapAt, gRowGap behind the rows)");

ShadowCull::CullPostDecisions ShadowCull::PrepareSdsmCullPostPass(RenderGraphPassContext& ctx,
                                                                  D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    // The Legacy twin's gate, minus `cascadeHzb_.Active()` (which is CascadeHzb's own CPU matrix
    // history -- SDSM has none, its matrices live in `hzbCB`).
    CullPostDecisions dec{};
    if (!hzbCullThisFrame_ || hzbCB == 0 || !cullPostMat_ || !HzbRingsValid() || !cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer->GetDevice());
    dec.stats = hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber();
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

ShadowCull::CullPostDecisions ShadowCull::PrepareCullPostPass(RenderGraphPassContext& ctx)
{
    CullPostDecisions dec{};
    if (!hzbCullThisFrame_ || !cullPostMat_ || !HzbRingsValid() || !cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    // Where the main cull left them; declared again so the point is complete on its own.
    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Pass B consumes the args + list exactly as the main pair; the counters go out to the
    // readout (a 32-byte copy) and back to their resting state.
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer->GetDevice());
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

void ShadowCull::EnsureHzbStatsReadback(ID3D12Device* dev)
{
    if (hzbStatsReadback_ || !dev) { return; }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(kHzbStatsBytes) * render::kFrameCount;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu::CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowGpuData, L"ShadowGpuData.HzbStatsReadback",
                                            IID_PPV_ARGS(hzbStatsReadback_.GetAddressOf()))))
    {
        hzbStatsReadback_.Reset();
        return;
    }
    hzbStatsFrame_.fill(0);
}

void ShadowCull::PollHzbStats(std::uint64_t now)
{
    // The slot of frame N - kFrameCount: its fence passed in this frame's BeginFrame.
    if (!hzbStatsReadback_) { return; }
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (hzbStatsFrame_[s] != want || want == 0) { continue; }
        const UINT64 begin = static_cast<UINT64>(s) * kHzbStatsBytes;
        const D3D12_RANGE range{ begin, begin + kHzbStatsBytes };
        void* mapped = nullptr;
        if (FAILED(hzbStatsReadback_->Map(0, &range, &mapped)) || !mapped) { return; }
        std::memcpy(hzbStats_.data(), static_cast<const std::uint8_t*>(mapped) + begin, kHzbStatsBytes);
        const D3D12_RANGE noWrite{ 0, 0 };
        hzbStatsReadback_->Unmap(0, &noWrite);
        hzbStatsFrame_[s] = 0;
        return;
    }
}

void ShadowCull::SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber,
                                    bool wantOn, UINT contentRes, bool indirectReady)
{
    const bool ready = wantOn && renderer && cascadeHzb_.EnsureResources(renderer, contentRes);
    cascadeHzb_.SetFrameViews(lightViewProj, frameNumber, ready && indirectReady && HzbRingsValid());
}

ShadowCull::SdsmHzbState ShadowCull::SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber,
                                                      bool wantOn, UINT contentRes, bool indirectReady)
{
    SdsmHzbState s{};
    const bool ready = wantOn && renderer && cascadeHzb_.EnsureResources(renderer, contentRes);
    const bool on = ready && indirectReady && HzbRingsValid();
    cascadeHzb_.SetFrameExternalViews(frameNumber, on);
    s.on = on && cascadeHzb_.Active();
    if (!s.on) { return s; }
    // The rows FillParams would have produced, minus the matrices (the analyze has those).
    // Half the content: hzb_cull.hlsli derives mip-0 texels as view pixels >> 1, and mip 0 is a
    // quarter of the tile -- CascadeHzb::EnsureResources' own arithmetic, not a second guess.
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        s.prevValid[c] = cascadeHzb_.PrevValid(c) ? 1u : 0u;
    }
    render::CascadeHzb::GpuParams p{};
    cascadeHzb_.FillParams(p, true);
    s.viewRect[0] = p.gHzbViewRect[0];
    s.viewRect[1] = p.gHzbViewRect[1];
    s.viewRect[2] = p.gHzbViewRect[2];
    s.viewRect[3] = p.gHzbViewRect[3];
    s.hzbSize[0] = p.gHzbSize.x;
    s.hzbSize[1] = p.gHzbSize.y;
    return s;
}

// Mirrors the rule above for the VSM single-draw permutations. MaskedShadowsActive() keys off the
// LOOP path's masked PSO on purpose: it answers "does this caster set contain masked groups", and
// both permutation pairs are built from the same source, so they succeed or fail together in
// practice. A null here is handled by the caller (it keeps the per-page loop).
ShadowCull::CullDecisions ShadowCull::PrepareCullPass(GpuScene& scene, RenderGraphPassContext& ctx)
{
    // pass-flow S7a: this used to MIRROR RecordCull in body order, including every one of its
    // early returns, and the two shared a pair of predicate helpers so they could not drift.
    // Now it DECIDES: the gates below are the pass's gates, the declarations are made from those
    // decisions, and RecordCull is handed the same values. Registering on a frame the body will
    // skip advances the compile past barriers nobody emits, which is a wrong before-state for the
    // next pass that touches them (measured: VsmPageRender reading IndirectArgs right after a
    // level switch, when the cull bails on count_ == 0).
    CullDecisions dec{};
    scene.Camera().ResetCullFrame(); // A6 / N5: decided below; a frame the cull skips has no merged draws, no clusters
    scene.Draws().ResetCullFrame(); // S6a / S7: likewise -- a frame the cull skips has no compacted or static rows
    scene.Atlas().ResetCullFrame(); // Tessy: no SDSM clusters (Main_SdsmCull's builder decides after this one), counters
                                    // not cleared, no cluster view for Main_DebugDraw
    if (!cullClearMat_ || !cullMat_) { return dec; }
    if (scene.CasterCount() == 0 || scene.MeshGroupCount() == 0) { return dec; }
    // S9e: `--set shadow.cullValidate:1` -- the one-shot validation once more, at whatever the view is now.
    if (render::g_shadowCullRevalidate && scene.Validator().Done())
    {
        render::g_shadowCullRevalidate = false;
        scene.Validator().Restart();
    }
    // A6: this frame's GroupMask copy for the bindless masked PSO (heap indices change with
    // streaming swaps and fades). Main-thread builder, before any shadow pass records.
    scene.Draws().RefreshGroupMaskForFrame(ctx.renderer, scene.MeshGroupCount());
    // A6: the merged G-buffer's static command part (VBV/IBV/SurfaceParams/LOD per command).
    scene.Camera().FillCommandsForFrame(ctx.renderer, scene.Inputs().groupGbuf);
    if (!indirectArgs_.Valid() || !visibleList_.Valid() || !indirectCounts_.Valid()) { return dec; }
    if (!scene.Inputs().bounds.Valid() || !viewFrustums_.Valid() || !scene.Inputs().casterGroup.Valid() || !scene.Inputs().perGroup.Valid() ||
        !scene.Inputs().perGroupVg.Valid()) { return dec; }
    if (!cullUavHeap_) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    dec.active = true;

    // S5b, decided FIRST because its declarations belong to the base point: the cascade casters
    // are HZB-tested when the pyramids are live (Scene's SetCascadeHzbViews said so), the rings
    // exist, and this is not a validation-readback frame -- the CPU reference of that readback is
    // the frustum alone, so a frame with the HZB stage would read as a MISMATCH. `readback`
    // proper is decided below with the same inputs; on the one frame the two could disagree
    // (readback allocation failed) the HZB stage merely sits out a frame.
    {
        const bool readbackWanted = scene.Validator().Idle() && !scene.IsGiIndirectActive() &&
                                    ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
        dec.hzb = cascadeHzb_.Active() && HzbRingsValid() && cullPostMat_ != nullptr && !readbackWanted;
    }
    hzbCullThisFrame_ = dec.hzb;
    // S4: the camera row -- Scene's decision for the frame, provided the camera rings exist and
    // this frame's tables put something in a bucket. Independent of the validation frame: the
    // camera row is validated against its own snapshot (see below).
    dec.gbuffer = scene.Camera().CullRowReady() && scene.Inputs().casterCam.Valid() && scene.Inputs().casterFade.Valid() &&
                  scene.VirtualGroupCount() > 0;
    // S5: the camera candidates are also tested against last frame's pyramid when SceneRenderer
    // said the pyramids are live (SetCameraHzb), the post-cull PSO and the rings exist. A frame
    // with an invalid previous pyramid (cut, resize, first frame) still runs the three passes --
    // the main cull defers nothing then (prevValid = 0), pass B is empty, and the frame's shape
    // does not depend on history. The validation readback is NOT skipped: the camera row's CPU
    // reference adds the deferred counters back (see PollValidation).
    // Tessy's cluster view reads the camera row, so every caster the camera draws must be IN it: pass B (the casters
    // last frame's pyramid hid) does not run while the view is asked for.
    const bool tessyViewWanted = tessy::g_enabled && tessy::g_debugView != 0u && dec.gbuffer;
    dec.camHzb = !tessyViewWanted && dec.gbuffer && scene.Camera().CamHzbReady() && deferredCount_.Valid();
    scene.Camera().SetCamHzbThisFrame(dec.camHzb);
    // The matrices and the prev-valid bits as they stand NOW: the Main_CsmHzb builder, which runs
    // after this one and before any record, marks this frame's pyramids built, and a record-time
    // read would take that mark for last frame's.
    cascadeHzb_.FillParams(hzbParams_, dec.hzb);
    {
        std::uint32_t mask = 0;
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c) { mask |= hzbParams_.gHzbPrevValid[c] ? (1u << c) : 0u; }
        if (mask != hzbPrevValidMask_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "cascade hzb cull: on={} prev-valid cascades {}{}{}{} (frame {})",
                     dec.hzb ? 1 : 0, (mask & 1u) ? '0' : '-', (mask & 2u) ? '1' : '-', (mask & 4u) ? '2' : '-',
                     (mask & 8u) ? '3' : '-', ctx.renderer->GetTotalFrameNumber());
            hzbPrevValidMask_ = mask;
        }
    }

    // Local-light plan S6a: the atlas local views' rows compacted for one ExecuteIndirect each. Atlas modes only (VSM
    // renders the local views from these rows per page), with the mega buffer the compacted records point into. The
    // draws ask draws_.localCompactFrame_, set HERE on the main thread like camGbuf_.cmdMerge_ (they record on workers in parallel).
    {
        // The slots up to the last one in use, and the rows of the ones in use (SetActiveSlots: shadow.slotGap 0 = every
        // slot up to it, as before the light grid plan's «Попутная правка»).
        const std::uint32_t cascades = render::kShadowViewCascades;
        const std::uint32_t lastSlot = activeSlots_.End();
        const std::uint32_t views = lastSlot > cascades ? lastSlot - cascades : 0u;
        dec.localCompact = render::g_localShadowCompact && !render::VsmActive() && views > 0u &&
                           scene.Draws().LocalCompactReady() &&
                           localArgs_.Valid() && localCounts_.Valid() &&
                           scene.Mega().MegaReady() && scene.Mega().MegaVertexBuffer() && scene.Mega().MegaIndexBuffer() && scene.Mega().GroupLodMegaSrv().ptr != 0;
        dec.localViews = dec.localCompact ? views : 0u;
        const std::uint32_t rows = activeSlots_.Count();
        dec.localRows = dec.localCompact ? (rows > cascades ? rows - cascades : 0u) : 0u;
        dec.localGapAt = activeSlots_.lowEnd > cascades ? activeSlots_.lowEnd - cascades : 0u;
        dec.localGap = activeSlots_.Gap();
        // Local-light plan S7: the local views' static casters in their own rows, for the shadow cache. Never on the
        // validation-readback frame (decided the same way below): the CPU reference counts every caster in one row.
        const bool readbackWanted = scene.Validator().Idle() && !scene.IsGiIndirectActive() &&
                                    ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
        dec.localSplit = dec.localCompact && render::g_localShadowCache && !readbackWanted &&
                         staticArgs_.Valid() && staticVisibleList_.Valid() && localStaticArgs_.Valid() &&
                         localStaticCounts_.Valid();
        scene.Draws().SetLocalFrame(dec.localCompact, dec.localViews, dec.localSplit);
        // Plan S9e: the radius threshold's inputs, this frame's (atlas modes only -- VSM caches pages, UE skips it there).
        dec.localCamPos = localCamPos_;
        dec.localRadiusSq = render::VsmActive() ? 0.0f : localRadiusThresholdSq_;
        // The wind range only splits rows, so only a split frame reads it (VSM never splits).
        if (dec.localSplit) { dec.localWindRigid = localWindRigid_; } else { dec.localWindRigid.fill(0u); }
        dec.tessyStaticViews = localStaticDrawn_;
        // Tessy N4: the atlas views' clusters. The mesh shader draws them (no VS path here), so it needs one; never on
        // the validation-readback frame (the kernel zeroes the records it takes, and the readback compares the rows
        // with a CPU count). The views' wind is filled in by the pass builder (SceneRenderer_Shadows.cpp BuildSunShadows).
        scene.Atlas().DecideAtlas(scene, dec, readbackWanted, viewDag_.Valid(), ctx); // R19.7: TessyAtlas's decision
    }
    // Tessy's cluster view: the same kernel on the camera's row (row set 2: no cull, nothing zeroed, each record
    // carrying its cluster), drawn in colour by Main_DebugDraw. Independent of the atlas path (VSM has no atlases).
    {
        scene.Atlas().DecideView(scene, dec, tessyViewWanted, ctx); // R19.7: TessyAtlas's decision
    }
    // Tessy N5: the camera's G-buffer by clusters -- the camera row through the same kernel by PSO run (culled by the
    // camera frustum, its rows zeroed), each run's mesh shader twin drawing them in pass A. The per-frame tables are
    // filled whenever the clusters exist (the kernel binds VgRun on every row set), so a switch allocates nothing. Not
    // on the validation frame (the readback sums the camera row's InstanceCount), not in wireframe (the twins have no
    // wireframe PSO). Pass B (the casters last frame's pyramid hid) stays classic.
    {
        scene.Camera().DecideTessy(scene, dec, lastCameraPos_, ctx); // R19.7: the camera's decision
    }

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(indirectCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (dec.localCompact)
    {
        ctx.Use(localArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(localCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (dec.localSplit) // S7: the static rows, seeded, filled by the cull and compacted here
    {
        ctx.Use(staticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(staticVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(localStaticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(localStaticCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    // RecordCull zeroes the whole counter region on these frames (the SDSM part too: Main_SdsmCull then skips its clear).
    scene.Atlas().SetCountersCleared(dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer);
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // Tessy: written by tessy_atlas_cull_cs here, read by the draws after the consume
    {
        scene.Atlas().UseForCull(ctx, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // N5: the camera's deferred list is in the kernel's table on every row set
    }
    // S5b: the counters are zeroed by the cull-clear every frame (bound unconditionally, so the
    // table has no hole), the rest only on a testing frame -- the post pass returns those to
    // their canonical states, and on other frames nothing touches them.
    if (deferredCount_.Valid()) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    if (dec.hzb)
    {
        ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
        {
            ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    if (dec.gbuffer)
    {
        // S4: the camera's pair, written here, consumed by Main_GBuffer's indirect pass.
        scene.Camera().UseCullRow(ctx); // A6: and decides the merged commands of pass A
    }
    if (dec.camHzb)
    {
        scene.Camera().UseCamHzb(ctx); // S5: the deferred list, pass B's pair, last frame's pyramid
    }

    // Unified instance/bounds: uploaded, then scattered into, then read by the cull. The NESTING
    // below is the pass's own control flow now, and RecordCull walks the points it produced.
    // The unified mirror needs the per-frame SRVs, not just Valid() — otherwise this over-declares
    // on the frames the descriptors are not up yet.
    {
        const UINT f = ctx.renderer->GetCurrentFrameIndex();
        dec.useUnified = scene.UnifiedReady(f);
    }
    if (dec.useUnified)
    {
        ctx.NextPoint();
        dec.unifiedCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(scene.Inputs().instancesUnified.buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        ctx.Use(scene.Inputs().boundsUnified.buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST);

        // The COPY_DEST -> UAV pair belongs to the GI SCATTER, which the body runs only when GI
        // folding is on. Registering it on `useUnified` alone compiled a point no request ever
        // named on a GI-off frame — and because a request may only match the CURRENT point, that
        // stalled every later request behind it: the closing IndirectArgs -> INDIRECT_ARGUMENT
        // never fired while the compile (and therefore VsmPageRender's compiled before-state) had
        // already advanced past it. That is exactly D3D12 error 527 on 'VsmPageRender', plus 538
        // on the validation readback's CopyBufferRegion when that frame also carried one.
        dec.giOn = scene.IsGiIndirectActive();
        if (dec.giOn)
        {
            ctx.NextPoint();
            dec.giWrite = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(scene.Inputs().instancesUnified.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(scene.Inputs().boundsUnified.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            // GI scatter reads each folded object's own instance buffer — resource identity is
            // per-object (census category D). The filtering happens ONCE, here: `giCasterIdx` is
            // what the declarations were made from and what RecordCull will walk, so the two
            // cannot skip different entries.
            ctx.NextPoint();
            dec.giRead = ctx.usePoint ? *ctx.usePoint : 0u;
            for (std::size_t i = 0; i < scene.Inputs().giCasters.size(); ++i)
            {
                const GpuScene::GiCaster& gc = scene.Inputs().giCasters[i];
                if (!gc.obj || gc.count == 0) { continue; }
                ID3D12Resource* giBuf = gc.obj->GetInstanceCasterResource();
                if (!giBuf || gc.obj->GetInstanceCasterSrv().ptr == 0) { continue; }
                if (dec.giCasterIdx.size() < dec.giCasterIdx.capacity())
                {
                    dec.giCasterIdx.push_back(static_cast<std::uint16_t>(i));
                }
                ctx.Use(giBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }

            // ...and hand each one BACK. This buffer belongs to the object, not to the cull: its
            // owner declares the resting state and its own draw restores it. But that draw is
            // CONDITIONAL — a GPU-instanced object the camera does not draw this frame never runs
            // GpuInstancedModels::PrepareRender, while this scatter reads it regardless. The flip
            // trace shows exactly that: on `demo` the only two touches in a frame are the rotation
            // compute (UAV) and this scatter (NON_PIXEL), and nothing ever moves it back, so the
            // frame ended off-canonical. Restoring to the OWNER'S declared state rather than a
            // literal keeps this honest if that owner ever changes where it rests.
            ctx.NextPoint();
            dec.giRestore = ctx.usePoint ? *ctx.usePoint : 0u;
            for (std::uint16_t i : dec.giCasterIdx)
            {
                ID3D12Resource* giBuf = scene.Inputs().giCasters[i].obj->GetInstanceCasterResource();
                ctx.Use(giBuf, ctx.renderer->GetCanonicalState(giBuf));
            }
        }

        ctx.NextPoint();
        dec.unifiedRead = ctx.usePoint ? *ctx.usePoint : 0u;
        // The instances rest PIXEL | NON_PIXEL (kInstancesReadState): the indirect G-buffer's PIXEL shader reads its
        // material values out of them by caster id (gbuffer_indirect.hlsl), the shadow / G-buffer VS and the culls the rest.
        ctx.Use(scene.Inputs().instancesUnified.buffer.Get(), GpuScene::kInstancesReadState);
        ctx.Use(scene.Inputs().boundsUnified.buffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Step 4 validation (temporary, one-shot after warmup): snapshot the inputs so a CPU cull can
    // be compared against this frame's args kFrameCount frames later. Skipped when GI folding is
    // active — the CPU reference (cpuBounds_) only covers static casters, so it cannot validate
    // the GPU-scattered GI bounds. Toggle GI off (Ctrl+G) to exercise the validator.
    //
    // ALL of it happens here, not in the body: the readback buffer's allocation is what decides
    // whether the copy can run at all, and deciding that mid-record meant a declared COPY_SOURCE
    // point could go unemitted. The snapshot fields are cross-frame state, which the builder owns.
    dec.readback = scene.Validator().Idle() && !dec.giOn &&
                   ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
    if (dec.readback)
    {
        // S4: the camera row rides behind the shadow rows in the same readback; S5: the counters
        // behind that (the deferred entries the camera row is short by).
        scene.Validator().EnsureReadback(ctx.renderer->GetDevice(), indirectArgs_.regionBytes + scene.Camera().CamArgs().regionBytes + kHzbStatsBytes);
        dec.readback = scene.Validator().Readback() != nullptr;
    }
    if (dec.readback)
    {
        // The args are laid out per VIRTUAL group (S3.6: real group * kMaxShadowLods + receiver
        // LOD), so a view's row is numVirtualGroups_ entries wide. Reading it as numMeshGroups_
        // (the pre-S3.6 layout) folded view v's LOD buckets into reader rows 4v..4v+3 and reported
        // every view as a mismatch -- which is what this validator did from S3.6 until 2026-09-03.
        scene.Validator().Arm({ .bounds = scene.Inputs().cpuBounds, .frustums = cpuViewFrustums_, .localCamPos = dec.localCamPos,
                         .localRadiusSq = dec.localRadiusSq, .giFirst = scene.StaticCasterCount(), .camOn = dec.gbuffer,
                         .camHzbOn = dec.camHzb, .cam = scene.Inputs().casterCamCpu, .fade = scene.Inputs().casterFadeCpu,
                         .camGroups = scene.VirtualGroupCount(), .casters = dec.giOn ? scene.CasterCount() : scene.StaticCasterCount(),
                         .views = activeSlots_.End(), .active = activeSlots_, .groups = scene.VirtualGroupCount(),
                         .frame = ctx.renderer->GetTotalFrameNumber() });
        ctx.NextPoint();
        dec.valCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (dec.gbuffer) { ctx.Use(scene.Camera().CamArgs().buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); }
        if (dec.camHzb) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); }
    }
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (dec.localCompact)
    {
        ctx.Use(localArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(localCounts_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }
    if (dec.localSplit)
    {
        ctx.Use(staticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(staticVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        ctx.Use(localStaticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(localStaticCounts_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // the G-buffer's and the cluster view's draws read them in these states
    {
        scene.Atlas().UseForDraws(ctx, /*camDeferred=*/true); // N5: Main_CamCullPost reads the deferred list
        dec.tessyAtlasStats = scene.Atlas().PrepareStatsCopy(ctx);
    }
    if (dec.gbuffer)
    {
        scene.Camera().UseCullRowForDraws(ctx);
    }
    // S5: the counters back to UAV after the validation copy (the post cull adds to them); the
    // deferred list and pass B's pair stay UAV for the post cull, which consumes them.
    if (dec.readback && dec.camHzb) { ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void ShadowCull::RecordCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                            const CullDecisions& dec)
{
    // pass-flow S7a: no gates. `dec` came from PrepareCullPass, which made every one of these
    // decisions once and declared from them. EnsureShaderResources stays a no-op safety net — it
    // is one-shot and SceneRenderer::EnsureFrameResources already called it before the graph was
    // built, which is what makes the builder's view of the materials final.
    if (!renderer || !cl || !dec.active) { return; }
    scene.EnsureShaderResources(renderer);

    const UINT f = renderer->GetCurrentFrameIndex();

    // Plan S9: only the views in use (VSM's prefix + the occupied extra local slots); the rows outside them stay stale and
    // nothing draws from them. 142 rows cleared and tested every frame cost wind_test's cull +61 us for 3 lamps. The
    // light grid plan's «Попутная правка»: `numViews` ROWS, row r the slot activeSlots_.Slot(r) (gRowGapAt / gRowGap) --
    // the extra spot slots no light uses are not walked (+0.047 ms clear, +0.036 ms cull at the spots' ceiling).
    const std::uint32_t numViews = activeSlots_.Count();
    const std::uint32_t numGroups = scene.VirtualGroupCount(); // S3.6: args are per (view, VIRTUAL group)
    // Step 4 (GI→VSM): when the GI folding path is active this frame, the cull covers ALL count_
    // casters (the scatter below fills the GI region first); otherwise only the static Nstatic (GI
    // dormant, drawn by the retained CPU tail). numCasters is also the per-view visible-list stride
    // the clear/cull/draw all agree on — Nstatic keeps the static-only layout byte-identical.
    const bool giOn = dec.giOn;
    const std::uint32_t numCasters = giOn ? scene.CasterCount() : scene.StaticCasterCount();

    // The cull outputs must be UNORDERED_ACCESS before the dispatches (created COMMON, or left
    // COPY_SOURCE by a prior validation frame).
    renderer->EmitPoint(cl, dec.base);

    // Step 2/3 (GI→VSM): before the cull, mirror this frame's per-STATIC-caster ring region into the
    // DEFAULT-heap unified buffers so the cull (bounds) + indirect VS (t0 instances) read a GPU-local
    // copy a compute shader can also write. Only the static region [0,Nstatic) is copied; the GI
    // region [Nstatic,count_) stays untouched here (Step 4's scatter fills it). The static copy is
    // byte-identical to reading the upload ring, so the static shadows are unchanged. The upload
    // rings stay in GENERIC_READ (which includes COPY_SOURCE) so no source barrier is needed. Left in
    // NON_PIXEL_SHADER_RESOURCE for the cull's compute SRV read and the parallel shadow passes' VS t0
    // read (both non-pixel shader stages).
    if (dec.useUnified)
    {
        renderer->EmitPoint(cl, dec.unifiedCopy);
        if (scene.StaticCasterCount() > 0)
        {
            const UINT64 instSrc = static_cast<UINT64>(f) * scene.Inputs().instances.capacity * scene.Inputs().instances.stride;
            const UINT64 boundSrc = static_cast<UINT64>(f) * scene.Inputs().bounds.capacity * scene.Inputs().bounds.stride;
            cl->CopyBufferRegion(scene.Inputs().instancesUnified.buffer.Get(), static_cast<UINT64>(f) * scene.Inputs().instancesUnified.regionBytes,
                                 scene.Inputs().instances.buffer.Get(), instSrc,
                                 static_cast<UINT64>(scene.StaticCasterCount()) * sizeof(render::InstancePerObject));
            cl->CopyBufferRegion(scene.Inputs().boundsUnified.buffer.Get(), static_cast<UINT64>(f) * scene.Inputs().boundsUnified.regionBytes,
                                 scene.Inputs().bounds.buffer.Get(), boundSrc,
                                 static_cast<UINT64>(scene.StaticCasterCount()) * sizeof(render::CasterBounds));
        }

        // Step 4: scatter each folded GI object's per-instance transforms into the unified GI region
        // [Nstatic,count_). Runs after the static copy (disjoint region) — transition the whole
        // resource COPY_DEST -> UAV, dispatch one scatter per GI object (source = the object's own
        // InstanceData buffer, read as NON_PIXEL; dst = the unified UAVs), UAV-barrier, then fall
        // through to NON_PIXEL for the cull/VS reads. Ordering vs the GI rotation compute is safe:
        // Main_ObjectCompute precedes Main_ShadowCull in the render graph.
        if (giOn)
        {
            renderer->EmitPoint(cl, dec.giWrite);
            const D3D12_CPU_DESCRIPTOR_HANDLE instUav = scene.UnifiedInstanceUav(f);
            const D3D12_CPU_DESCRIPTOR_HANDLE boundUav = scene.UnifiedBoundsUav(f);

            struct ScatterCB
            {
                std::uint32_t       giBase, count;
                float               windStrength, windFoliage; // W5 (mirrors gWindStrength/gWindFoliage)
                float               windTrunkStiff, windLeafScale, _pad0, _pad1;
                DirectX::XMFLOAT4   aabbCenter;
                DirectX::XMFLOAT4   aabbExtent;
                DirectX::XMFLOAT4X4 objectWorld;
            };
            const UINT scatterCbSize = static_cast<UINT>(sizeof(ScatterCB));
            // pass-flow S7a: the FILTERED list PrepareCullPass declared from — not a second walk
            // with a second copy of the skip conditions.
            bool giReadEmitted = false;
            for (std::uint16_t idx : dec.giCasterIdx)
            {
                const GpuScene::GiCaster& gc = scene.Inputs().giCasters[idx];
                ID3D12Resource* giBuf = gc.obj->GetInstanceCasterResource();
                const D3D12_CPU_DESCRIPTOR_HANDLE giSrv = gc.obj->GetInstanceCasterSrv();
                // Fold in the object's model matrix so the stored world matches gbuffer_inst_csm's
                // mul(instanceWorld, objectWorld); read the object's transform fresh each frame.
                const RenderableObject* ro = gc.obj->As<RenderableObject>();
                DirectX::XMFLOAT4X4 objWorld = ro ? ro->GetModelMatrix().m : DirectX::XMFLOAT4X4{};
                if (!ro) { DirectX::XMStoreFloat4x4(&objWorld, DirectX::XMMatrixIdentity()); }
                // W5: the same per-object windStrength gbuffer_inst.hlsl feeds its BaseVS, so a
                // flagged GPU-instanced object sways identically in the gbuffer and in shadow.
                const GBufferRenderable* giGb = gc.obj->As<GBufferRenderable>();
                const float giWind = giGb
                    ? giGb->EffectiveWindStrength(giGb->CurrentDrawParams().windStrength) : 0.0f;
                const float giFoliage = giGb ? giGb->FoliageForSlot(0) : 0.0f;
                const float giStiff = giGb ? giGb->GetWindTrunkStiffness() : 1.0f;
                const float giLeafScale = giGb ? giGb->GetWindLeafScaleWorld() : 0.0f;

                // One marker for the whole list: the point carries every folded object's buffer,
                // and all of them are read (never written) by the dispatches below.
                if (!giReadEmitted) { renderer->EmitPoint(cl, dec.giRead); giReadEmitted = true; }
                RecordComputeDispatch(renderer, cl, giScatterMat_.get(), scatterCbSize,
                    [&](std::uint8_t* dst)
                    {
                        ScatterCB c{};
                        c.giBase = gc.giBase;
                        c.count = gc.count;
                        c.windStrength = giWind;
                        c.windFoliage = giFoliage;
                        c.windTrunkStiff = giStiff;
                        c.windLeafScale = giLeafScale;
                        c.aabbCenter = gc.aabbCenter;
                        c.aabbExtent = gc.aabbExtent;
                        c.objectWorld = objWorld;
                        std::memcpy(dst, &c, sizeof(c));
                    },
                    { giSrv },
                    { instUav, boundUav },
                    D3D12_GPU_DESCRIPTOR_HANDLE{},
                    gc.count, 1,
                    nullptr); // GI objects write disjoint id ranges -> no inter-dispatch barrier
            }
            renderer->UAVBarrier(cl, scene.Inputs().instancesUnified.buffer.Get());
            renderer->UAVBarrier(cl, scene.Inputs().boundsUnified.buffer.Get());

            // The hand-back the builder declared, for the same objects. The scatter is done with
            // these buffers here; leaving them in the state IT wanted made the resting state
            // depend on whether the owner's (conditional) draw ran afterwards.
            if (giReadEmitted) { renderer->EmitPoint(cl, dec.giRestore); }
        }

        renderer->EmitPoint(cl, dec.unifiedRead);
    }

    const std::uint32_t camView = dec.gbuffer ? render::MaxShadowViews() : 0xFFFFFFFFu; // S9e: past the capacity's views
    // The clears read only the first three words; `rows` is how many view rows they seed.
    const auto clearCB = [&](std::uint32_t rows, std::uint32_t cam)
    {
        ShadowCullCB c{};
        c.gNumCasters = numCasters;
        c.gNumViews = rows;
        c.gNumGroups = numGroups;
        c.gCamView = cam;
        return c;
    };
    ShadowCullCB cullCB = clearCB(numViews, camView);
    cullCB.gRowGapAt = activeSlots_.lowEnd; // the main rows only: the other row sets' clears leave both 0 (row = slot)
    cullCB.gRowGap = activeSlots_.Gap();
    cullCB.gLocalSplit = dec.localSplit ? 1u : 0u;
    cullCB.gGiFirst = scene.StaticCasterCount(); // S9e: casters past it are GI (UploadCasterLods' isGi)
    cullCB.gLocalCam = Math::float4(dec.localCamPos, dec.localRadiusSq);
    std::memcpy(cullCB.gWindRigid, dec.localWindRigid.data(), sizeof(cullCB.gWindRigid));
    auto writeCB = [&](std::uint8_t* dst) { std::memcpy(dst, &cullCB, sizeof(cullCB)); };
    const UINT cbSize = static_cast<UINT>(sizeof(ShadowCullCB));
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    cullCastersThisFrame_ = numCasters;

    // S5b: the cull's UAV table gained the deferred list + counters (u2, u3) and its SRV table
    // the four cascade pyramids (t5..t8). On a frame without the test the shader never reads
    // them, but a VOLATILE table may not hold a hole: the atlas SRV stands in for a pyramid.
    const auto deferredListUav = [&]() { return cullUav_[3 * render::kFrameCount + f]; };
    const auto deferredCountUav = [&]() { return cullUav_[4 * render::kFrameCount + f]; };
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::CascadeHzb::kCascades> hzbSrv{};
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        hzbSrv[c] = (dec.hzb && cascadeHzb_.Srv(c).ptr != 0) ? cascadeHzb_.Srv(c) : renderer->GetDeferredForFrame().shadowSRV;
    }

    // Clear/init the per-(view, VIRTUAL group) indirect args + per-view draw counts. Reads perGroupVg_:
    // ranges are per (mesh group, receiver LOD) and therefore VIEW-INDEPENDENT (S3.6).
    { GPU_SCOPE(cl, ProfilerScopes::kShadowCullClear);
    RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCB,
        { scene.Inputs().perGroupVg.Srv(f) },
        { cullUav_[f], cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
        noSampler,
        numGroups, numViews, // R17.7: groups x view rows (one row of both passed 65535 thread groups)
        indirectArgs_.buffer.Get()); // UAV barrier: args init visible to the cull's InterlockedAdd

    // S7: the static rows, seeded the same way (row = slot - kShadowViewCascades, StartInstance into their own list).
    // The counts and counters the clear also writes are the same buffers as above, rewritten with harmless values.
    if (dec.localSplit)
    {
        // The local views in use, row r the local view r + the gap past localGapAt (as the main rows' slots).
        const std::uint32_t localRows = dec.localRows;
        auto writeCBS = [&](std::uint8_t* dst)
        {
            ShadowCullCB c = clearCB(localRows, 0u);
            c.gRowGapAt = dec.localGapAt;
            c.gRowGap = dec.localGap;
            std::memcpy(dst, &c, sizeof(c));
        };
        RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCBS,
            { scene.Inputs().perGroupVg.Srv(f) },
            { cullUav_[16 * render::kFrameCount + f], cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, localRows,
            staticArgs_.buffer.Get());
    }

    // S5b: pass B's args, seeded the same way for the cascade rows only (the counts and the
    // counters it also writes are the SAME buffers as above, rewritten with the same values).
    if (dec.hzb)
    {
        const std::uint32_t hzbViews = render::CascadeHzb::kCascades;
        auto writeCBB = [&](std::uint8_t* dst) { const ShadowCullCB c = clearCB(hzbViews, 0u); std::memcpy(dst, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCBB,
            { scene.Inputs().perGroupVg.Srv(f) },
            { cullUav_[5 * render::kFrameCount + f], cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, hzbViews,
            indirectArgsB_.buffer.Get());
    }

    // S4: the camera's args, seeded from the camera's own bases (one view row).
    if (dec.gbuffer)
    {
        auto writeCBCam = [&](std::uint8_t* dst) { const ShadowCullCB c = clearCB(1u, camView); std::memcpy(dst, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCBCam,
            { scene.Camera().PerGroupVgCam().Srv(f) },
            { cullUav_[7 * render::kFrameCount + f], cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, 1,
            scene.Camera().CamArgs().buffer.Get());
        // S5: pass B's args, the same seed (the post cull bumps their InstanceCount).
        if (dec.camHzb)
        {
            RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCBCam,
                { scene.Camera().PerGroupVgCam().Srv(f) },
                { cullUav_[10 * render::kFrameCount + f], cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
                noSampler,
                numGroups, 1,
                scene.Camera().CamArgsB().buffer.Get());
        }
    }
    } // ShadowCull.Clear
    // S5: last frame's camera pyramid (t12) and the deferred list (u6); placeholders when off.
    // The CB says `on = 0` then, and the shader never reads either.
    const D3D12_CPU_DESCRIPTOR_HANDLE camHzbPrevSrv = (dec.camHzb && scene.Camera().HzbPrevSrv().ptr != 0) ? scene.Camera().HzbPrevSrv() : renderer->GetDeferredForFrame().shadowSRV;
    const D3D12_CPU_DESCRIPTOR_HANDLE camDeferredUav = cullUav_[9 * render::kFrameCount + f];
    CameraIndirectGBuffer::CameraHzbParams camHzb = scene.Camera().HzbParams();
    camHzb.gCamHzbOn = dec.camHzb ? 1u : 0u;
    // S4: the camera tables of the cull (t9..t11, u4/u5); placeholders on a frame without the
    // camera row (the shader never reads them then, the table just may not have holes).
    const D3D12_CPU_DESCRIPTOR_HANDLE camGroupSrv = (dec.gbuffer && scene.Camera().PerGroupVgCam().Valid()) ? scene.Camera().PerGroupVgCam().Srv(f) : scene.Inputs().perGroupVg.Srv(f);
    const D3D12_CPU_DESCRIPTOR_HANDLE camFlagSrv = (dec.gbuffer && scene.Inputs().casterCam.Valid()) ? scene.Inputs().casterCam.Srv(f) : scene.Inputs().casterGroup.Srv(0);
    const D3D12_CPU_DESCRIPTOR_HANDLE camFadeSrv = (dec.gbuffer && scene.Inputs().casterFade.Valid()) ? scene.Inputs().casterFade.Srv(f) : scene.Inputs().casterGroup.Srv(0);

    // Cull: frustum-test every caster into the visible list + InstanceCounts. Reads bounds from the
    // unified buffer (Step 2) when built, else the upload ring (fallback). S5b: two constant
    // buffers (b1 = the cascade HZB matrices), so the single-CBV helper does not fit -- the same
    // shape, spelled out.
    {
        GPU_SCOPE(cl, ProfilerScopes::kShadowCullCasters);
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(cbSize, render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(render::CascadeHzb::GpuParams)), render::kConstantBufferAlignment);
        auto cb2 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraIndirectGBuffer::CameraHzbParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu && cb2.cpu)
        {
            writeCB(static_cast<std::uint8_t*>(cb0.cpu));
            std::memcpy(cb1.cpu, &hzbParams_, sizeof(hzbParams_)); // the builder's snapshot (see PrepareCullPass)
            std::memcpy(cb2.cpu, &camHzb, sizeof(camHzb));         // S5: SceneRenderer's, this frame's decision applied

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.cbv[2] = cb2.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ scene.BoundsReadSrv(f), viewFrustums_.Srv(f), scene.Inputs().casterGroup.Srv(0), scene.Inputs().perGroupVg.Srv(f),
                                                          scene.Lods().CasterLodSrv(f), hzbSrv[0], hzbSrv[1], hzbSrv[2], hzbSrv[3],
                                                          camGroupSrv, camFlagSrv, camFadeSrv, camHzbPrevSrv }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[f], cullUav_[render::kFrameCount + f],
                                                          deferredListUav(), deferredCountUav(),
                                                          cullUav_[7 * render::kFrameCount + f], cullUav_[8 * render::kFrameCount + f],
                                                          camDeferredUav,
                                                          // S7: the static rows (bound always: a volatile table has no holes)
                                                          cullUav_[16 * render::kFrameCount + f], cullUav_[17 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = noSampler;
            cullMat_->Bind(cl, rc);
            // Plan S9e: x the casters, y the views (shadow_cull_cs: one thread per pair; row 0 also the camera row).
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            const UINT groupsY = (std::max(numViews, 1u) + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, groupsY, 1); }
            renderer->UAVBarrier(cl, indirectArgs_.buffer.Get());
        }
    }

    // Local-light plan S6a: the local views' non-empty records, once the cull's InterlockedAdds have landed (the UAV
    // barrier above) and before the validation copy takes the args to COPY_SOURCE.
    // Tessy N4: the records of groups with clusters go to the atlas cluster cull first, which zeroes them for the
    // compaction below (and the rows' counters start at zero). It also reads the caster ids the cull appended -- the
    // classic draw reads them through the input assembler, after a state change; this kernel needs their own barrier.
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // the claim cursors and counters of every row set start at zero
    {
        scene.Atlas().RecordClearCounters(renderer, cl, f);
    }
    if (dec.tessyAtlas)
    {
        renderer->UAVBarrier(cl, visibleList_.buffer.Get());
        if (dec.localSplit && staticVisibleList_.Valid()) { renderer->UAVBarrier(cl, staticVisibleList_.buffer.Get()); }
        scene.Atlas().RecordTessyAtlasCull(scene, renderer, cl, dec, 0u);
        renderer->UAVBarrier(cl, indirectArgs_.buffer.Get());
    }
    // The camera row: N5's G-buffer (culled by the camera frustum, taken from the classic G-buffer, by PSO run -- before
    // the merged commands' expand below reads the rows), or the cluster view alone (every cluster, nothing zeroed).
    if (dec.tessyGBuffer || dec.tessyView)
    {
        GPU_SCOPE(cl, ProfilerScopes::kTessyCameraCull);
        renderer->UAVBarrier(cl, scene.Camera().CamArgs().buffer.Get());
        renderer->UAVBarrier(cl, scene.Camera().CamVisibleList().buffer.Get());
        scene.Atlas().RecordTessyAtlasCull(scene, renderer, cl, dec, TessyAtlas::kTessyCameraRowSet);
    }
    if (dec.localCompact)
    {
        scene.Draws().RecordLocalArgsCompact(renderer, cl, dec.localRows, dec.localGapAt, dec.localGap, /*staticRows=*/false,
                                             scene.VirtualGroupCount(), scene.Mega().GroupLodMegaSrv(), cullUav_.data());
    }
    if (dec.localSplit) // S7: the static rows the same way, once the cull's adds on them have landed
    {
        renderer->UAVBarrier(cl, staticArgs_.buffer.Get());
        if (dec.tessyAtlas)
        {
            scene.Atlas().RecordTessyAtlasCull(scene, renderer, cl, dec, 1u);
            renderer->UAVBarrier(cl, staticArgs_.buffer.Get());
        }
        scene.Draws().RecordLocalArgsCompact(renderer, cl, dec.localRows, dec.localGapAt, dec.localGap, /*staticRows=*/true,
                                             scene.VirtualGroupCount(), scene.Mega().GroupLodMegaSrv(), cullUav_.data());
    }
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer)
    {
        scene.Atlas().RecordOutputBarriers(renderer, cl);
    }

    // A6: pair the camera cull's counts with the PSO-sorted static part into the bindless commands
    // (pass A). The cull's InterlockedAdds on the camera args have to land before the kernel reads.
    if (dec.gbuffer && scene.Camera().MergedPass(0))
    {
        renderer->UAVBarrier(cl, scene.Camera().CamArgs().buffer.Get());
        scene.Camera().RecordCommandExpand(renderer, cl, /*passB=*/false, cullUav_.data());
    }

    // Step 4 validation (temporary, one-shot after warmup): read back this region's args so a CPU
    // cull can be compared against them kFrameCount frames later. The decision, the snapshot and
    // the readback buffer are all the builder's (see PrepareCullPass) — what is left here is the
    // copy itself.
    if (dec.readback)
    {
        renderer->EmitPoint(cl, dec.valCopy);
        cl->CopyBufferRegion(scene.Validator().Readback(), 0, indirectArgs_.buffer.Get(),
                             static_cast<UINT64>(f) * indirectArgs_.regionBytes, indirectArgs_.regionBytes);
        if (dec.gbuffer)
        {
            cl->CopyBufferRegion(scene.Validator().Readback(), indirectArgs_.regionBytes, scene.Camera().CamArgs().buffer.Get(),
                                 static_cast<UINT64>(f) * scene.Camera().CamArgs().regionBytes, scene.Camera().CamArgs().regionBytes);
        }
        // S5: the counters as the main cull left them -- [9] is what the camera row is short by.
        if (dec.camHzb)
        {
            cl->CopyBufferRegion(scene.Validator().Readback(), indirectArgs_.regionBytes + scene.Camera().CamArgs().regionBytes, deferredCount_.buffer.Get(),
                                 static_cast<UINT64>(f) * deferredCount_.regionBytes, kHzbStatsBytes);
        }
    }

    // Step 6: leave the args in INDIRECT_ARGUMENT and the visible list as a vertex buffer so the
    // shadow passes (chained after this pass) can ExecuteIndirect + bind the per-instance stream
    // without touching state on their parallel CLs. Done every frame (harmless when the toggle is
    // off — nothing reads them); next frame's start transitions them back to UAV. Counts stays
    // UAV (Step 6 uses maxCount=1 per draw, so no count buffer is read).
    renderer->EmitPoint(cl, dec.consume);
    if (dec.tessyAtlasStats) // Tessy N4: the atlas cull's counters, read kFrameCount frames later (PollTessyAtlasStats)
    {
        scene.Atlas().RecordStatsCopy(cl, f);
    }
}

ShadowCull::DirectionalCullDecisions ShadowCull::PrepareDirectionalCullPass(GpuScene& scene,
                                                                            RenderGraphPassContext& ctx,
                                                                            D3D12_CPU_DESCRIPTOR_HANDLE planeSrv,
                                                                            std::uint32_t views,
                                                                            D3D12_GPU_VIRTUAL_ADDRESS hzbCB, bool hzb)
{
    DirectionalCullDecisions dec{};
    scene.Atlas().ClearSunFrame(); // Main_SdsmShadow reads it whatever this pass decides
    if (!ctx.renderer || planeSrv.ptr == 0 || views == 0) { return dec; }
    if (ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    if (!cullClearMat_ || !cullMat_ || scene.VirtualGroupCount() == 0 || !scene.Draws().IndirectDrawReady(scene)) { return dec; }
    if (!indirectArgs_.Valid() || !visibleList_.Valid() || !indirectCounts_.Valid()) { return dec; }
    dec.active = true;
    dec.views = views;
    dec.planeSrv = planeSrv;
    dec.hzbCB = hzbCB;
    // Occlusion S5b for SDSM. Everything the Legacy chain needs is already here -- the deferred
    // list, the counters, the pass-B pair, the tile pyramids -- and only the MATRICES differed,
    // which the analyze now writes into `hzbCB`. The two-pass structure is what makes a poor
    // predictor safe: a caster last frame's tile hid is retested against THIS frame's tile after
    // pass A, so a partition that changed shape costs a pass-B draw, never a missing shadow.
    dec.hzb = hzb && hzbCB != 0 && cullPostMat_ && HzbRingsValid() && cascadeHzb_.Ready();
    hzbCullThisFrame_ = dec.hzb;
    if (dec.hzb)
    {
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
        {
            ctx.Use(cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }

    // The main cull left these in INDIRECT_ARGUMENT / vertex-buffer; they go back to UAV for the
    // re-seed and the re-cull, then forward again for the draws. Declared here rather than assumed
    // because this pass is the SECOND writer of the same rows in one frame, and a compiled barrier
    // set that does not know that would hand the draws a stale before-state.
    // Tessy (tessy.sdsm): the partitions' records of groups with clusters through the atlas kernel's row set 3, drawn by
    // the atlas mesh shader -- the cascade atlas has the local atlases' PSO state (D16, LESS_EQUAL, S6's bias). No
    // validation-frame gate: the readback compares the MAIN cull's rows, before this pass rewrites them.
    {
        scene.Atlas().DecideSun(scene, dec, views, ctx); // R19.7: TessyAtlas's decision
    }

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(indirectCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (dec.hzb)
    {
        ctx.Use(deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (dec.tessySun) // written by the kernel here, read by Main_SdsmShadow after the consume (as the main cull leaves them)
    {
        scene.Atlas().UseForCull(ctx, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // the deferred list: in the kernel's table, never written here
    }

    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (dec.tessySun)
    {
        scene.Atlas().UseForDraws(ctx, /*camDeferred=*/true);
        dec.tessySunStats = scene.Atlas().PrepareStatsCopy(ctx); // the frame's slot holds the SDSM part too
    }
    return dec;
}

void ShadowCull::RecordSdsmCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                    const CullPostDecisions& dec, D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    if (!renderer || !cl || !dec.active || hzbCB == 0) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = cullCastersThisFrame_;
    const std::uint32_t numGroups = scene.VirtualGroupCount();
    const std::uint32_t hzbViews = render::CascadeHzb::kCascades;

    renderer->EmitPoint(cl, dec.base);
    if (numCasters > 0 && numGroups > 0)
    {
        struct CullCB { std::uint32_t numCasters, numViews, numGroups, pad; };
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CullCB)),
                                                              render::kConstantBufferAlignment);
        if (cb0.cpu)
        {
            const CullCB c{ numCasters, hzbViews, numGroups, 0u };
            std::memcpy(cb0.cpu, &c, sizeof(c));

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            // b1 is the GPU-WRITTEN block: this frame's partition matrices, already z-flipped by
            // the analyze. shadow_cull_post_cs.hlsl cannot tell it from a CPU upload.
            rc.cbv[1] = hzbCB;
            rc.srvTable[0] = renderer->StageSrvUavTable({ scene.BoundsReadSrv(f), scene.Inputs().casterGroup.Srv(0), scene.Inputs().perGroupVg.Srv(f), scene.Lods().CasterLodSrv(f),
                                                          cascadeHzb_.Srv(0), cascadeHzb_.Srv(1), cascadeHzb_.Srv(2), cascadeHzb_.Srv(3) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[5 * render::kFrameCount + f], cullUav_[6 * render::kFrameCount + f],
                                                          cullUav_[3 * render::kFrameCount + f], cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            cullPostMat_->Bind(cl, rc);
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, indirectArgsB_.buffer.Get());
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

void ShadowCull::RecordDirectionalCull(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                       const DirectionalCullDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }

    const std::uint32_t numGroups = scene.VirtualGroupCount();
    // The SAME caster set the main cull walked this frame: the two must agree, or a row cleared
    // with one stride and filled with another puts a caster id in another group's slice.
    const std::uint32_t numCasters = cullCastersThisFrame_;

    // THE POINTS ARE EMITTED WHATEVER THE DATA SAYS. A body that early-returns past a point it
    // declared leaves the compiled barriers for that point unrecorded, and the compile's model is
    // then one transition ahead of the GPU -- silent corruption for every later user of those
    // buffers. The barrier comparator caught exactly this here ("pass=30 SKIPPED (body performed
    // nothing - registration unverified)") on the frames before the caster set exists. Same shape
    // as RecordCullPost: emit, guard only the work between.
    renderer->EmitPoint(cl, dec.base);
    // Every exit: tessy.sdsm's cull (the rows as re-culled, or none -- empty runs, so Main_SdsmShadow never draws a stale
    // frame's args), the consume, and the SDSM counters' copy behind the main cull's in the frame's readback slot.
    const auto finish = [&](bool recull)
    {
        if (dec.tessySun) { scene.Atlas().RecordTessySunCull_(scene, renderer, cl, dec, /*empty=*/!recull); }
        renderer->EmitPoint(cl, dec.consume);
        if (dec.tessySun && dec.tessySunStats)
        {
            scene.Atlas().RecordSunStatsCopy(cl, f);
        }
    };
    if (numCasters == 0 || numGroups == 0)
    {
        finish(false);
        return;
    }

    // shadow_cull_cs.hlsl's CullParams: cascade rows only, so no split, no camera row, nothing local (S7, S9e).
    auto writeCB = [&](std::uint8_t* dst)
    {
        ShadowCullCB c{};
        c.gNumCasters = numCasters;
        c.gNumViews = dec.views;
        c.gNumGroups = numGroups;
        std::memcpy(dst, &c, sizeof(c));
    };
    const UINT cbSize = static_cast<UINT>(sizeof(ShadowCullCB));
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    const D3D12_CPU_DESCRIPTOR_HANDLE deferredCountUav = cullUav_[4 * render::kFrameCount + f];

    // Re-seed rows [0, views): the clear's threads are (group, view row) (R17.7), so a smaller numViews IS the
    // sub-range -- no shader change.
    // It also re-zeroes DeferredCount[0..views), the CASCADE counters; the camera's ([8]..[10])
    // are past that and untouched, which is what keeps the camera HZB path intact.
    RecordComputeDispatch(renderer, cl, cullClearMat_.get(), cbSize, writeCB,
        { scene.Inputs().perGroupVg.Srv(f) },
        { cullUav_[f], cullUav_[2 * render::kFrameCount + f], deferredCountUav },
        noSampler,
        numGroups, dec.views,
        indirectArgs_.buffer.Get());

    // Re-cull them against the GPU-written partition boxes. The camera row is off (camView = ~0)
    // and the CAMERA HZB is off; the CASCADE HZB is on whenever `dec.hzb` says so, and then b1 is
    // the block the analyze wrote -- prev matrices from last frame's partitions, this frame's from
    // this frame's, both already z-flipped. shadow_cull_cs.hlsl is untouched either way.
    {
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(cbSize, render::kConstantBufferAlignment);
        auto cb2 = renderer->GetFrameResource()->AllocDynamic(
            static_cast<UINT>(sizeof(CameraIndirectGBuffer::CameraHzbParams)), render::kConstantBufferAlignment);
        // Same rule as above: an allocation failure skips the WORK, never the point.
        if (!cb0.cpu || !cb2.cpu) { finish(false); return; }
        writeCB(static_cast<std::uint8_t*>(cb0.cpu));
        CameraIndirectGBuffer::CameraHzbParams camOff{};
        camOff.gCamHzbOn = 0u;
        camOff.gCamHzbPrevValid = 0u;
        std::memcpy(cb2.cpu, &camOff, sizeof(camOff));

        D3D12_GPU_VIRTUAL_ADDRESS cullHzbCB = dec.hzbCB;
        if (!dec.hzb)
        {
            // Not this frame: an all-zero block, whose `on` is 0. Allocated rather than reusing
            // the GPU one, because that one's `on` says otherwise.
            auto cb1 = renderer->GetFrameResource()->AllocDynamic(
                static_cast<UINT>(sizeof(render::CascadeHzb::GpuParams)), render::kConstantBufferAlignment);
            if (!cb1.cpu) { finish(false); return; }
            render::CascadeHzb::GpuParams hzbOff{};
            hzbOff.gHzbOn = 0u;
            std::memcpy(cb1.cpu, &hzbOff, sizeof(hzbOff));
            cullHzbCB = cb1.gpu;
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE stand = renderer->GetDeferredForFrame().shadowSRV;
        const auto pyramid = [&](unsigned c)
        {
            return (dec.hzb && cascadeHzb_.Srv(c).ptr != 0) ? cascadeHzb_.Srv(c) : stand;
        };
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& rc = h.ref();
        rc.cbv[0] = cb0.gpu;
        rc.cbv[1] = cullHzbCB;
        rc.cbv[2] = cb2.gpu;
        // t1 is THE difference from the main cull: the planes Main_SdsmAnalyze wrote, instead of
        // the CPU ring. The camera tables stand in with any valid descriptor (the shader reads
        // none of them here); t5..t8 are the real tile pyramids when the occlusion test is on.
        rc.srvTable[0] = renderer->StageSrvUavTable({ scene.BoundsReadSrv(f), dec.planeSrv, scene.Inputs().casterGroup.Srv(0),
                                                      scene.Inputs().perGroupVg.Srv(f), scene.Lods().CasterLodSrv(f),
                                                      pyramid(0), pyramid(1), pyramid(2), pyramid(3),
                                                      scene.Inputs().perGroupVg.Srv(f), scene.Inputs().casterGroup.Srv(0),
                                                      scene.Inputs().casterGroup.Srv(0), stand }).gpu;
        rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[f], cullUav_[render::kFrameCount + f],
                                                      cullUav_[3 * render::kFrameCount + f], deferredCountUav,
                                                      cullUav_[7 * render::kFrameCount + f],
                                                      cullUav_[8 * render::kFrameCount + f],
                                                      cullUav_[9 * render::kFrameCount + f],
                                                      cullUav_[16 * render::kFrameCount + f], // S7: unread (split 0)
                                                      cullUav_[17 * render::kFrameCount + f] }).gpu;
        rc.samplerTable[0] = noSampler;
        cullMat_->Bind(cl, rc);
        // Plan S9e: one thread per (caster, view), as the main cull (four cascade rows -> one group row).
        const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
        const UINT groupsY = (std::max(dec.views, 1u) + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
        if (groupsX > 0) { cl->Dispatch(groupsX, groupsY, 1); }
        renderer->UAVBarrier(cl, indirectArgs_.buffer.Get());
    }

    finish(true);
}

void ShadowCull::RecordCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                const CullPostDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = cullCastersThisFrame_;
    const std::uint32_t numGroups = scene.VirtualGroupCount();
    const std::uint32_t hzbViews = render::CascadeHzb::kCascades;

    renderer->EmitPoint(cl, dec.base);
    if (numCasters > 0 && numGroups > 0)
    {
        struct CullCB { std::uint32_t numCasters, numViews, numGroups, pad; };
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CullCB)), render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(render::CascadeHzb::GpuParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu)
        {
            const CullCB c{ numCasters, hzbViews, numGroups, 0u };
            std::memcpy(cb0.cpu, &c, sizeof(c));
            // The same snapshot as the main cull's: the post cull reads only `viewProj` (this
            // frame's matrices) and the rect/size, which do not change between the two.
            std::memcpy(cb1.cpu, &hzbParams_, sizeof(hzbParams_));

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ scene.BoundsReadSrv(f), scene.Inputs().casterGroup.Srv(0), scene.Inputs().perGroupVg.Srv(f), scene.Lods().CasterLodSrv(f),
                                                          cascadeHzb_.Srv(0), cascadeHzb_.Srv(1), cascadeHzb_.Srv(2), cascadeHzb_.Srv(3) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cullUav_[5 * render::kFrameCount + f], cullUav_[6 * render::kFrameCount + f],
                                                          cullUav_[3 * render::kFrameCount + f], cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            cullPostMat_->Bind(cl, rc);
            // numthreads(8, 8, 1): x walks the deferred list, y the four cascades -- one group row.
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, indirectArgsB_.buffer.Get());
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

// R19.7: the cull's kernels, once with the GPU scene's shader resources (GpuScene::EnsureShaderResources' blocks): the
// clear and the cull (both needed: false without them), S5b's post cull and the GI scatter (optional).
bool ShadowCull::CreateShaders(Renderer* renderer)
{
    auto* mm = renderer->GetMaterialManager();
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_clear_cs.hlsl";
        cd.csEntry = "CSMain";
        cullClearMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_cs.hlsl";
        cd.csEntry = "CSMain";
        cullMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // S5b: the cascade HZB post cull. Optional -- without it the main cull never defers.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_cull_post_cs.hlsl";
        cd.csEntry = "CSMain";
        cullPostMat_ = mm->GetOrCreateCompute(renderer, cd);
        if (!cullPostMat_ || !cullPostMat_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::RenderShadow, "shadow_cull_post_cs.hlsl did not build a PSO; cascade HZB cull off");
            cullPostMat_.reset();
        }
    }
    // Step 4 (GI→VSM): the GI-scatter compute that folds each GPU-instanced object's per-instance
    // transforms into the unified caster buffers. Optional — a failure just leaves GI on the CPU tail.
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/shadow_gi_scatter_cs.hlsl";
        cd.csEntry = "CSMain";
        giScatterMat_ = mm->GetOrCreateCompute(renderer, cd);
    }
    const bool cullOk = cullClearMat_ && cullClearMat_->GetPipelineState() &&
                        cullMat_ && cullMat_->GetPipelineState();
    if (!cullOk)
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "cull compute PSO creation FAILED (shader compile?)");
        cullClearMat_.reset();
        cullMat_.reset();
    }
    if (!giScatterMat_ || !giScatterMat_->GetPipelineState())
    {
        LOG_ERROR(logging::LogCategory::RenderShadow, "GI-scatter PSO creation FAILED (GI stays on the CPU tail)");
        giScatterMat_.reset();
    }
    return cullOk;
}

// R19.7: the cull's rings (were GpuScene::AllocateFrameBuffers_' lines): `numViews` = the view capacity
// (render::MaxShadowViews), `groups` the virtual groups, `casters` every caster (static + GI).
void ShadowCull::AllocateFrameBuffers(Renderer* renderer, std::size_t numViews, std::size_t groups, std::size_t casters)
{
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
    render::EnsureFrameUavRing(renderer, indirectArgs_, numViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.IndirectArgs");
    render::EnsureFrameUavRing(renderer, visibleList_, numViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.VisibleList");
    render::EnsureFrameUavRing(renderer, indirectCounts_, numViews * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.IndirectCounts");
    // Local-light plan S6a: the atlas local views' compacted rows (non-empty records, mega offsets) and their counts,
    // written by shadow_args_compact_cs after the cull, read by ExecuteIndirect -- they rest where the draws read them.
    // Both are RAW views per region, and a RAW view's first element must sit on 16 bytes: 138 views x 4 B = 552 put
    // region 1 of the counts at element 138, which the debug layer rejects (and Release crashed on), so round up.
    {
        const size_t localViews = numViews - render::kShadowViewCascades;
        const auto align16 = [](size_t bytes) { return (bytes + 15u) & ~static_cast<size_t>(15u); };
        render::EnsureFrameUavRing(renderer, localArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalArgs");
        render::EnsureFrameUavRing(renderer, localCounts_, align16(localViews * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalCounts");
        // S7: the same pair again for the local views' STATIC casters (the cull's split rows) and its compacted twin.
        render::EnsureFrameUavRing(renderer, staticArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.StaticArgs");
        render::EnsureFrameUavRing(renderer, staticVisibleList_, align16(localViews * casters * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.StaticVisibleList");
        render::EnsureFrameUavRing(renderer, localStaticArgs_, align16(localViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalStaticArgs");
        render::EnsureFrameUavRing(renderer, localStaticCounts_, align16(localViews * sizeof(std::uint32_t)), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.LocalStaticCounts");
    }
    // S5b: the cascade HZB cull's buffers -- cascade rows only, otherwise the layout of the pair
    // above. The counters rest in UAV (the cull-clear zeroes them every frame, tested or not).
    {
        const size_t hzbViews = render::CascadeHzb::kCascades;
        render::EnsureFrameUavRing(renderer, deferredList_, hzbViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.DeferredList");
        render::EnsureFrameUavRing(renderer, deferredCount_, kHzbStatsBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"ShadowGpuData.DeferredCount");
        render::EnsureFrameUavRing(renderer, indirectArgsB_, hzbViews * groups * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, L"ShadowGpuData.IndirectArgsB");
        render::EnsureFrameUavRing(renderer, visibleListB_, hzbViews * casters * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, L"ShadowGpuData.VisibleListB");
    }
}

// R19.7: GpuScene::RebuildCullDescriptors, verbatim -- the camera's rings sit in the same table (sets 7-13).
void ShadowCull::RebuildDescriptors(Renderer* renderer, const CameraIndirectGBuffer& cam)
{
    cullUav_.fill({});
    cullUavHeap_.Reset();
    if (!renderer || !renderer->GetDevice()) { return; }
    if (!indirectArgs_.Valid() || !visibleList_.Valid() || !indirectCounts_.Valid()) { return; }

    ID3D12Device* dev = renderer->GetDevice();
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = static_cast<UINT>(kCullUavSets * render::kFrameCount);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(gpu::CreateDescriptorHeap(dev, &hd, MemTag::ShadowGpuData, L"ShadowGpuData.CullUavHeap", IID_PPV_ARGS(cullUavHeap_.GetAddressOf()))) || !cullUavHeap_)
    {
        cullUavHeap_.Reset();
        return;
    }
    const UINT incr = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = cullUavHeap_->GetCPUDescriptorHandleForHeapStart();
    auto slotHandle = [&](UINT slot) { D3D12_CPU_DESCRIPTOR_HANDLE h{ base.ptr + static_cast<SIZE_T>(slot) * incr }; return h; };

    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        // args: RAW UAV covering region f (byte-addressable for InterlockedAdd + Store).
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (indirectArgs_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(indirectArgs_.regionBytes / 4);
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(f);
            dev->CreateUnorderedAccessView(indirectArgs_.buffer.Get(), nullptr, &ud, h);
            cullUav_[f] = h;
        }
        // visibleList: structured uint UAV, region f.
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (visibleList_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(visibleList_.regionBytes / 4);
            ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(render::kFrameCount + f);
            dev->CreateUnorderedAccessView(visibleList_.buffer.Get(), nullptr, &ud, h);
            cullUav_[render::kFrameCount + f] = h;
        }
        // counts: structured uint UAV, region f.
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = static_cast<UINT64>(f) * (indirectCounts_.regionBytes / 4);
            ud.Buffer.NumElements = static_cast<UINT>(indirectCounts_.regionBytes / 4);
            ud.Buffer.StructureByteStride = sizeof(std::uint32_t);
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(2 * render::kFrameCount + f);
            dev->CreateUnorderedAccessView(indirectCounts_.buffer.Get(), nullptr, &ud, h);
            cullUav_[2 * render::kFrameCount + f] = h;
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
                cullUav_[set * render::kFrameCount + f] = h;
            }
            else
            {
                cullUav_[set * render::kFrameCount + f] = cullUav_[f];
            }
        };
        structuredUint(deferredList_, 3);
        structuredUint(deferredCount_, 4);
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(5 * render::kFrameCount + f);
            if (indirectArgsB_.Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (indirectArgsB_.regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(indirectArgsB_.regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(indirectArgsB_.buffer.Get(), nullptr, &ud, h);
                cullUav_[5 * render::kFrameCount + f] = h;
            }
            else
            {
                cullUav_[5 * render::kFrameCount + f] = cullUav_[f];
            }
        }
        structuredUint(visibleListB_, 6);
        // S4: the camera's args (RAW) + visible list.
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(7 * render::kFrameCount + f);
            if (cam.CamArgs().Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cam.CamArgs().regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(cam.CamArgs().regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(cam.CamArgs().buffer.Get(), nullptr, &ud, h);
                cullUav_[7 * render::kFrameCount + f] = h;
            }
            else
            {
                cullUav_[7 * render::kFrameCount + f] = cullUav_[f];
            }
        }
        structuredUint(cam.CamVisibleList(), 8);
        // S5: the camera's deferred list, pass B's args (RAW) + visible list.
        structuredUint(cam.CamDeferred(), 9);
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE h = slotHandle(10 * render::kFrameCount + f);
            if (cam.CamArgsB().Valid())
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R32_TYPELESS;
                ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = static_cast<UINT64>(f) * (cam.CamArgsB().regionBytes / 4);
                ud.Buffer.NumElements = static_cast<UINT>(cam.CamArgsB().regionBytes / 4);
                ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                dev->CreateUnorderedAccessView(cam.CamArgsB().buffer.Get(), nullptr, &ud, h);
                cullUav_[10 * render::kFrameCount + f] = h;
            }
            else
            {
                cullUav_[10 * render::kFrameCount + f] = cullUav_[f];
            }
        }
        structuredUint(cam.CamVisibleListB(), 11);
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
                cullUav_[set * render::kFrameCount + f] = h;
            }
            else
            {
                cullUav_[set * render::kFrameCount + f] = cullUav_[f];
            }
        };
        rawUav(cam.CamCmds(), 12);
        rawUav(cam.CamCmdsB(), 13);
        rawUav(localArgs_, 14);   // S6a
        rawUav(localCounts_, 15);
        rawUav(staticArgs_, 16);  // S7
        structuredUint(staticVisibleList_, 17);
        rawUav(localStaticArgs_, 18);
        rawUav(localStaticCounts_, 19);
    }
}

void ShadowCull::SetActiveSlots(const render::ActiveShadowSlots& slots, std::uint32_t builtViews)
{
    // S9e: never past the rows the last rebuild made (a capacity growth rebuilds them before the frame that uses it).
    activeSlots_ = slots.ClampedTo(std::max(builtViews, render::kVsmShadowViews));
}

void ShadowCull::UpdateViewFrustums(Renderer* renderer, const Frustum* const* frustums, size_t count,
                                    const render::LocalViewCull* const* local)
{
    if (!renderer) { return; }
    if (count == 0 || !frustums)
    {
        viewFrustumCount_ = 0;
        return;
    }

    if (!render::EnsureFrameRing(renderer, viewFrustums_, count, sizeof(render::ShadowViewFrustum), L"ShadowGpuData.ViewFrustums"))
    {
        viewFrustumCount_ = 0;
        return;
    }
    viewFrustumCount_ = static_cast<std::uint32_t>(count);

    // Build into a CPU mirror (kept for Step 4 validation), then upload to this frame's region.
    // The frustum buffer is fully rewritten each frame (views move every frame). An inactive/
    // invalid slot gets a reject-all sentinel plane (0,0,0,-1): signedDist=-1, projRadius=0 ->
    // culled, so the cull emits zero for that slot (matches a cleared shadow view).
    cpuViewFrustums_.assign(count, render::ShadowViewFrustum{});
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
        cpuViewFrustums_[i] = vf;
    }

    const UINT region = renderer->GetCurrentFrameIndex();
    if (region < render::kFrameCount)
    {
        auto* base = reinterpret_cast<render::ShadowViewFrustum*>(viewFrustums_.Region(region));
        std::memcpy(base, cpuViewFrustums_.data(), count * sizeof(render::ShadowViewFrustum));
    }
    // Tessy N7e: per view, the eye (the light) and its texels per unit at distance 1 over tessy.lodShadowTexels -- the
    // lamps' atlases cut the cluster DAG by it (tessy_atlas_cull_cs ViewDag); w 0 = no cut (not a local view, VSM).
    if (render::EnsureFrameRing(renderer, viewDag_, count, sizeof(DirectX::XMFLOAT4), L"ShadowGpuData.ViewDag"))
    {
        cpuViewDag_.assign(count, DirectX::XMFLOAT4{ 0.0f, 0.0f, 0.0f, 0.0f });
        const float texels = std::max(tessy::g_lodShadowTexels, 0.01f);
        for (size_t i = 0; i < count; ++i)
        {
            if (!local || !local[i] || !render::IsLocalShadowView(static_cast<unsigned>(i))) { continue; }
            DirectX::XMFLOAT4 d = local[i]->dag;
            d.w /= texels;
            cpuViewDag_[i] = d;
        }
        if (region < render::kFrameCount)
        {
            std::memcpy(viewDag_.Region(region), cpuViewDag_.data(), count * sizeof(DirectX::XMFLOAT4));
        }
    }
    // Tessy: per view, the matrix the lamp's atlas draw projects with and its viewport -- the cluster cull drops a cluster
    // whose box holds no texel centre of it (tessy_atlas_cull_cs ViewRects; size 0 = no test: not a lamp's view).
    static_assert(sizeof(TessyViewRectGpu) == 80, "tessy_atlas_cull_cs.hlsl TessyViewRect");
    if (render::EnsureFrameRing(renderer, viewRect_, count, sizeof(TessyViewRectGpu), L"ShadowGpuData.ViewRect"))
    {
        cpuViewRect_.assign(count, TessyViewRectGpu{});
        for (size_t i = 0; i < count; ++i)
        {
            if (!local || !local[i] || !render::IsLocalShadowView(static_cast<unsigned>(i))) { continue; }
            cpuViewRect_[i].viewProj = local[i]->viewProj;
            cpuViewRect_[i].size = DirectX::XMFLOAT4(local[i]->rectTexels, local[i]->rectTexels, 0.0f, 0.0f);
        }
        if (region < render::kFrameCount)
        {
            std::memcpy(viewRect_.Region(region), cpuViewRect_.data(), count * sizeof(TessyViewRectGpu));
        }
    }
}

void ShadowCull::Reset()
{
    viewFrustumCount_ = 0;
    cpuViewFrustums_.clear();
    // S5b: the pyramids hold the OLD level's tiles; the next frames' culls treat every caster as
    // visible until a fresh build lands (two-pass makes even a stale pyramid safe, but there is no
    // reason to test against it).
    cascadeHzb_.Invalidate();
    hzbCullThisFrame_ = false;
    hzbStats_.fill(0);
}

// The camera's post pass (Main_CamCullPost) shares the counters and their readback ring.
void ShadowCull::UseDeferredCount(RenderGraphPassContext& ctx, D3D12_RESOURCE_STATES state) const
{
    ctx.Use(deferredCount_.buffer.Get(), state);
}

bool ShadowCull::PrepareHzbStatsCopy(RenderGraphPassContext& ctx)
{
    EnsureHzbStatsReadback(ctx.renderer ? ctx.renderer->GetDevice() : nullptr);
    const bool stats = hzbStatsReadback_ != nullptr;
    if (stats)
    {
        const UINT f = ctx.renderer->GetCurrentFrameIndex();
        ctx.Use(deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
    }
    return stats;
}

void ShadowCull::RecordHzbStatsCopy(ID3D12GraphicsCommandList* cl, UINT f)
{
    cl->CopyBufferRegion(hzbStatsReadback_.Get(), static_cast<UINT64>(f) * kHzbStatsBytes,
                         deferredCount_.buffer.Get(), static_cast<UINT64>(f) * deferredCount_.regionBytes, kHzbStatsBytes);
}

bool ShadowCull::GiScatterReady() const
{
    return giScatterMat_ && giScatterMat_->GetPipelineState();
}
