// ShadowGpuData: the per-frame GPU culls -- the shadow views' and the camera's rows (PrepareCullPass / RecordCull),
// the sun's SDSM partitions, the cascades' light-space HZB pass B, its stats.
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
static_assert(sizeof(ShadowCullCB::gWindRigid) == sizeof(ShadowGpuData::ViewMask), "a ViewMask is gWindRigid's rows");
static_assert(sizeof(ShadowCullCB) == 48 + sizeof(ShadowGpuData::ViewMask),
              "ShadowCullCB mirrors shadow_cull_cs.hlsl's CullParams");

// Mirrors the rule above for the VSM single-draw permutations. MaskedShadowsActive() keys off the
// LOOP path's masked PSO on purpose: it answers "does this caster set contain masked groups", and
// both permutation pairs are built from the same source, so they succeed or fail together in
// practice. A null here is handled by the caller (it keeps the per-page loop).
ShadowGpuData::CullDecisions ShadowGpuData::PrepareCullPass(RenderGraphPassContext& ctx)
{
    // pass-flow S7a: this used to MIRROR RecordCull in body order, including every one of its
    // early returns, and the two shared a pair of predicate helpers so they could not drift.
    // Now it DECIDES: the gates below are the pass's gates, the declarations are made from those
    // decisions, and RecordCull is handed the same values. Registering on a frame the body will
    // skip advances the compile past barriers nobody emits, which is a wrong before-state for the
    // next pass that touches them (measured: VsmPageRender reading IndirectArgs right after a
    // level switch, when the cull bails on count_ == 0).
    CullDecisions dec{};
    camGbuf_.cmdFrameReady_ = false; // A6: decided below for this frame; a frame the cull skips has no merged draws
    camGbuf_.cmdMerge_ = { false, false };
    draws_.localCompactFrame_ = false; // S6a: likewise -- a frame the cull skips has no compacted rows
    tessyAtlas_.tessySunFrame_ = false;     // tessy.sdsm: decided by Main_SdsmCull's builder, after this one
    tessyAtlas_.tessyCountersCleared_ = false;
    draws_.localCompactViews_ = 0;
    draws_.localSplitFrame_ = false;   // S7: and no static rows
    tessyAtlas_.tessyViewFrame_ = false;    // Tessy: and no cluster view for Main_DebugDraw
    camGbuf_.tessyGbufFrame_ = false;    // Tessy N5: and no cluster G-buffer
    camGbuf_.tessyGbufRows_ = 0;
    camGbuf_.tessyCamHzbFrame_ = false;
    if (!cull_.cullClearMat_ || !cull_.cullMat_) { return dec; }
    if (count_ == 0 || numMeshGroups_ == 0) { return dec; }
    // S9e: `--set shadow.cullValidate:1` -- the one-shot validation once more, at whatever the view is now.
    if (render::g_shadowCullRevalidate && validator_.Done())
    {
        render::g_shadowCullRevalidate = false;
        validator_.Restart();
    }
    // A6: this frame's GroupMask copy for the bindless masked PSO (heap indices change with
    // streaming swaps and fades). Main-thread builder, before any shadow pass records.
    RefreshGroupMaskForFrame(ctx.renderer);
    // A6: the merged G-buffer's static command part (VBV/IBV/SurfaceParams/LOD per command).
    FillGBufferCommandsForFrame(ctx.renderer);
    if (!cull_.indirectArgs_.Valid() || !cull_.visibleList_.Valid() || !cull_.indirectCounts_.Valid()) { return dec; }
    if (!bounds_.Valid() || !cull_.viewFrustums_.Valid() || !casterGroup_.Valid() || !perGroup_.Valid() ||
        !perGroupVg_.Valid()) { return dec; }
    if (!cull_.cullUavHeap_) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    dec.active = true;

    // S5b, decided FIRST because its declarations belong to the base point: the cascade casters
    // are HZB-tested when the pyramids are live (Scene's SetCascadeHzbViews said so), the rings
    // exist, and this is not a validation-readback frame -- the CPU reference of that readback is
    // the frustum alone, so a frame with the HZB stage would read as a MISMATCH. `readback`
    // proper is decided below with the same inputs; on the one frame the two could disagree
    // (readback allocation failed) the HZB stage merely sits out a frame.
    {
        const bool readbackWanted = validator_.Idle() && !IsGiIndirectActive() &&
                                    ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
        dec.hzb = cull_.cascadeHzb_.Active() && HzbRingsValid() && cull_.cullPostMat_ != nullptr && !readbackWanted;
    }
    cull_.hzbCullThisFrame_ = dec.hzb;
    // S4: the camera row -- Scene's decision for the frame, provided the camera rings exist and
    // this frame's tables put something in a bucket. Independent of the validation frame: the
    // camera row is validated against its own snapshot (see below).
    dec.gbuffer = camGbuf_.gbufferIndirectFrame_ && camGbuf_.camArgs_.Valid() && camGbuf_.camVisibleList_.Valid() && camGbuf_.perGroupVgCam_.Valid() &&
                  casterCam_.Valid() && casterFade_.Valid() && numVirtualGroups_ > 0 && camGbuf_.camListCount_ > 0;
    // S5: the camera candidates are also tested against last frame's pyramid when SceneRenderer
    // said the pyramids are live (SetCameraHzb), the post-cull PSO and the rings exist. A frame
    // with an invalid previous pyramid (cut, resize, first frame) still runs the three passes --
    // the main cull defers nothing then (prevValid = 0), pass B is empty, and the frame's shape
    // does not depend on history. The validation readback is NOT skipped: the camera row's CPU
    // reference adds the deferred counters back (see PollValidation).
    // Tessy's cluster view reads the camera row, so every caster the camera draws must be IN it: pass B (the casters
    // last frame's pyramid hid) does not run while the view is asked for.
    const bool tessyViewWanted = tessy::g_enabled && tessy::g_debugView != 0u && dec.gbuffer;
    dec.camHzb = !tessyViewWanted && dec.gbuffer && camGbuf_.camHzbParams_.gCamHzbOn != 0u && camGbuf_.camCullPostMat_ != nullptr &&
                 camGbuf_.camDeferred_.Valid() && camGbuf_.camArgsB_.Valid() && camGbuf_.camVisibleListB_.Valid() && cull_.deferredCount_.Valid() &&
                 camGbuf_.camHzbPrev_ != nullptr && camGbuf_.camHzbCur_ != nullptr && camGbuf_.camHzbPrevSrv_.ptr != 0 && camGbuf_.camHzbCurSrv_.ptr != 0;
    camGbuf_.camHzbThisFrame_ = dec.camHzb;
    // The matrices and the prev-valid bits as they stand NOW: the Main_CsmHzb builder, which runs
    // after this one and before any record, marks this frame's pyramids built, and a record-time
    // read would take that mark for last frame's.
    cull_.cascadeHzb_.FillParams(cull_.hzbParams_, dec.hzb);
    {
        std::uint32_t mask = 0;
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c) { mask |= cull_.hzbParams_.gHzbPrevValid[c] ? (1u << c) : 0u; }
        if (mask != cull_.hzbPrevValidMask_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "cascade hzb cull: on={} prev-valid cascades {}{}{}{} (frame {})",
                     dec.hzb ? 1 : 0, (mask & 1u) ? '0' : '-', (mask & 2u) ? '1' : '-', (mask & 4u) ? '2' : '-',
                     (mask & 8u) ? '3' : '-', ctx.renderer->GetTotalFrameNumber());
            cull_.hzbPrevValidMask_ = mask;
        }
    }

    // Local-light plan S6a: the atlas local views' rows compacted for one ExecuteIndirect each. Atlas modes only (VSM
    // renders the local views from these rows per page), with the mega buffer the compacted records point into. The
    // draws ask draws_.localCompactFrame_, set HERE on the main thread like camGbuf_.cmdMerge_ (they record on workers in parallel).
    {
        const std::uint32_t views = cull_.activeViews_ > render::kShadowViewCascades ? cull_.activeViews_ - render::kShadowViewCascades : 0u;
        dec.localCompact = render::g_localShadowCompact && !render::VsmActive() && views > 0u &&
                           draws_.localCompactMat_ && draws_.localCompactMat_->GetPipelineState() &&
                           cull_.localArgs_.Valid() && cull_.localCounts_.Valid() &&
                           MegaReady() && megaVB_.Get() && megaIB_.Get() && GroupLodMegaSrv().ptr != 0;
        dec.localViews = dec.localCompact ? views : 0u;
        draws_.localCompactFrame_ = dec.localCompact;
        draws_.localCompactViews_ = dec.localViews;
        // Local-light plan S7: the local views' static casters in their own rows, for the shadow cache. Never on the
        // validation-readback frame (decided the same way below): the CPU reference counts every caster in one row.
        const bool readbackWanted = validator_.Idle() && !IsGiIndirectActive() &&
                                    ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
        dec.localSplit = dec.localCompact && render::g_localShadowCache && !readbackWanted &&
                         cull_.staticArgs_.Valid() && cull_.staticVisibleList_.Valid() && cull_.localStaticArgs_.Valid() &&
                         cull_.localStaticCounts_.Valid();
        draws_.localSplitFrame_ = dec.localSplit;
        // Plan S9e: the radius threshold's inputs, this frame's (atlas modes only -- VSM caches pages, UE skips it there).
        dec.localCamPos = cull_.localCamPos_;
        dec.localRadiusSq = render::VsmActive() ? 0.0f : cull_.localRadiusThresholdSq_;
        // The wind range only splits rows, so only a split frame reads it (VSM never splits).
        if (dec.localSplit) { dec.localWindRigid = cull_.localWindRigid_; } else { dec.localWindRigid.fill(0u); }
        dec.tessyStaticViews = cull_.localStaticDrawn_;
        // Tessy N4: the atlas views' clusters. The mesh shader draws them (no VS path here), so it needs one; never on
        // the validation-readback frame (the kernel zeroes the records it takes, and the readback compares the rows
        // with a CPU count). The views' wind is filled in by the pass builder (SceneRenderer_Shadows.cpp BuildSunShadows).
        Material* atlasMat = MaskedShadowsActive() ? draws_.tessyAtlasMeshMaskedMat_.get() : draws_.tessyAtlasMeshMat_.get();
        dec.tessyAtlas = tessy::g_enabled && tessy::g_atlas && dec.localCompact && !readbackWanted && TessyReady() &&
                         tessyAtlas_.tessyAtlasCullMat_ && atlasMat && atlasMat->GetPipelineState() && tessyAtlas_.tessyAtlasHeap_ &&
                         dec.localViews <= render::kShadowViewCeiling && ctx.renderer &&
                         ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
        draws_.tessyAtlasFrame_ = dec.tessyAtlas;
        // Tessy N7e: the atlas views cut the cluster DAG (tessy.lod) by each view's light and texels (cull_.viewDag_).
        dec.tessyAtlasDag = dec.tessyAtlas && tessy::g_lod && tessyTables_.DagGroups() > 0u && cull_.viewDag_.Valid();
        if (!readbackWanted && dec.tessyAtlasDag != tessyAtlas_.tessyAtlasDagLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the lamps' atlases draw {} (frame {})",
                     dec.tessyAtlasDag ? "the cluster DAG's cut" : "the discrete LODs", ctx.renderer->GetTotalFrameNumber());
            tessyAtlas_.tessyAtlasDagLogged_ = dec.tessyAtlasDag;
        }
        {
            const char* verdict = dec.tessyAtlas ? "on" : !tessy::g_enabled ? "off (tessy.enabled 0)"
                : !tessy::g_atlas ? "off (tessy.atlas 0)"
                : !dec.localCompact ? "classic -- no compacted atlas views this frame (VSM, or the compaction is off)"
                : readbackWanted ? nullptr // the one validation frame: not an event
                : !TessyReady() ? "classic -- no caster mesh has clusters"
                : (!atlasMat || !tessyAtlas_.tessyAtlasCullMat_) ? "classic -- no atlas mesh shader PSO (no mesh shader tier, or it failed)"
                : "classic -- the buffers or the DispatchMesh signature are missing";
            if (verdict && verdict != tessyAtlas_.tessyAtlasLogged_)
            {
                LOG_INFO(logging::LogCategory::RenderShadow, "tessy.atlas: {} (frame {})", verdict, ctx.renderer->GetTotalFrameNumber());
                tessyAtlas_.tessyAtlasLogged_ = verdict;
            }
        }
    }
    // Tessy's cluster view: the same kernel on the camera's row (row set 2: no cull, nothing zeroed, each record
    // carrying its cluster), drawn in colour by Main_DebugDraw. Independent of the atlas path (VSM has no atlases).
    {
        Material* viewMat = MaskedShadowsActive() ? tessyAtlas_.tessyViewMaskedMat_.get() : tessyAtlas_.tessyViewMat_.get();
        const bool viewPso = tessyAtlas_.tessyAtlasCullMat_ && viewMat && viewMat->GetPipelineState();
        dec.tessyView = tessyViewWanted && TessyReady() && viewPso && tessyAtlas_.tessyAtlasHeap_ && ctx.renderer &&
                        ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
        tessyAtlas_.tessyViewFrame_ = dec.tessyView;
        tessyAtlas_.tessyViewMode_ = tessy::g_debugView;
        tessyAtlas_.tessyViewVerdict_ = dec.tessyView ? (tessyAtlas_.tessyViewMode_ == 2u ? "on (meshlets)" : tessyAtlas_.tessyViewMode_ == 3u ? "on (levels)" : "on (clusters)")
            : !tessy::g_enabled ? "off (tessy.enabled 0)"
            : tessy::g_debugView == 0u ? "off"
            : !dec.gbuffer ? "off -- the camera's indirect G-buffer is off this frame (the view reads its cull row)"
            : !TessyReady() ? "off -- no caster mesh has clusters"
            : !viewPso ? "off -- no cluster view PSO (no mesh shader tier, or it failed)"
            : "off -- the buffers or the DispatchMesh signature are missing";
        if (tessyAtlas_.tessyViewVerdict_ != tessyAtlas_.tessyViewLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.view: {} (frame {})", tessyAtlas_.tessyViewVerdict_,
                     ctx.renderer->GetTotalFrameNumber());
            tessyAtlas_.tessyViewLogged_ = tessyAtlas_.tessyViewVerdict_;
        }
    }
    // Tessy N5: the camera's G-buffer by clusters -- the camera row through the same kernel by PSO run (culled by the
    // camera frustum, its rows zeroed), each run's mesh shader twin drawing them in pass A. The per-frame tables are
    // filled whenever the clusters exist (the kernel binds VgRun on every row set), so a switch allocates nothing. Not
    // on the validation frame (the readback sums the camera row's InstanceCount), not in wireframe (the twins have no
    // wireframe PSO). Pass B (the casters last frame's pyramid hid) stays classic.
    {
        EnsureTessyGBufferMaterials_(ctx.renderer);
        const bool filled = TessyReady() && FillTessyGBufferForFrame_(ctx.renderer);
        const bool readbackWanted = validator_.Idle() && !IsGiIndirectActive() &&
                                    ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
        const bool wireframe = ctx.renderer->GetWireframeMode();
        const std::uint32_t rows = static_cast<std::uint32_t>(camGbuf_.cmdRuns_.size());
        // Each run culled by `split` groups (tessy.camSplit), a row each: pass A's rows are rows x split.
        const std::uint32_t split = std::clamp(tessy::g_camSplit, 1u, kTessyCamSplitMax);
        // N7d: the DAG's cut reaches the camera only through the clusters, so tessy.lod turns them on for itself.
        const bool dagWanted = tessy::g_lod && tessyTables_.DagGroups() > 0u;
        dec.tessyGBuffer = tessy::g_enabled && (tessy::g_gbuffer || dagWanted) && dec.gbuffer && !readbackWanted && !wireframe &&
                           filled && camGbuf_.tessyGbufTwins_ > 0 && tessyAtlas_.tessyAtlasCullMat_ && tessyAtlas_.tessyAtlasHeap_ &&
                           rows <= kTessyCamRunsMax && rows * split <= render::kShadowViewCeiling && numVirtualGroups_ <= 0x10000u &&
                           ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
        dec.tessyCamRows = dec.tessyGBuffer ? rows : 0u;
        dec.tessyCamSplit = dec.tessyGBuffer ? split : 1u;
        camGbuf_.tessyGbufFrame_ = dec.tessyGBuffer;
        camGbuf_.tessyGbufRows_ = dec.tessyCamRows;
        camGbuf_.tessyCamSplit_ = dec.tessyCamSplit;
        // The camera's two-pass HZB on: the clusters the previous pyramid hid wait for pass B (pass A's rows end where
        // pass B's begin: a run's pass-A slices and its pass-B row must fit the row set).
        dec.tessyCamHzb = tessy::g_gbufferHzb && dec.tessyGBuffer && dec.camHzb && camGbuf_.tessyCameraPostMat_ &&
                          tessyAtlas_.tessyCamDeferred_.Get() && rows * (split + 1u) <= render::kShadowViewCeiling;
        camGbuf_.tessyCamHzbFrame_ = dec.tessyCamHzb;
        // N7d: the camera position LodSelect selected the tiers from, and its projection of an error: pixels per unit at
        // depth 1 over lod.pixelError and lod.distanceScale (a discrete LOD of the same deviation switches where this
        // cut does -- ViewDistance + R).
        dec.tessyCamDag = dec.tessyGBuffer && dagWanted;
        camGbuf_.tessyCamDagFrame_ = dec.tessyCamDag;
        if (!readbackWanted && dec.tessyCamDag != camGbuf_.tessyCamDagLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.lod: the camera draws {} (frame {})",
                     dec.tessyCamDag ? "the cluster DAG's cut" : "the discrete LODs", ctx.renderer->GetTotalFrameNumber());
            camGbuf_.tessyCamDagLogged_ = dec.tessyCamDag;
        }
        // The camera's eye and DAG threshold -- tessy.lodPixelError, the DAG's own pixel error (the discrete LODs keep
        // lod.pixelError). Kept every frame, drawn or not: the SDSM partitions and the VSM clipmap pages cut it the same way.
        camGbuf_.tessyDagCamFrame_[0] = cull_.lastCameraPos_.x;
        camGbuf_.tessyDagCamFrame_[1] = cull_.lastCameraPos_.y;
        camGbuf_.tessyDagCamFrame_[2] = cull_.lastCameraPos_.z;
        camGbuf_.tessyDagCamFrame_[3] = render::g_lodPixelsPerUnit / std::max(tessy::g_lodPixelError, 1e-3f) /
                               std::max(render::g_lodDistanceScale, 1e-3f);
        if (dec.tessyCamDag)
        {
            for (int i = 0; i < 4; ++i) { dec.tessyDagCam[i] = camGbuf_.tessyDagCamFrame_[i]; }
        }
        const char* verdict = dec.tessyGBuffer ? (tessy::g_gbuffer ? "on" : "on (tessy.lod: the DAG's cut is drawn by clusters)")
            : !tessy::g_enabled ? "off (tessy.enabled 0)"
            : !tessy::g_gbuffer && !dagWanted ? "off (tessy.gbuffer 0)"
            : !dec.gbuffer ? "classic -- the camera's indirect G-buffer is off this frame"
            : readbackWanted ? nullptr // the one validation frame: not an event
            : wireframe ? "classic -- wireframe"
            : !TessyReady() ? "classic -- no caster mesh has clusters"
            : camGbuf_.tessyGbufTwins_ == 0 ? "classic -- no G-buffer PSO run has a mesh shader twin (no mesh shader tier, raster.bindless off, or the builds failed)"
            : "classic -- the buffers, the kernel or the DispatchMesh signature are missing";
        if (verdict) { camGbuf_.tessyGbufVerdict_ = verdict; }
        if (verdict && verdict != camGbuf_.tessyGbufLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.gbuffer: {} (frame {})", verdict, ctx.renderer->GetTotalFrameNumber());
            camGbuf_.tessyGbufLogged_ = verdict;
        }
    }

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.indirectCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (dec.localCompact)
    {
        ctx.Use(cull_.localArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.localCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (dec.localSplit) // S7: the static rows, seeded, filled by the cull and compacted here
    {
        ctx.Use(cull_.staticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.staticVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.localStaticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.localStaticCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    // RecordCull zeroes the whole counter region on these frames (the SDSM part too: Main_SdsmCull then skips its clear).
    tessyAtlas_.tessyCountersCleared_ = dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer;
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // Tessy: written by tessy_atlas_cull_cs here, read by the draws after the consume
    {
        ctx.Use(tessyAtlas_.tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // N5 (in the kernel's table on every row set)
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    // S5b: the counters are zeroed by the cull-clear every frame (bound unconditionally, so the
    // table has no hole), the rest only on a testing frame -- the post pass returns those to
    // their canonical states, and on other frames nothing touches them.
    if (cull_.deferredCount_.Valid()) { ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    if (dec.hzb)
    {
        ctx.Use(cull_.deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
        {
            ctx.Use(cull_.cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    if (dec.gbuffer)
    {
        // S4: the camera's pair, written here, consumed by Main_GBuffer's indirect pass.
        ctx.Use(camGbuf_.camArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(camGbuf_.camVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // A6: the merged commands the expand kernel writes after the camera cull. The decision the
        // record bodies (RecordCull's expand, the G-buffer pass's draws) both read.
        camGbuf_.cmdMerge_[0] = camGbuf_.cmdFrameReady_ && camGbuf_.camCmds_.Valid();
        if (camGbuf_.cmdMerge_[0]) { ctx.Use(camGbuf_.camCmds_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    }
    if (dec.camHzb)
    {
        // S5: the deferred list (written here), pass B's pair (seeded here, filled by the post
        // cull), last frame's pyramid (read). The previous frame slot's pyramid rests NON_PIXEL
        // (Main_Hzb's restore), so this is a no-op transition on a steady frame.
        ctx.Use(camGbuf_.camDeferred_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(camGbuf_.camArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(camGbuf_.camVisibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(camGbuf_.camHzbPrev_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Unified instance/bounds: uploaded, then scattered into, then read by the cull. The NESTING
    // below is the pass's own control flow now, and RecordCull walks the points it produced.
    // The unified mirror needs the per-frame SRVs, not just Valid() — otherwise this over-declares
    // on the frames the descriptors are not up yet.
    {
        const UINT f = ctx.renderer->GetCurrentFrameIndex();
        dec.useUnified = instancesUnified_.Valid() && boundsUnified_.Valid() && unifiedSrvHeap_ &&
                         UnifiedInstanceSrv(f).ptr != 0 && UnifiedBoundsSrv(f).ptr != 0;
    }
    if (dec.useUnified)
    {
        ctx.NextPoint();
        dec.unifiedCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(instancesUnified_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        ctx.Use(boundsUnified_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST);

        // The COPY_DEST -> UAV pair belongs to the GI SCATTER, which the body runs only when GI
        // folding is on. Registering it on `useUnified` alone compiled a point no request ever
        // named on a GI-off frame — and because a request may only match the CURRENT point, that
        // stalled every later request behind it: the closing IndirectArgs -> INDIRECT_ARGUMENT
        // never fired while the compile (and therefore VsmPageRender's compiled before-state) had
        // already advanced past it. That is exactly D3D12 error 527 on 'VsmPageRender', plus 538
        // on the validation readback's CopyBufferRegion when that frame also carried one.
        dec.giOn = IsGiIndirectActive();
        if (dec.giOn)
        {
            ctx.NextPoint();
            dec.giWrite = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(instancesUnified_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(boundsUnified_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            // GI scatter reads each folded object's own instance buffer — resource identity is
            // per-object (census category D). The filtering happens ONCE, here: `giCasterIdx` is
            // what the declarations were made from and what RecordCull will walk, so the two
            // cannot skip different entries.
            ctx.NextPoint();
            dec.giRead = ctx.usePoint ? *ctx.usePoint : 0u;
            for (std::size_t i = 0; i < giCasters_.size(); ++i)
            {
                const GiCaster& gc = giCasters_[i];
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
                ID3D12Resource* giBuf = giCasters_[i].obj->GetInstanceCasterResource();
                ctx.Use(giBuf, ctx.renderer->GetCanonicalState(giBuf));
            }
        }

        ctx.NextPoint();
        dec.unifiedRead = ctx.usePoint ? *ctx.usePoint : 0u;
        // The instances rest PIXEL | NON_PIXEL (kInstancesReadState): the indirect G-buffer's PIXEL shader reads its
        // material values out of them by caster id (gbuffer_indirect.hlsl), the shadow / G-buffer VS and the culls the rest.
        ctx.Use(instancesUnified_.buffer.Get(), kInstancesReadState);
        ctx.Use(boundsUnified_.buffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Step 4 validation (temporary, one-shot after warmup): snapshot the inputs so a CPU cull can
    // be compared against this frame's args kFrameCount frames later. Skipped when GI folding is
    // active — the CPU reference (cpuBounds_) only covers static casters, so it cannot validate
    // the GPU-scattered GI bounds. Toggle GI off (Ctrl+G) to exercise the validator.
    //
    // ALL of it happens here, not in the body: the readback buffer's allocation is what decides
    // whether the copy can run at all, and deciding that mid-record meant a declared COPY_SOURCE
    // point could go unemitted. The snapshot fields are cross-frame state, which the builder owns.
    dec.readback = validator_.Idle() && !dec.giOn &&
                   ctx.renderer->GetTotalFrameNumber() > render::kFrameCount;
    if (dec.readback)
    {
        // S4: the camera row rides behind the shadow rows in the same readback; S5: the counters
        // behind that (the deferred entries the camera row is short by).
        validator_.EnsureReadback(ctx.renderer->GetDevice(), cull_.indirectArgs_.regionBytes + camGbuf_.camArgs_.regionBytes + kHzbStatsBytes);
        dec.readback = validator_.Readback() != nullptr;
    }
    if (dec.readback)
    {
        // The args are laid out per VIRTUAL group (S3.6: real group * kMaxShadowLods + receiver
        // LOD), so a view's row is numVirtualGroups_ entries wide. Reading it as numMeshGroups_
        // (the pre-S3.6 layout) folded view v's LOD buckets into reader rows 4v..4v+3 and reported
        // every view as a mismatch -- which is what this validator did from S3.6 until 2026-09-03.
        validator_.Arm({ .bounds = cpuBounds_, .frustums = cull_.cpuViewFrustums_, .localCamPos = dec.localCamPos,
                         .localRadiusSq = dec.localRadiusSq, .giFirst = staticCount_, .camOn = dec.gbuffer,
                         .camHzbOn = dec.camHzb, .cam = casterCamCpu_, .fade = casterFadeCpu_,
                         .camGroups = numVirtualGroups_, .casters = dec.giOn ? count_ : staticCount_,
                         .views = cull_.activeViews_, .groups = numVirtualGroups_,
                         .frame = ctx.renderer->GetTotalFrameNumber() });
        ctx.NextPoint();
        dec.valCopy = ctx.usePoint ? *ctx.usePoint : 0u;
        ctx.Use(cull_.indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (dec.gbuffer) { ctx.Use(camGbuf_.camArgs_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); }
        if (dec.camHzb) { ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); }
    }
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(cull_.visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (dec.localCompact)
    {
        ctx.Use(cull_.localArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(cull_.localCounts_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }
    if (dec.localSplit)
    {
        ctx.Use(cull_.staticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(cull_.staticVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        ctx.Use(cull_.localStaticArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(cull_.localStaticCounts_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // the G-buffer's and the cluster view's draws read them in these states
    {
        ctx.Use(tessyAtlas_.tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // N5: Main_CamCullPost reads it
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        tessyAtlas_.EnsureStatsReadback(ctx.renderer ? ctx.renderer->GetDevice() : nullptr);
        const UINT f = ctx.renderer->GetCurrentFrameIndex();
        dec.tessyAtlasStats = tessyAtlas_.tessyAtlasStatsReadback_ != nullptr && f < render::kFrameCount;
        if (dec.tessyAtlasStats)
        {
            ctx.Use(tessyAtlas_.tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            tessyAtlas_.tessyAtlasStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
        }
    }
    if (dec.gbuffer)
    {
        ctx.Use(camGbuf_.camArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        ctx.Use(camGbuf_.camVisibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        if (camGbuf_.cmdMerge_[0]) { ctx.Use(camGbuf_.camCmds_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); } // A6
    }
    // S5: the counters back to UAV after the validation copy (the post cull adds to them); the
    // deferred list and pass B's pair stay UAV for the post cull, which consumes them.
    if (dec.readback && dec.camHzb) { ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void ShadowGpuData::RecordCull(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                               const CullDecisions& dec)
{
    // pass-flow S7a: no gates. `dec` came from PrepareCullPass, which made every one of these
    // decisions once and declared from them. EnsureShaderResources stays a no-op safety net — it
    // is one-shot and SceneRenderer::EnsureFrameResources already called it before the graph was
    // built, which is what makes the builder's view of the materials final.
    if (!renderer || !cl || !dec.active) { return; }
    EnsureShaderResources(renderer);

    const UINT f = renderer->GetCurrentFrameIndex();

    // Plan S9: only the views in use (VSM's prefix + the occupied extra local slots); the rows past it stay stale and
    // nothing draws from them. 142 rows cleared and tested every frame cost wind_test's cull +61 us for 3 lamps.
    const std::uint32_t numViews = cull_.activeViews_;
    const std::uint32_t numGroups = numVirtualGroups_; // S3.6: args are per (view, VIRTUAL group)
    // Step 4 (GI→VSM): when the GI folding path is active this frame, the cull covers ALL count_
    // casters (the scatter below fills the GI region first); otherwise only the static Nstatic (GI
    // dormant, drawn by the retained CPU tail). numCasters is also the per-view visible-list stride
    // the clear/cull/draw all agree on — Nstatic keeps the static-only layout byte-identical.
    const bool giOn = dec.giOn;
    const std::uint32_t numCasters = giOn ? count_ : staticCount_;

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
        if (staticCount_ > 0)
        {
            const UINT64 instSrc = static_cast<UINT64>(f) * instances_.capacity * instances_.stride;
            const UINT64 boundSrc = static_cast<UINT64>(f) * bounds_.capacity * bounds_.stride;
            cl->CopyBufferRegion(instancesUnified_.buffer.Get(), static_cast<UINT64>(f) * instancesUnified_.regionBytes,
                                 instances_.buffer.Get(), instSrc,
                                 static_cast<UINT64>(staticCount_) * sizeof(render::InstancePerObject));
            cl->CopyBufferRegion(boundsUnified_.buffer.Get(), static_cast<UINT64>(f) * boundsUnified_.regionBytes,
                                 bounds_.buffer.Get(), boundSrc,
                                 static_cast<UINT64>(staticCount_) * sizeof(render::CasterBounds));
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
            const D3D12_CPU_DESCRIPTOR_HANDLE instUav = UnifiedInstanceUav(f);
            const D3D12_CPU_DESCRIPTOR_HANDLE boundUav = UnifiedBoundsUav(f);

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
                const GiCaster& gc = giCasters_[idx];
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
                RecordComputeDispatch(renderer, cl, cull_.giScatterMat_.get(), scatterCbSize,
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
            renderer->UAVBarrier(cl, instancesUnified_.buffer.Get());
            renderer->UAVBarrier(cl, boundsUnified_.buffer.Get());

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
    cullCB.gLocalSplit = dec.localSplit ? 1u : 0u;
    cullCB.gGiFirst = staticCount_; // S9e: casters past it are GI (UploadCasterLods' isGi)
    cullCB.gLocalCam = Math::float4(dec.localCamPos, dec.localRadiusSq);
    std::memcpy(cullCB.gWindRigid, dec.localWindRigid.data(), sizeof(cullCB.gWindRigid));
    auto writeCB = [&](std::uint8_t* dst) { std::memcpy(dst, &cullCB, sizeof(cullCB)); };
    const UINT cbSize = static_cast<UINT>(sizeof(ShadowCullCB));
    const D3D12_GPU_DESCRIPTOR_HANDLE noSampler{};
    cull_.cullCastersThisFrame_ = numCasters;

    // S5b: the cull's UAV table gained the deferred list + counters (u2, u3) and its SRV table
    // the four cascade pyramids (t5..t8). On a frame without the test the shader never reads
    // them, but a VOLATILE table may not hold a hole: the atlas SRV stands in for a pyramid.
    const auto deferredListUav = [&]() { return cull_.cullUav_[3 * render::kFrameCount + f]; };
    const auto deferredCountUav = [&]() { return cull_.cullUav_[4 * render::kFrameCount + f]; };
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::CascadeHzb::kCascades> hzbSrv{};
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        hzbSrv[c] = (dec.hzb && cull_.cascadeHzb_.Srv(c).ptr != 0) ? cull_.cascadeHzb_.Srv(c) : renderer->GetDeferredForFrame().shadowSRV;
    }

    // Clear/init the per-(view, VIRTUAL group) indirect args + per-view draw counts. Reads perGroupVg_:
    // ranges are per (mesh group, receiver LOD) and therefore VIEW-INDEPENDENT (S3.6).
    RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCB,
        { perGroupVg_.Srv(f) },
        { cull_.cullUav_[f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
        noSampler,
        numGroups, numViews, // R17.7: groups x view rows (one row of both passed 65535 thread groups)
        cull_.indirectArgs_.buffer.Get()); // UAV barrier: args init visible to the cull's InterlockedAdd

    // S7: the static rows, seeded the same way (row = slot - kShadowViewCascades, StartInstance into their own list).
    // The counts and counters the clear also writes are the same buffers as above, rewritten with harmless values.
    if (dec.localSplit)
    {
        const std::uint32_t localRows = dec.localViews;
        auto writeCBS = [&](std::uint8_t* dst) { const ShadowCullCB c = clearCB(localRows, 0u); std::memcpy(dst, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCBS,
            { perGroupVg_.Srv(f) },
            { cull_.cullUav_[16 * render::kFrameCount + f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, localRows,
            cull_.staticArgs_.buffer.Get());
    }

    // S5b: pass B's args, seeded the same way for the cascade rows only (the counts and the
    // counters it also writes are the SAME buffers as above, rewritten with the same values).
    if (dec.hzb)
    {
        const std::uint32_t hzbViews = render::CascadeHzb::kCascades;
        auto writeCBB = [&](std::uint8_t* dst) { const ShadowCullCB c = clearCB(hzbViews, 0u); std::memcpy(dst, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCBB,
            { perGroupVg_.Srv(f) },
            { cull_.cullUav_[5 * render::kFrameCount + f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, hzbViews,
            cull_.indirectArgsB_.buffer.Get());
    }

    // S4: the camera's args, seeded from the camera's own bases (one view row).
    if (dec.gbuffer)
    {
        auto writeCBCam = [&](std::uint8_t* dst) { const ShadowCullCB c = clearCB(1u, camView); std::memcpy(dst, &c, sizeof(c)); };
        RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCBCam,
            { camGbuf_.perGroupVgCam_.Srv(f) },
            { cull_.cullUav_[7 * render::kFrameCount + f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
            noSampler,
            numGroups, 1,
            camGbuf_.camArgs_.buffer.Get());
        // S5: pass B's args, the same seed (the post cull bumps their InstanceCount).
        if (dec.camHzb)
        {
            RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCBCam,
                { camGbuf_.perGroupVgCam_.Srv(f) },
                { cull_.cullUav_[10 * render::kFrameCount + f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav() },
                noSampler,
                numGroups, 1,
                camGbuf_.camArgsB_.buffer.Get());
        }
    }
    // S5: last frame's camera pyramid (t12) and the deferred list (u6); placeholders when off.
    // The CB says `on = 0` then, and the shader never reads either.
    const D3D12_CPU_DESCRIPTOR_HANDLE camHzbPrevSrv = (dec.camHzb && camGbuf_.camHzbPrevSrv_.ptr != 0) ? camGbuf_.camHzbPrevSrv_ : renderer->GetDeferredForFrame().shadowSRV;
    const D3D12_CPU_DESCRIPTOR_HANDLE camDeferredUav = cull_.cullUav_[9 * render::kFrameCount + f];
    CameraHzbParams camHzb = camGbuf_.camHzbParams_;
    camHzb.gCamHzbOn = dec.camHzb ? 1u : 0u;
    // S4: the camera tables of the cull (t9..t11, u4/u5); placeholders on a frame without the
    // camera row (the shader never reads them then, the table just may not have holes).
    const D3D12_CPU_DESCRIPTOR_HANDLE camGroupSrv = (dec.gbuffer && camGbuf_.perGroupVgCam_.Valid()) ? camGbuf_.perGroupVgCam_.Srv(f) : perGroupVg_.Srv(f);
    const D3D12_CPU_DESCRIPTOR_HANDLE camFlagSrv = (dec.gbuffer && casterCam_.Valid()) ? casterCam_.Srv(f) : casterGroup_.Srv(0);
    const D3D12_CPU_DESCRIPTOR_HANDLE camFadeSrv = (dec.gbuffer && casterFade_.Valid()) ? casterFade_.Srv(f) : casterGroup_.Srv(0);

    // Cull: frustum-test every caster into the visible list + InstanceCounts. Reads bounds from the
    // unified buffer (Step 2) when built, else the upload ring (fallback). S5b: two constant
    // buffers (b1 = the cascade HZB matrices), so the single-CBV helper does not fit -- the same
    // shape, spelled out.
    {
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(cbSize, render::kConstantBufferAlignment);
        auto cb1 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(render::CascadeHzb::GpuParams)), render::kConstantBufferAlignment);
        auto cb2 = renderer->GetFrameResource()->AllocDynamic(static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
        if (cb0.cpu && cb1.cpu && cb2.cpu)
        {
            writeCB(static_cast<std::uint8_t*>(cb0.cpu));
            std::memcpy(cb1.cpu, &cull_.hzbParams_, sizeof(cull_.hzbParams_)); // the builder's snapshot (see PrepareCullPass)
            std::memcpy(cb2.cpu, &camHzb, sizeof(camHzb));         // S5: SceneRenderer's, this frame's decision applied

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.cbv[2] = cb2.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ BoundsReadSrv(f), cull_.viewFrustums_.Srv(f), casterGroup_.Srv(0), perGroupVg_.Srv(f),
                                                          CasterLodSrv(f), hzbSrv[0], hzbSrv[1], hzbSrv[2], hzbSrv[3],
                                                          camGroupSrv, camFlagSrv, camFadeSrv, camHzbPrevSrv }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cull_.cullUav_[f], cull_.cullUav_[render::kFrameCount + f],
                                                          deferredListUav(), deferredCountUav(),
                                                          cull_.cullUav_[7 * render::kFrameCount + f], cull_.cullUav_[8 * render::kFrameCount + f],
                                                          camDeferredUav,
                                                          // S7: the static rows (bound always: a volatile table has no holes)
                                                          cull_.cullUav_[16 * render::kFrameCount + f], cull_.cullUav_[17 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = noSampler;
            cull_.cullMat_->Bind(cl, rc);
            // Plan S9e: x the casters, y the views (shadow_cull_cs: one thread per pair; row 0 also the camera row).
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            const UINT groupsY = (std::max(numViews, 1u) + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, groupsY, 1); }
            renderer->UAVBarrier(cl, cull_.indirectArgs_.buffer.Get());
        }
    }

    // Local-light plan S6a: the local views' non-empty records, once the cull's InterlockedAdds have landed (the UAV
    // barrier above) and before the validation copy takes the args to COPY_SOURCE.
    // Tessy N4: the records of groups with clusters go to the atlas cluster cull first, which zeroes them for the
    // compaction below (and the rows' counters start at zero). It also reads the caster ids the cull appended -- the
    // classic draw reads them through the input assembler, after a state change; this kernel needs their own barrier.
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer) // the claim cursors and counters of every row set start at zero
    {
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        const D3D12_CPU_DESCRIPTOR_HANDLE counterUav = TessyAtlasDescriptor(f, 3u);
        cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ counterUav }).gpu, counterUav,
                                         tessyAtlas_.tessyAtlasCounter_.Get(), zero, 0, nullptr);
        renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasCounter_.Get());
    }
    if (dec.tessyAtlas)
    {
        renderer->UAVBarrier(cl, cull_.visibleList_.buffer.Get());
        if (dec.localSplit && cull_.staticVisibleList_.Valid()) { renderer->UAVBarrier(cl, cull_.staticVisibleList_.buffer.Get()); }
        RecordTessyAtlasCull(renderer, cl, dec, 0u);
        renderer->UAVBarrier(cl, cull_.indirectArgs_.buffer.Get());
    }
    // The camera row: N5's G-buffer (culled by the camera frustum, taken from the classic G-buffer, by PSO run -- before
    // the merged commands' expand below reads the rows), or the cluster view alone (every cluster, nothing zeroed).
    if (dec.tessyGBuffer || dec.tessyView)
    {
        GPU_SCOPE(cl, ProfilerScopes::kTessyCameraCull);
        renderer->UAVBarrier(cl, camGbuf_.camArgs_.buffer.Get());
        renderer->UAVBarrier(cl, camGbuf_.camVisibleList_.buffer.Get());
        RecordTessyAtlasCull(renderer, cl, dec, kTessyCameraRowSet);
    }
    if (dec.localCompact)
    {
        RecordLocalArgsCompact(renderer, cl, dec.localViews, /*staticRows=*/false);
    }
    if (dec.localSplit) // S7: the static rows the same way, once the cull's adds on them have landed
    {
        renderer->UAVBarrier(cl, cull_.staticArgs_.buffer.Get());
        if (dec.tessyAtlas)
        {
            RecordTessyAtlasCull(renderer, cl, dec, 1u);
            renderer->UAVBarrier(cl, cull_.staticArgs_.buffer.Get());
        }
        RecordLocalArgsCompact(renderer, cl, dec.localViews, /*staticRows=*/true);
    }
    if (dec.tessyAtlas || dec.tessyView || dec.tessyGBuffer)
    {
        renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasVisible_.Get());
        renderer->UAVBarrier(cl, tessyAtlas_.tessyAtlasArgs_.Get());
    }

    // A6: pair the camera cull's counts with the PSO-sorted static part into the bindless commands
    // (pass A). The cull's InterlockedAdds on the camera args have to land before the kernel reads.
    if (dec.gbuffer && camGbuf_.cmdMerge_[0])
    {
        renderer->UAVBarrier(cl, camGbuf_.camArgs_.buffer.Get());
        RecordGBufferCommandExpand(renderer, cl, /*passB=*/false);
    }

    // Step 4 validation (temporary, one-shot after warmup): read back this region's args so a CPU
    // cull can be compared against them kFrameCount frames later. The decision, the snapshot and
    // the readback buffer are all the builder's (see PrepareCullPass) — what is left here is the
    // copy itself.
    if (dec.readback)
    {
        renderer->EmitPoint(cl, dec.valCopy);
        cl->CopyBufferRegion(validator_.Readback(), 0, cull_.indirectArgs_.buffer.Get(),
                             static_cast<UINT64>(f) * cull_.indirectArgs_.regionBytes, cull_.indirectArgs_.regionBytes);
        if (dec.gbuffer)
        {
            cl->CopyBufferRegion(validator_.Readback(), cull_.indirectArgs_.regionBytes, camGbuf_.camArgs_.buffer.Get(),
                                 static_cast<UINT64>(f) * camGbuf_.camArgs_.regionBytes, camGbuf_.camArgs_.regionBytes);
        }
        // S5: the counters as the main cull left them -- [9] is what the camera row is short by.
        if (dec.camHzb)
        {
            cl->CopyBufferRegion(validator_.Readback(), cull_.indirectArgs_.regionBytes + camGbuf_.camArgs_.regionBytes, cull_.deferredCount_.buffer.Get(),
                                 static_cast<UINT64>(f) * cull_.deferredCount_.regionBytes, kHzbStatsBytes);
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
        cl->CopyBufferRegion(tessyAtlas_.tessyAtlasStatsReadback_.Get(), static_cast<UINT64>(f) * kTessyAtlasCounterBytes, tessyAtlas_.tessyAtlasCounter_.Get(),
                             static_cast<UINT64>(f) * kTessyAtlasCounterBytes, kTessyAtlasCounterBytes);
    }
}

ShadowGpuData::DirectionalCullDecisions ShadowGpuData::PrepareDirectionalCullPass(
    RenderGraphPassContext& ctx, D3D12_CPU_DESCRIPTOR_HANDLE planeSrv, std::uint32_t views,
    D3D12_GPU_VIRTUAL_ADDRESS hzbCB, bool hzb)
{
    DirectionalCullDecisions dec{};
    tessyAtlas_.tessySunFrame_ = false; // Main_SdsmShadow reads it whatever this pass decides
    if (!ctx.renderer || planeSrv.ptr == 0 || views == 0) { return dec; }
    if (ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    if (!cull_.cullClearMat_ || !cull_.cullMat_ || numVirtualGroups_ == 0 || !IndirectDrawReady()) { return dec; }
    if (!cull_.indirectArgs_.Valid() || !cull_.visibleList_.Valid() || !cull_.indirectCounts_.Valid()) { return dec; }
    dec.active = true;
    dec.views = views;
    dec.planeSrv = planeSrv;
    dec.hzbCB = hzbCB;
    // Occlusion S5b for SDSM. Everything the Legacy chain needs is already here -- the deferred
    // list, the counters, the pass-B pair, the tile pyramids -- and only the MATRICES differed,
    // which the analyze now writes into `hzbCB`. The two-pass structure is what makes a poor
    // predictor safe: a caster last frame's tile hid is retested against THIS frame's tile after
    // pass A, so a partition that changed shape costs a pass-B draw, never a missing shadow.
    dec.hzb = hzb && hzbCB != 0 && cull_.cullPostMat_ && HzbRingsValid() && cull_.cascadeHzb_.Ready();
    cull_.hzbCullThisFrame_ = dec.hzb;
    if (dec.hzb)
    {
        for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
        {
            ctx.Use(cull_.cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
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
        Material* const sunMat = MaskedShadowsActive() ? draws_.tessyAtlasMeshMaskedMat_.get() : draws_.tessyAtlasMeshMat_.get();
        const bool pso = (tessyAtlas_.tessyCameraCullMat_ || tessyAtlas_.tessyAtlasCullMat_) && sunMat && sunMat->GetPipelineState();
        // tessy.lod turns the partitions' clusters on for itself, as it does the camera's: the cut reaches the shadow only
        // through them.
        const bool sunWanted = tessy::g_sdsm || camGbuf_.tessyCamDagFrame_;
        dec.tessySun = tessy::g_enabled && sunWanted && TessyReady() && pso && tessyAtlas_.tessyAtlasHeap_ &&
                       views <= render::kShadowViewCeiling && ctx.renderer->RhiDevice().DispatchMeshCommandSignature() != nullptr;
        tessyAtlas_.tessySunFrame_ = dec.tessySun;
        dec.tessySunClear = dec.tessySun && !tessyAtlas_.tessyCountersCleared_;
        // tessy.lod: the camera's DAG cut, drawn by the partitions too (UE's rule for LODs: the shadow takes the LOD the
        // main view picked) -- with their discrete tier a far palm's shadow had LOD3's thinned fronds under a crown the
        // camera drew from the cut (wind_test aerial: 2.4 % of the frame over 8 levels, the floor 0-0.7 %). It costs the
        // SDSM cull + draw 0.015-0.06 ms (finer casters); tessy.sunCut:0 = the discrete tier, the A/B.
        dec.tessySunDag = dec.tessySun && camGbuf_.tessyCamDagFrame_ && tessy::g_sunCameraCut;
        for (int i = 0; i < 4; ++i) { dec.tessyDagCam[i] = camGbuf_.tessyDagCamFrame_[i]; }
        tessyAtlas_.tessySunVerdict_ = dec.tessySun ? (dec.tessySunDag ? "on (the camera's DAG cut)" : "on")
            : !tessy::g_enabled ? "off (tessy.enabled 0)"
            : !sunWanted ? "off (tessy.sdsm 0)"
            : !TessyReady() ? "classic -- no caster mesh has clusters"
            : !pso ? "classic -- no atlas mesh shader PSO (no mesh shader tier, or it failed)"
            : "classic -- the buffers or the DispatchMesh signature are missing";
        if (tessyAtlas_.tessySunVerdict_ != tessyAtlas_.tessySunLogged_)
        {
            LOG_INFO(logging::LogCategory::RenderShadow, "tessy.sdsm: {} (frame {})", tessyAtlas_.tessySunVerdict_,
                     ctx.renderer->GetTotalFrameNumber());
            tessyAtlas_.tessySunLogged_ = tessyAtlas_.tessySunVerdict_;
        }
    }

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.indirectCounts_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (dec.hzb)
    {
        ctx.Use(cull_.deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (dec.tessySun) // written by the kernel here, read by Main_SdsmShadow after the consume (as the main cull leaves them)
    {
        ctx.Use(tessyAtlas_.tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); // in the kernel's table, never written here
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ctx.Use(tessyAtlas_.tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgs_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(cull_.visibleList_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (dec.tessySun)
    {
        ctx.Use(tessyAtlas_.tessyCamDeferred_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasVisible_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasInfo_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ctx.Use(tessyAtlas_.tessyAtlasArgs_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        tessyAtlas_.EnsureStatsReadback(ctx.renderer ? ctx.renderer->GetDevice() : nullptr);
        const UINT f = ctx.renderer->GetCurrentFrameIndex();
        dec.tessySunStats = tessyAtlas_.tessyAtlasStatsReadback_ != nullptr;
        if (dec.tessySunStats)
        {
            ctx.Use(tessyAtlas_.tessyAtlasCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            tessyAtlas_.tessyAtlasStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // the frame's slot holds the SDSM part too
        }
    }
    return dec;
}

ShadowGpuData::CullPostDecisions ShadowGpuData::PrepareSdsmCullPostPass(RenderGraphPassContext& ctx,
                                                                        D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    // The Legacy twin's gate, minus `cull_.cascadeHzb_.Active()` (which is CascadeHzb's own CPU matrix
    // history -- SDSM has none, its matrices live in `hzbCB`).
    CullPostDecisions dec{};
    if (!cull_.hzbCullThisFrame_ || hzbCB == 0 || !cull_.cullPostMat_ || !HzbRingsValid() || !cull_.cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cull_.cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(cull_.visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer);
    dec.stats = cull_.hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        cull_.hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber();
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void ShadowGpuData::RecordSdsmCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                       const CullPostDecisions& dec, D3D12_GPU_VIRTUAL_ADDRESS hzbCB)
{
    if (!renderer || !cl || !dec.active || hzbCB == 0) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = cull_.cullCastersThisFrame_;
    const std::uint32_t numGroups = numVirtualGroups_;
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
            rc.srvTable[0] = renderer->StageSrvUavTable({ BoundsReadSrv(f), casterGroup_.Srv(0), perGroupVg_.Srv(f), CasterLodSrv(f),
                                                          cull_.cascadeHzb_.Srv(0), cull_.cascadeHzb_.Srv(1), cull_.cascadeHzb_.Srv(2), cull_.cascadeHzb_.Srv(3) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cull_.cullUav_[5 * render::kFrameCount + f], cull_.cullUav_[6 * render::kFrameCount + f],
                                                          cull_.cullUav_[3 * render::kFrameCount + f], cull_.cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            cull_.cullPostMat_->Bind(cl, rc);
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, cull_.indirectArgsB_.buffer.Get());
        }
    }
    renderer->EmitPoint(cl, dec.consume);
    if (dec.stats)
    {
        cl->CopyBufferRegion(cull_.hzbStatsReadback_.Get(), static_cast<UINT64>(f) * kHzbStatsBytes,
                             cull_.deferredCount_.buffer.Get(), static_cast<UINT64>(f) * cull_.deferredCount_.regionBytes, kHzbStatsBytes);
    }
    renderer->EmitPoint(cl, dec.restore);
}

void ShadowGpuData::RecordDirectionalCull(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                          const DirectionalCullDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return; }

    const std::uint32_t numGroups = numVirtualGroups_;
    // The SAME caster set the main cull walked this frame: the two must agree, or a row cleared
    // with one stride and filled with another puts a caster id in another group's slice.
    const std::uint32_t numCasters = cull_.cullCastersThisFrame_;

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
        if (dec.tessySun) { RecordTessySunCull_(renderer, cl, dec, /*empty=*/!recull); }
        renderer->EmitPoint(cl, dec.consume);
        if (dec.tessySun && dec.tessySunStats)
        {
            const UINT64 at = static_cast<UINT64>(f) * kTessyAtlasCounterBytes + kTessySunCounterOffset;
            cl->CopyBufferRegion(tessyAtlas_.tessyAtlasStatsReadback_.Get(), at, tessyAtlas_.tessyAtlasCounter_.Get(), at, kTessySunCounterBytes);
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
    const D3D12_CPU_DESCRIPTOR_HANDLE deferredCountUav = cull_.cullUav_[4 * render::kFrameCount + f];

    // Re-seed rows [0, views): the clear's threads are (group, view row) (R17.7), so a smaller numViews IS the
    // sub-range -- no shader change.
    // It also re-zeroes DeferredCount[0..views), the CASCADE counters; the camera's ([8]..[10])
    // are past that and untouched, which is what keeps the camera HZB path intact.
    RecordComputeDispatch(renderer, cl, cull_.cullClearMat_.get(), cbSize, writeCB,
        { perGroupVg_.Srv(f) },
        { cull_.cullUav_[f], cull_.cullUav_[2 * render::kFrameCount + f], deferredCountUav },
        noSampler,
        numGroups, dec.views,
        cull_.indirectArgs_.buffer.Get());

    // Re-cull them against the GPU-written partition boxes. The camera row is off (camView = ~0)
    // and the CAMERA HZB is off; the CASCADE HZB is on whenever `dec.hzb` says so, and then b1 is
    // the block the analyze wrote -- prev matrices from last frame's partitions, this frame's from
    // this frame's, both already z-flipped. shadow_cull_cs.hlsl is untouched either way.
    {
        auto cb0 = renderer->GetFrameResource()->AllocDynamic(cbSize, render::kConstantBufferAlignment);
        auto cb2 = renderer->GetFrameResource()->AllocDynamic(
            static_cast<UINT>(sizeof(CameraHzbParams)), render::kConstantBufferAlignment);
        // Same rule as above: an allocation failure skips the WORK, never the point.
        if (!cb0.cpu || !cb2.cpu) { finish(false); return; }
        writeCB(static_cast<std::uint8_t*>(cb0.cpu));
        CameraHzbParams camOff{};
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
            return (dec.hzb && cull_.cascadeHzb_.Srv(c).ptr != 0) ? cull_.cascadeHzb_.Srv(c) : stand;
        };
        auto h = renderer->GetRenderContextPool()->Acquire();
        RenderContext& rc = h.ref();
        rc.cbv[0] = cb0.gpu;
        rc.cbv[1] = cullHzbCB;
        rc.cbv[2] = cb2.gpu;
        // t1 is THE difference from the main cull: the planes Main_SdsmAnalyze wrote, instead of
        // the CPU ring. The camera tables stand in with any valid descriptor (the shader reads
        // none of them here); t5..t8 are the real tile pyramids when the occlusion test is on.
        rc.srvTable[0] = renderer->StageSrvUavTable({ BoundsReadSrv(f), dec.planeSrv, casterGroup_.Srv(0),
                                                      perGroupVg_.Srv(f), CasterLodSrv(f),
                                                      pyramid(0), pyramid(1), pyramid(2), pyramid(3),
                                                      perGroupVg_.Srv(f), casterGroup_.Srv(0),
                                                      casterGroup_.Srv(0), stand }).gpu;
        rc.uavTable[0] = renderer->StageSrvUavTable({ cull_.cullUav_[f], cull_.cullUav_[render::kFrameCount + f],
                                                      cull_.cullUav_[3 * render::kFrameCount + f], deferredCountUav,
                                                      cull_.cullUav_[7 * render::kFrameCount + f],
                                                      cull_.cullUav_[8 * render::kFrameCount + f],
                                                      cull_.cullUav_[9 * render::kFrameCount + f],
                                                      cull_.cullUav_[16 * render::kFrameCount + f], // S7: unread (split 0)
                                                      cull_.cullUav_[17 * render::kFrameCount + f] }).gpu;
        rc.samplerTable[0] = noSampler;
        cull_.cullMat_->Bind(cl, rc);
        // Plan S9e: one thread per (caster, view), as the main cull (four cascade rows -> one group row).
        const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
        const UINT groupsY = (std::max(dec.views, 1u) + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
        if (groupsX > 0) { cl->Dispatch(groupsX, groupsY, 1); }
        renderer->UAVBarrier(cl, cull_.indirectArgs_.buffer.Get());
    }

    finish(true);
}

std::uint32_t ShadowGpuData::CountCpuTailCasters(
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

ShadowGpuData::CullPostDecisions ShadowGpuData::PrepareCullPostPass(RenderGraphPassContext& ctx)
{
    CullPostDecisions dec{};
    if (!cull_.hzbCullThisFrame_ || !cull_.cullPostMat_ || !HzbRingsValid() || !cull_.cascadeHzb_.Ready()) { return dec; }
    if (ctx.renderer == nullptr || ctx.renderer->GetCurrentFrameIndex() >= render::kFrameCount) { return dec; }
    const UINT f = ctx.renderer->GetCurrentFrameIndex();
    dec.active = true;

    // Where the main cull left them; declared again so the point is complete on its own.
    dec.base = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.deferredList_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        ctx.Use(cull_.cascadeHzb_.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // Pass B consumes the args + list exactly as the main pair; the counters go out to the
    // readout (a 32-byte copy) and back to their resting state.
    ctx.NextPoint();
    dec.consume = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(cull_.indirectArgsB_.buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    ctx.Use(cull_.visibleListB_.buffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    EnsureHzbStatsReadback(ctx.renderer);
    dec.stats = cull_.hzbStatsReadback_ != nullptr;
    if (dec.stats)
    {
        ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        cull_.hzbStatsFrame_[f] = ctx.renderer->GetTotalFrameNumber(); // cross-frame state: the builder's
    }
    ctx.NextPoint();
    dec.restore = ctx.usePoint ? *ctx.usePoint : 0u;
    if (dec.stats) { ctx.Use(cull_.deferredCount_.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return dec;
}

void ShadowGpuData::RecordCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CullPostDecisions& dec)
{
    if (!renderer || !cl || !dec.active) { return; }
    const UINT f = renderer->GetCurrentFrameIndex();
    const std::uint32_t numCasters = cull_.cullCastersThisFrame_;
    const std::uint32_t numGroups = numVirtualGroups_;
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
            std::memcpy(cb1.cpu, &cull_.hzbParams_, sizeof(cull_.hzbParams_));

            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            rc.cbv[0] = cb0.gpu;
            rc.cbv[1] = cb1.gpu;
            rc.srvTable[0] = renderer->StageSrvUavTable({ BoundsReadSrv(f), casterGroup_.Srv(0), perGroupVg_.Srv(f), CasterLodSrv(f),
                                                          cull_.cascadeHzb_.Srv(0), cull_.cascadeHzb_.Srv(1), cull_.cascadeHzb_.Srv(2), cull_.cascadeHzb_.Srv(3) }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ cull_.cullUav_[5 * render::kFrameCount + f], cull_.cullUav_[6 * render::kFrameCount + f],
                                                          cull_.cullUav_[3 * render::kFrameCount + f], cull_.cullUav_[4 * render::kFrameCount + f] }).gpu;
            rc.samplerTable[0] = D3D12_GPU_DESCRIPTOR_HANDLE{};
            cull_.cullPostMat_->Bind(cl, rc);
            // numthreads(8, 8, 1): x walks the deferred list, y the four cascades -- one group row.
            const UINT groupsX = (numCasters + kComputeDispatchGroupSize - 1u) / kComputeDispatchGroupSize;
            if (groupsX > 0) { cl->Dispatch(groupsX, 1, 1); }
            renderer->UAVBarrier(cl, cull_.indirectArgsB_.buffer.Get());
        }
    }
    renderer->EmitPoint(cl, dec.consume);
    if (dec.stats)
    {
        cl->CopyBufferRegion(cull_.hzbStatsReadback_.Get(), static_cast<UINT64>(f) * kHzbStatsBytes,
                             cull_.deferredCount_.buffer.Get(), static_cast<UINT64>(f) * cull_.deferredCount_.regionBytes, kHzbStatsBytes);
    }
    renderer->EmitPoint(cl, dec.restore);
}

void ShadowGpuData::EnsureHzbStatsReadback(Renderer* renderer)
{
    if (cull_.hzbStatsReadback_ || !renderer || !renderer->GetDevice()) { return; }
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
    if (FAILED(gpu::CreateCommittedResource(renderer->GetDevice(), &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, MemTag::ShadowGpuData, L"ShadowGpuData.HzbStatsReadback",
                                            IID_PPV_ARGS(cull_.hzbStatsReadback_.GetAddressOf()))))
    {
        cull_.hzbStatsReadback_.Reset();
        return;
    }
    cull_.hzbStatsFrame_.fill(0);
}

void ShadowGpuData::PollHzbStats(Renderer* renderer)
{
    // The slot of frame N - kFrameCount: its fence passed in this frame's BeginFrame.
    if (!cull_.hzbStatsReadback_ || !renderer) { return; }
    const std::uint64_t now = renderer->GetTotalFrameNumber();
    if (now < render::kFrameCount) { return; }
    const std::uint64_t want = now - render::kFrameCount;
    for (UINT s = 0; s < render::kFrameCount; ++s)
    {
        if (cull_.hzbStatsFrame_[s] != want || want == 0) { continue; }
        const UINT64 begin = static_cast<UINT64>(s) * kHzbStatsBytes;
        const D3D12_RANGE range{ begin, begin + kHzbStatsBytes };
        void* mapped = nullptr;
        if (FAILED(cull_.hzbStatsReadback_->Map(0, &range, &mapped)) || !mapped) { return; }
        std::memcpy(cull_.hzbStats_.data(), static_cast<const std::uint8_t*>(mapped) + begin, kHzbStatsBytes);
        const D3D12_RANGE noWrite{ 0, 0 };
        cull_.hzbStatsReadback_->Unmap(0, &noWrite);
        cull_.hzbStatsFrame_[s] = 0;
        return;
    }
}

void ShadowGpuData::SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber,
                                       bool wantOn, UINT contentRes)
{
    const bool ready = wantOn && renderer && cull_.cascadeHzb_.EnsureResources(renderer, contentRes);
    cull_.cascadeHzb_.SetFrameViews(lightViewProj, frameNumber, ready && IndirectDrawReady() && HzbRingsValid());
}

ShadowGpuData::SdsmHzbState ShadowGpuData::SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber,
                                                            bool wantOn, UINT contentRes)
{
    SdsmHzbState s{};
    const bool ready = wantOn && renderer && cull_.cascadeHzb_.EnsureResources(renderer, contentRes);
    const bool on = ready && IndirectDrawReady() && HzbRingsValid();
    cull_.cascadeHzb_.SetFrameExternalViews(frameNumber, on);
    s.on = on && cull_.cascadeHzb_.Active();
    if (!s.on) { return s; }
    // The rows FillParams would have produced, minus the matrices (the analyze has those).
    // Half the content: hzb_cull.hlsli derives mip-0 texels as view pixels >> 1, and mip 0 is a
    // quarter of the tile -- CascadeHzb::EnsureResources' own arithmetic, not a second guess.
    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
    {
        s.prevValid[c] = cull_.cascadeHzb_.PrevValid(c) ? 1u : 0u;
    }
    render::CascadeHzb::GpuParams p{};
    cull_.cascadeHzb_.FillParams(p, true);
    s.viewRect[0] = p.gHzbViewRect[0];
    s.viewRect[1] = p.gHzbViewRect[1];
    s.viewRect[2] = p.gHzbViewRect[2];
    s.viewRect[3] = p.gHzbViewRect[3];
    s.hzbSize[0] = p.gHzbSize.x;
    s.hzbSize[1] = p.gHzbSize.y;
    return s;
}
