// The frame's render graph: its features and its steps (architecture plan R8.2; before it, R5's seven phases).
//
// kFeatures names every feature of the frame and the two hooks it may have besides its passes: Reconcile, at the frame's
// GPU-idle point (R8.1: RenderScene::Render; what frames in flight read is made, freed or resized only there), and Decide,
// once a frame before the first pass is registered (DecideFrame runs them in this order, which the decisions rely on: the
// fog reads the sky visibility the ray tracing decided). kFrameSteps is the frame's SHAPE: each row one feature's passes at
// one point of the schedule, in registration order -- a feature stands at several (the sky at five, the clouds at three).
// Nothing in a step decides anything: DecideFrame settled the frame before the first one ran, and every AddPass2 builder
// runs later still, from ExecuteParallel. A step is pure registration, so the only thing the table must keep is ORDER.
//
// GraphBuild carries the indices (and the two values) that cross a step; one used inside a step stays a local. Each step
// opens the aliases its code spells (`rg`, `D`, `P`), so the bodies moved from the phases unchanged to the character.
//
// A CL GROUP DOES NOT STRADDLE A STEP. BeginCLGroup/EndCLGroup bracket a shared command list, and a step boundary in the
// middle of one would put its members' recording in two places: BuildFrameGraph checks it after every step.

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
#include "rendering/core/Renderer.h"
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
using namespace scene_internal;

// ------------------------------------------------------------------------------------------------ the frame's table
// The features, in the order their Decide runs (and their Reconcile). Hooks live with the feature's steps.
const SceneRenderer::Feature SceneRenderer::kFeatures[] = {
    { "rayTracing", nullptr, &SceneRenderer::DecideRayTracing },
    { "gi", &SceneRenderer::ReconcileGi, nullptr },
    { "exposure", nullptr, &SceneRenderer::DecideExposure },
    { "bloom", &SceneRenderer::ReconcileBloom, &SceneRenderer::DecideBloom },
    { "reflections", nullptr, &SceneRenderer::DecideReflections },
    { "ocean", nullptr, &SceneRenderer::DecideOcean },
    { "shadows", nullptr, &SceneRenderer::DecideShadows },
    { "fog", nullptr, &SceneRenderer::DecideVolumetricFog },
    { "clouds", &SceneRenderer::ReconcileClouds, &SceneRenderer::DecideClouds },
    { "lightShafts", nullptr, &SceneRenderer::DecideLightShafts },
    { "dlss", nullptr, &SceneRenderer::DecideDlss },
    { "gbuffer", nullptr, &SceneRenderer::DecideCameraOcclusion },
    { "sky", nullptr, nullptr },
    { "prologue", nullptr, nullptr },
    { "skyOcclusion", nullptr, nullptr },
    { "visibility", nullptr, nullptr },
    { "ao", nullptr, nullptr },
    { "skyVis", nullptr, nullptr },
    { "lighting", &SceneRenderer::ReconcileLightGrid, &SceneRenderer::DecideLightGrid }, // the light grid (L1)
    { "glass", nullptr, nullptr },
    { "forward", nullptr, nullptr },
    { "overlays", nullptr, nullptr },
    // The editor's part of the frame (rendering/core/EditorChannels.h: its steps register nothing without the editor).
    { "editor", nullptr, nullptr },
    { "post", nullptr, nullptr },
};

// The frame, in schedule order.
const SceneRenderer::Step SceneRenderer::kFrameSteps[] = {
    { "sky", "luts", &SceneRenderer::BuildSkyLuts },
    { "clouds", "environment", &SceneRenderer::BuildCloudEnvironment },
    { "sky", "environment", &SceneRenderer::BuildSkyEnvironment },
    { "prologue", "clearAndCompute", &SceneRenderer::BuildFramePrologue },
    { "lighting", "grid", &SceneRenderer::BuildLightGrid }, // SceneRenderer_Lighting.cpp
    { "rayTracing", "accelerationStructures", &SceneRenderer::BuildRtAccelerationStructures },
    { "clouds", "shadow", &SceneRenderer::BuildCloudShadow },
    { "ocean", "surface", &SceneRenderer::BuildOceanSurface },
    { "skyOcclusion", "map", &SceneRenderer::BuildSkyOcclusionMap },
    { "shadows", "sun", &SceneRenderer::BuildSunShadows },
    { "shadows", "local", &SceneRenderer::BuildLocalShadows },
    { "gbuffer", "base", &SceneRenderer::BuildGBuffer },
    { "visibility", "occlusionQueries", &SceneRenderer::BuildOcclusionQueries },
    { "shadows", "vsmPages", &SceneRenderer::BuildVsmPages },
    { "shadows", "sdsm", &SceneRenderer::BuildSdsmShadows },
    { "visibility", "hzb", &SceneRenderer::BuildHzb },
    { "visibility", "hzbTest", &SceneRenderer::BuildVisTest },
    { "ao", "gtao", &SceneRenderer::BuildGtao },
    { "reflections", "rtTrace", &SceneRenderer::BuildRtReflectionTrace },
    { "skyVis", "trace", &SceneRenderer::BuildSkyVisibility },
    { "gi", "probes", &SceneRenderer::BuildGi }, // SceneRenderer_Gi.cpp
    { "sky", "view", &SceneRenderer::BuildSkyView },
    { "clouds", "trace", &SceneRenderer::BuildCloudTrace },
    { "fog", "volume", &SceneRenderer::BuildVolumetricFog },
    { "lighting", "lights", &SceneRenderer::BuildLights },
    { "sky", "skybox", &SceneRenderer::BuildSkybox },
    { "reflections", "toCompose", &SceneRenderer::BuildReflectionChain },
    { "rayTracing", "debugView", &SceneRenderer::BuildRtDebugView },
    { "glass", "reflections", &SceneRenderer::BuildGlassReflections },
    { "lighting", "counters", &SceneRenderer::BuildLightGridCounters }, // the grid's verify pass and counters' copy
    { "ocean", "waterMask", &SceneRenderer::BuildWaterMask },
    { "ocean", "readback", &SceneRenderer::BuildOceanReadback },
    { "forward", "translucency", &SceneRenderer::BuildForward },
    { "lightShafts", "bloom", &SceneRenderer::BuildLightShafts },
    { "editor", "objectIdPick", &SceneRenderer::BuildObjectIdPick },
    { "overlays", "debugDraw", &SceneRenderer::BuildDebugDraw },
    { "editor", "selectionOutline", &SceneRenderer::BuildSelectionOutline },
    { "lighting", "gridDebug", &SceneRenderer::BuildLightGridDebug }, // the heat map, over the lit frame
    { "sky", "debug", &SceneRenderer::BuildSkyDebug },
    { "exposure", "metering", &SceneRenderer::BuildExposureMetering },
    { "dlss", "upscale", &SceneRenderer::BuildDlss },
    { "post", "tonemap", &SceneRenderer::BuildTonemap },
};

void SceneRenderer::BuildFrameGraph(Renderer* renderer, GraphBuild& gb)
{
    for (const Step& step : kFrameSteps)
    {
        (this->*step.build)(renderer, gb);
        if (gb.rg.InCLGroup())
        {
            char msg[192];
            std::snprintf(msg, sizeof(msg), "frame step %s.%s left a CL group open: a group brackets one command list and "
                          "must not straddle a step (SceneRenderer_Graph.cpp)", step.feature, step.name);
            RendererInvariantFailure(msg);
        }
    }
}

void SceneRenderer::Reconcile(Renderer* renderer, GpuIdlePoint& idle, const SceneFrameData& frame)
{
    for (const Feature& feature : kFeatures)
    {
        if (feature.reconcile) { (this->*feature.reconcile)(renderer, idle, frame); }
    }
}

// R6: every decision this frame takes, taken ONCE, here, before a single pass is registered.
//
// What used to be here was a mix: five members, eight locals, and three blocks of cross-frame
// history bookkeeping, interleaved with the graph construction that reads them. The split is by
// LIFETIME, not by topic — `decisions_` dies with the frame, the members it reads and updates
// (the SSR and VSM histories, the pre-exposure pair) are exactly the things that do not.
//
// Runs after EnsureFrameResources, so the deferred targets it queries are this frame's, and before
// the graph is built, so no builder can observe a half-decided frame.
void SceneRenderer::DecideFrame(Renderer* renderer, const SceneFrameData& frame)
{
    decisions_ = FrameDecisions{};
    // R8.2: each feature's own block, in the order of kFeatures (SceneRenderer_Graph.cpp) -- the order the blocks had
    // here, which they rely on (the fog reads the sky visibility the ray tracing decided and the pre-exposure).
    for (const Feature& feature : kFeatures)
    {
        if (feature.decide) { (this->*feature.decide)(renderer, frame); }
    }
}

std::vector<std::string> SceneRenderer::CheckFrameTables()
{
    std::vector<std::string> problems;
    const auto known = [](std::string_view name) {
        return std::any_of(std::begin(kFeatures), std::end(kFeatures), [name](const Feature& f) { return name == f.name; });
    };
    for (size_t i = 0; i < std::size(kFeatures); ++i)
    {
        const Feature& f = kFeatures[i];
        for (size_t j = 0; j < i; ++j)
        {
            if (std::string_view(f.name) == kFeatures[j].name) { problems.push_back(std::string("feature ") + f.name + " listed twice"); }
        }
        const bool stands = std::any_of(std::begin(kFrameSteps), std::end(kFrameSteps),
                                        [&f](const Step& s) { return std::string_view(s.feature) == f.name; });
        if (!stands && !f.reconcile && !f.decide) { problems.push_back(std::string("feature ") + f.name + " has no hook and no step"); }
    }
    for (size_t i = 0; i < std::size(kFrameSteps); ++i)
    {
        const Step& s = kFrameSteps[i];
        if (!known(s.feature)) { problems.push_back(std::string("step ") + s.feature + "." + s.name + " names no feature of kFeatures"); }
        if (!s.build) { problems.push_back(std::string("step ") + s.feature + "." + s.name + " builds nothing"); }
        for (size_t j = 0; j < i; ++j)
        {
            if (std::string_view(s.feature) == kFrameSteps[j].feature && std::string_view(s.name) == kFrameSteps[j].name)
            {
                problems.push_back(std::string("step ") + s.feature + "." + s.name + " listed twice");
            }
        }
    }
    return problems;
}

// prologue.clearAndCompute: the prologue clear, texture streaming, the objects' compute.
void SceneRenderer::BuildFramePrologue(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // The cloud shadow map and the AS build are registered after the prologue clear, below.
    gb.pBuildAS = (size_t)-1;

    // CL group (step 5): the prologue clear and the object-compute dispatches are
    // two tiny back-to-back lists with no mtDeps; share one command list.
    rg.BeginCLGroup();
    // pass-flow S5: the clear itself performs no transitions (measured), so the only declarations
    // here are for resources this pass does not touch — see below.
    //
    // ASYNC COMPUTE — D7's RELEASE half for Main_ObjectCompute, and the thing whose absence kept
    // that pass on the graphics queue through step 10.
    //
    // The ocean's maps go round a cycle that crosses the queue boundary twice per frame: the sim
    // writes them (compute), the ocean surface samples them in a PIXEL shader at the end of the
    // frame (graphics), and the next frame's sim takes them again. The acquire half has always had
    // a home — OceanRenderable::PrepareRender adds the PIXEL bit on the graphics queue. The release
    // half did not: stripping that bit has to happen on the graphics queue too, and the transparent
    // pass fans out over several command lists, so it cannot ride a barrier point there.
    //
    // It rides one HERE instead. This pass is the frame's first, it is on the graphics queue, and
    // Main_ObjectCompute depends on it directly — which is exactly the shape Main_Hzb has for
    // Main_RTTrace. One transition per map, in a pass that was already being recorded.
    gb.pClear = rg.AddPass2(RenderPass::Main_PrologueClear, gb.environmentDeps, {}, {},
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            // The point is taken UNCONDITIONALLY, so the pass has one shape whether or not the
            // level has an ocean; with no maps to hand over the point is empty and the emit is a
            // no-op. A barrier set that appears and disappears with the level is the kind of thing
            // that works everywhere except the one scene nobody captures.
            ctx.NextPoint();
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            // Release the previous forward frame's PIXEL bit before async RT consumes IBL.
            if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (OceanSimulation* oceanSim = frame_->oceanSimulation)
            {
                // Guarded per resource exactly as the sim's own Prepare guards them: registering a
                // transition the compile then cannot match is fatal under compiled barriers.
                constexpr D3D12_RESOURCE_STATES kComputeLegal =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (ID3D12Resource* d = oceanSim->GetDisplacementResource()) { ctx.Use(d, kComputeLegal); }
                if (ID3D12Resource* p = oceanSim->GetPreviousDisplacementResource()) { ctx.Use(p, kComputeLegal); }
                if (ID3D12Resource* f = oceanSim->GetFoamResource()) { ctx.Use(f, kComputeLegal); }
            }
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassPrologueClear);
                Pass_PrologueClear(renderer, c, point);
            };
        });

    // Texture streaming A2: this frame's mip copies, first on the graphics queue so every later
    // pass sees the swapped-in resources in their resting state. Empty when nothing is ready.
    auto pTexStream = rg.AddPass2(RenderPass::Main_TextureStreaming, { gb.pClear },
        [renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            streaming::TextureStreaming* ts = renderer->GetTextureStreaming();
            return ts ? ts->BuildPass(renderer, ctx) : std::function<void(RenderGraphPassContext)>{};
        });

    // pass-flow S7b: the builder walks the scene ONCE and collects the objects whose compute will
    // actually record; the body runs that list instead of re-walking and re-filtering. The two
    // walks agreeing was previously a matter of the two filters staying identical by hand.
    //
    // Async-compute step 9: ONE builder, TWO passes, split on `ComputeFeedsShadowCull()`. The two
    // halves have nothing in common but the walk: the GI rotation is read by Main_ShadowCull two
    // passes later (no slack, never moves), while the ocean sim and the particles are not read
    // until Main_Transparent at the end of the frame. Sharing the lambda keeps the ONE walk and
    // the ONE overflow rule; only the predicate differs.
    auto computeBuilder = [this, renderer](bool feedsShadowCull, Profiler::ScopeNameKey scope) {
        return [this, renderer, feedsShadowCull, scope](RenderGraphPassContext& ctx)
            -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->objects) { return {}; }
            ObjectComputeList& list = graphPass_.computeObjects[feedsShadowCull ? 1u : 0u]; // read by the body
            list.clear();
            for (const auto& obj : *frame_->objects)
            {
                if (!obj) { continue; }
                if (obj->ComputeFeedsShadowCull() != feedsShadowCull) { continue; }
                if (!obj->PrepareCompute(ctx)) { continue; }
                if (list.size() >= list.capacity())
                {
                    // The cap is a budget, not a guess: it must not silently drop work.
                    RendererInvariantFailure("object compute: list overflow (raise kMaxComputeObjects)");
                    break;
                }
                list.push_back(obj.get());
            }
            if (list.empty()) { return {}; }
            return [this, renderer, feedsShadowCull, scope](RenderGraphPassContext c) {
                CPU_SCOPE(scope);
                Pass_ObjectCompute(renderer, c, graphPass_.computeObjects[feedsShadowCull ? 1u : 0u], scope);
            };
        };
    };

    // The GI rotation. Stays on the graphics queue permanently — Main_ShadowCull's scatter reads
    // the very buffer this writes, so there is no window to hide it in.
    gb.pGiCompute = rg.AddPass2(RenderPass::Main_GpuInstanceCompute, { gb.pClear, pTexStream },
        computeBuilder(/*feedsShadowCull=*/true, ProfilerScopes::kPassGpuInstanceCompute));
    rg.EndCLGroup();

    // Ocean sim + particles. OUT of the CL group (a grouped pass cannot change queue), which is the
    // +1 command list the split costs.
    //
    // ASYNC COMPUTE. Step 10 left this on the graphics queue because D7's release half had no home
    // and the compile refused the move by name (`Ocean.PrevDisplacement` in 0xC0). Both halves now
    // exist, and neither is a special case bolted onto this pass:
    //   - the sim stopped parking its maps in NON_PIXEL|PIXEL, a state it set only for a consumer
    //     several passes away. It leaves them NON_PIXEL, which is legal on both queues.
    //   - the consumer that actually samples them in a pixel shader acquires the bit itself
    //     (OceanRenderable::PrepareRender, graphics queue) — including the foam map, which was
    //     being read UNDECLARED and only worked because the sim pre-set its state.
    //   - Main_PrologueClear strips the bit again at the top of the next frame, on the graphics
    //     queue, in a pass this one depends on directly. That is the release.
    // The prereq on `pClear` is therefore LOAD-BEARING and not redundant with pGiCompute: it is
    // both the hand-over and the fence edge (a cross-queue wait comes from prereqs and mtDeps
    // alike — see RenderGraph's batch walk).
    gb.pObjectCompute = rg.AddPass2(RenderPass::Main_ObjectCompute, RenderQueue::AsyncCompute,
        { gb.pClear, gb.pGiCompute },
        computeBuilder(/*feedsShadowCull=*/false, ProfilerScopes::kPassObjectCompute));
}
