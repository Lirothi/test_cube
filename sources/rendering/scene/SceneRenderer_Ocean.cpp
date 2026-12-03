// The ocean's steps of the frame (architecture plan R8.2, SceneRenderer_Graph.cpp kFrameSteps): the surf sim, the
// wake, the shore wetness and depth in the prologue, the hulls' water masks and the buoyancy's readback before the
// transparent pass; the medium it is handed. The passes are OceanRenderable / OceanSimulation (ocean/).
#include "rendering/scene/SceneRenderer.h"

#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <cstdint>
#include <initializer_list>
#include "rendering/view/Camera.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/task/TaskSystem.h"
#include "ocean/OceanRenderable.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/RenderGraph.h"
#include "rendering/core/RenderPass.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/VirtualShadowMap.h"
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/wind/WindState.h"
#include "rendering/scene/SceneRenderInternal.h"
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/debug/DebugDraw.h"
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include "core/logging/Log.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <fstream>
#include <DirectXPackedVector.h> // P8C-2o: the kernel is FP16 on disk
#include <memory>
#include <utility>
#include "core/Helpers.h" // GetTimeSeconds (P2 adaptation delta)
#include "core/diagnostics/DiagPaths.h" // P8C-2o kernel survey verdict
#include "rendering/core/ComputeDispatch.h"
#include "rendering/renderables/GBufferRenderable.h" // per-slot RT materials (B3 follow-up)
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "text/TextManager.h"
#include <optional>
#include "core/containers/inl_vector.h"
using namespace scene_internal;

// ocean.surface: the surf sim, the wake, the shore wetness, the shore depth.
void SceneRenderer::BuildOceanSurface(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // The surf sim and the wetness update follow the ocean sim and are grouped with each other:
    // both are tiny, both are ocean, and neither is an async candidate on its own. SurfSim is the
    // group's FIRST member, which is what lets it keep an outside prereq (BeginCLGroup's contract).
    rg.BeginCLGroup();
    // surf sim injection (pass-flow S3 pilot): the surf sim as its OWN pass, authored with
    // AddPass2 — the builder makes the frame's decisions, declares from them and returns the
    // record lambda; there is no separate Prepare to mirror. Third member of the compute CL
    // group, so it records into the same command list right after the FFT dispatches.
    // NOT the ocean sim: the surf sim touches none of the FFT sim's maps (it owns its own
    // wave/foam/spawner textures and reads the shore maps), so that prereq was ordering inherited
    // from when all of this was one graphics chain. Keeping it made the GRAPHICS queue wait for the
    // compute queue at the very top of the frame — measured: Pass_ObjectCompute overlapped exactly
    // 0% of anything until this arc and Main_TerrainDepth's were repointed.
    const size_t pSurfSim = rg.AddPass2(RenderPass::Main_SurfSim, { gb.pGiCompute },
        [this](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->ocean) { return {}; }
            return frame_->ocean->BuildSurfSimPass(ctx);
        });
    // A boat's wake (ocean/OceanWake): the field of the hulls' pressure, only while a boat is in the world. Ocean, small,
    // its own two textures and an upload buffer -- the same group, after the surf sim.
    const size_t pWake = gb.pWake = rg.AddPass2(RenderPass::Main_OceanWake, { pSurfSim },
        [this](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->ocean) { return {}; }
            return frame_->ocean->BuildWakePass(ctx);
        });
    gb.pWetness = rg.AddPass2(RenderPass::Main_ShoreWetness, { pWake },
        [this](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->ocean) { return {}; }
            return frame_->ocean->BuildWetnessPass(ctx);
        });
    rg.EndCLGroup();

    // pass-flow S6: the two OceanSimulation flags were read by the Prepare and read AGAIN by the
    // body; now the builder decides both once, validates every target AND its DSV (the body's
    // renderCascade used to skip on a null DSV, after the pass had declared for it), and commits
    // the cross-frame `shoreSdfDirty_` clear that used to happen mid-record.
    //
    // ORDERING NOTE for that clear: `OceanRenderable::BuildSurfSimPass` reads the same two flags
    // to keep the surf sim off a frame that rebuilds the shore maps. Its pass (Main_SurfSim) sits
    // earlier in the schedule, so its builder runs BEFORE this one — the flag it sees is the same
    // one it saw when the clear lived in the record body.
    // Repointed off the ocean sim for the same reason as Main_SurfSim above: this pass renders the
    // shore depth map and builds its SDF, and reads nothing the sim writes.
    gb.pShoreDepth = rg.AddPass2(RenderPass::Main_TerrainDepth, { gb.pGiCompute },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            OceanSimulation* oceanSim = frame_->oceanSimulation;
            if (!oceanSim) { return {}; }
            ShoreDepthPoints pts{};
            ID3D12Resource* const shoreDepth = oceanSim->GetShoreDepthResource();
            pts.drawDepth = oceanSim->ShouldRenderShoreDepth() && shoreDepth != nullptr &&
                            oceanSim->GetShoreDepthDsv().ptr != 0;
            ID3D12Resource* const sdfSource = oceanSim->GetShoreSdfSourceResource();
            ID3D12Resource* const scratch = oceanSim->GetShoreSdfScratchResource();
            ID3D12Resource* const sdf = oceanSim->GetShoreSdfResource();
            pts.buildSdf = oceanSim->ShouldBuildShoreSdf() && sdfSource != nullptr &&
                           scratch != nullptr && sdf != nullptr &&
                           oceanSim->GetShoreSdfSourceDsv().ptr != 0 &&
                           oceanSim->CanBuildShoreSdf();
            if (!pts.drawDepth && !pts.buildSdf) { return {}; }

            // The map is static now, so the depth window is re-rendered once per level rather
            // than every time the camera crosses a snap step.
            bool opened = false;
            if (pts.drawDepth)
            {
                LOG_DEBUG(logging::LogCategory::Ocean, "shore depth: rendered (centre {:.2f} {:.2f}, {} objects)",
                    oceanSim->GetShoreViewCenter().x, oceanSim->GetShoreViewCenter().y,
                    oceanSim->GetShoreDepthView().queue.VisibleBuckets()[BucketIndex(SceneRenderQueue::BucketType::OpaqueSimple)].size() +
                    oceanSim->GetShoreDepthView().queue.VisibleBuckets()[BucketIndex(SceneRenderQueue::BucketType::OpaqueComplex)].size());
                pts.depthWrite = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(shoreDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                ctx.NextPoint();
                pts.depthRead = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(shoreDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                opened = true;
            }
            if (pts.buildSdf)
            {
                // Its own point rather than riding the depth window's read point: the two
                // cascades draw between them, and a point is emitted wholesale at its first
                // match.
                if (opened) { ctx.NextPoint(); }
                pts.sdfWrite = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(sdfSource, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                ctx.NextPoint();
                pts.sdfRead = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(sdfSource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                // The flood's ping-pong pair, taken at the same point the source becomes
                // readable — which is where BuildShoreSdf's own two UAV requests land.
                ctx.Use(scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(sdf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                // ...and the flood's closing transition, which it still performs by name.
                ctx.NextPoint();
                ctx.Use(sdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                // Cross-frame state, committed in the builder: the record body used to clear it
                // AFTER BuildShoreSdf, including on the runs where the flood bailed out.
                oceanSim->MarkShoreSdfBuilt();
            }
            const SceneView* const shoreView = &oceanSim->GetShoreDepthView();
            return [this, renderer, shoreView, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassShoreDepth);
                Pass_ShoreDepth(renderer, c, shoreView, pts);
            };
        });
}

// ocean.waterMask: the hulls' lids into the water's crossings.
void SceneRenderer::BuildWaterMask(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // The water masks' lids (ocean/WaterMask.h): the hulls' caps and curtains into the crossings the ocean surface counts,
    // drawn before it. Only on a frame a marked hull is in view (its builder returns nothing otherwise).
    gb.pWaterMask = rg.AddPass2(RenderPass::Main_WaterMask, { gb.pCompose },
        [this](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->ocean || !frame_->camera || !WaterDrawsThisFrame()) { return {}; }
            return frame_->ocean->BuildWaterMaskPass(ctx, *frame_->camera);
        });
}

// ocean.readback: the cascades and the shore map into the buoyancy's readback.
void SceneRenderer::BuildOceanReadback(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Buoyancy: the first 1-2 FFT cascades and the shore depth map into a readback ring, read by
    // the CPU the first frame the GPU is known done with it -- never waited on. After the sim (the
    // cascades) and after the shore map this frame may have re-rendered; nothing consumes it on the
    // GPU, so it hangs off the graph as a leaf. Built only on a frame something floats.
    //
    // GRAPHICS queue, measured: the same copies inside the async Main_ObjectCompute cost the frame
    // ~108 us against ~6 us here (A/B floating vs not, same binary): the ocean draw waits for that
    // pass, so there is no slack to hide 1 MB of PCIe in.
    //
    // HERE, next to the ocean draw, and not after the shore map where it used to sit: its prereq on the ASYNC
    // Main_ObjectCompute is a cross-queue wait, and in the prologue it parked the whole graphics queue at the top of
    // every frame until the sim had run -- the start-of-frame hole of the owner's trace (2026-10-21, wind_test,
    // SDSM): Pass_PrologueClear, then nothing for a median 0.69 ms until Pass_OceanReadback / Pass_ShadowCull, the sim
    // itself only 114 us of it; the rest is two queue hand-overs. Main_Transparent waits for the sim anyway (the ocean
    // samples its maps), so the copy rides that wait, and the CPU reads it no later (the same frame fence).
    rg.AddPass2(RenderPass::Main_OceanReadback, { gb.pObjectCompute, gb.pShoreDepth, gb.pCompose, gb.pWake },
        [this](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->ocean) { return {}; }
            return frame_->ocean->BuildReadbackPass(ctx);
        });
}

// ocean: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideOcean(Renderer* renderer, const SceneFrameData& frame)
{
    // P7: hand the ocean this frame's medium. Once per frame, from the one place that owns the
    // render settings, so the water and the opaque compose pass are always given the same numbers.
    if (frame.ocean)
    {
        const HeightFogPacked fog =
            PackHeightFog(frame.settings.heightFog, frame.dirLight != nullptr,
                          frame.dirLight ? frame.dirLight->GetOuterSpaceLuminance() : 0.0f);
        frame.ocean->SetFogParams(fog.params0, fog.params1, fog.params2);
        frame.ocean->SetFogDebugView(g_fogDebugView);
        frame.ocean->SetReflectionNormalCascades(frame.settings.waterReflectionNormalCascades);
        frame.ocean->SetReflectionNormalFilter(frame.settings.waterReflectionNormalFilter);
    }
}
