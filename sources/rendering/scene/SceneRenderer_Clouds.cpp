// The clouds' steps of the frame (architecture plan R8.2, SceneRenderer_Graph.cpp kFrameSteps): the noise and the
// overlay the sky's capture composites, the shadow map (async), the view trace after the aerial volume; their
// decision and their Reconcile. The passes and resources are VolumetricCloud (rendering/lighting).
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

// Plan part C: the frame's cloud inputs, from what this renderer owns or is handed. The trace's
// half of it (the aerial volume) is only known after BuildAerial, so the shadow pass, registered
// in the prologue, sees `aerialBuilt` false -- it does not read the volume.
VolumetricCloud::FrameInputs SceneRenderer::MakeCloudInputs(Renderer* renderer) const
{
    VolumetricCloud::FrameInputs in{};
    in.settings = &frame_->settings.volumetricCloud;
    const Camera& camera = *frame_->camera;
    in.invViewProjNoJitter = camera.GetInvProjMatrixNoJitter() * camera.GetInvViewMatrix();
    in.viewProjNoJitter = camera.GetViewProjMatrixNoJitter();
    in.prevViewProjNoJitter = camera.GetPrevViewProjMatrixNoJitter();
    in.cameraPos = camera.GetPosition();
    const mat4& projNoJitter = camera.GetProjMatrixNoJitter();
    in.projZ33 = projNoJitter.m._33;
    in.projZ43 = projNoJitter.m._43;
    in.planetRadiusKm = frame_->settings.skyAtmosphere.parameters.AtmosphereRadii[0];
    // TIME-OF-DAY PLAN N3: THE CLOUDS' LIGHT. The sun while it can still reach the layer's top -- which
    // it does for minutes after it has set at the ground: the earth's shadow climbs, covering heights
    // below R (1 / cos d - 1) at a depression d (the layer's top, ~3.5 km, until ~1.9 degrees) -- then the
    // moon, if the moon lights the ground. Its light reaches each sample through the air (the march's
    // per-sample transmittance), so a cloud above the shadow is lit pink by a sun the beach has lost.
    // ONE LIGHT AT A TIME, not UE's second-light permutation: when the sun leaves the layer's top its
    // light there is already zero and the twilight sky outshines the moon a hundred times over, so the
    // moon arriving then is invisible -- and the march pays for one shadow ray, at night as by day.
    // The cloud shadow map stays the GROUND's light's. Without the sky's LUT (an HDRI sky) the clouds
    // keep the ground's light with the air applied at the camera, as before.
    {
        const DirectionalLight* sun = frame_->skyLight ? frame_->skyLight : frame_->dirLight;
        const DirectionalLight* ground = frame_->dirLight;
        const bool moonLightsGround = frame_->skyMoon.present && frame_->skyMoon.lightsGround;
        const DirectionalLight* cloudLight = ground;
        in.shadowDirection = ground->GetDirection();
        in.lightBody = moonLightsGround ? 1u : 0u;
        const auto& sky = frame_->settings.skyAtmosphere;
        if (render::g_cloudPerSampleTransmittance && sky.mode != 0u && skyAtmosphere_.Ready())
        {
            const float topKm = in.planetRadiusKm + frame_->settings.volumetricCloud.layerBottomKm +
                                std::max(frame_->settings.volumetricCloud.layerHeightKm, 0.001f);
            const float reachDeg = std::acos(std::clamp(in.planetRadiusKm / topKm, 0.0f, 1.0f)) * 57.2957795f + 0.3f;
            const float sunElevationDeg = std::asin(std::clamp(-sun->GetDirection().y, -1.0f, 1.0f)) * 57.2957795f;
            if (!moonLightsGround || sunElevationDeg > -reachDeg) { cloudLight = sun; in.lightBody = 0u; }
            in.perSampleTransmittance = true;
            in.atmosphereTopKm = sky.parameters.AtmosphereRadii[1];
            in.transmittanceResource = skyAtmosphere_.TransmittanceResource();
            in.transmittanceSrv = skyAtmosphere_.TransmittanceSrv();
            in.sunIlluminance = cloudLight->GetOuterSpaceIlluminance();
        }
        else
        {
            in.sunIlluminance = ground->GetAboveCloudsColor(); // the deck's top is in full sun
        }
        in.sunDirection = cloudLight->GetDirection();
    }
    in.aerialBuilt = skyAtmosphere_.AerialBuilt();
    in.aerialStartKm = std::max(0.0f, frame_->settings.skyAtmosphere.aerialStartDepthMetres) / kMetresPerKm;
    in.aerialResource = skyAtmosphere_.AerialResource();
    in.aerialSrv = skyAtmosphere_.AerialSrv();
    in.distantActive = skyAtmosphere_.DistantActive();
    in.distantResource = skyAtmosphere_.DistantResource();
    in.distantSrv = skyAtmosphere_.DistantSrv();
    in.preExposure = preExposure_;
    in.prevPreExposure = prevPreExposure_;
    if (frame_->wind)
    {
        in.windDirXZ = frame_->wind->windDirXZ;
        in.windTime = frame_->wind->time;
    }
    const auto& D = renderer->GetDeferredForFrame();
    in.outputWidth = D.cloudWidth;
    in.outputHeight = D.cloudHeight;
    in.depthWidth = renderer->GetRenderWidth();
    in.depthHeight = renderer->GetRenderHeight();
    in.resolveWidth = D.cloudResolvedWidth;
    in.resolveHeight = D.cloudResolvedHeight;
    in.resolveScale = renderer->GetCloudTraceMode() == 0u ? 2u : 1u;
    in.historyValid = decisions_.cloudHistoryValid;
    in.frameIndex = static_cast<unsigned>(renderer->GetTotalFrameNumber() & 1023ull);
    in.debugView = frame_->settings.volumetricCloud.debugView;
    return in;
}

// clouds.environment: the noise set and the overlay the sky's capture composites.
void SceneRenderer::BuildCloudEnvironment(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    if (decisions_.volumetricCloud)
    {
        gb.pCloudNoise = volumetricCloud_.BuildNoise(renderer, rg, frame_->settings.volumetricCloud);
        gb.cloudOverlay = volumetricCloud_.MakeEnvironmentOverlay(renderer, MakeCloudInputs(renderer), gb.pCloudNoise,
                                                               skyAtmosphere_.DistantMajorRevision());
    }
    else
    {
        volumetricCloud_.ClearFrameState();
    }
}

// clouds.shadow: the cloud shadow map (async).
void SceneRenderer::BuildCloudShadow(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    if (decisions_.volumetricCloud)
    {
        gb.pCloudShadow = volumetricCloud_.BuildShadow(renderer, rg, MakeCloudInputs(renderer), gb.pClear);
    }
}

// clouds.trace: the clouds' march and resolve (async).
void SceneRenderer::BuildCloudTrace(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Plan C2: the clouds' march and resolve, after the depth it clamps to and the aerial volume it
    // hazes with (pAerial chains from the SkyView LUT and the distant light); compose applies the
    // result, and that edge rides the reflection group's first member (withFog in BuildReflectionChain).
    gb.pCloud = GraphBuild::kNone;
    if (decisions_.volumetricCloud)
    {
        gb.pCloud = volumetricCloud_.BuildTrace(renderer, rg, MakeCloudInputs(renderer),
            { gb.pAerial, gb.pGbufDone, gb.pCloudNoise, GraphBuild::kNone }, 3);
        // No pass, no consumer: compose must not read a pair nobody wrote this frame.
        if (gb.pCloud == GraphBuild::kNone) { decisions_.volumetricCloud = false; }
    }
}

// clouds: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideClouds(Renderer* renderer, const SceneFrameData& frame)
{
    // Volumetric clouds (docs/volumetric_fog_sky_clouds_ssgi_plan.md, part C): the level has them,
    // the sky is procedural (the trace reads its distant light and aerial volume), the owner's
    // fixed resources built and the ring holds the half-res pair. History as the fog's: frames in
    // a row at this size under this camera history (a cut voids it).
    {
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        const VolumetricCloudSettings& c = frame.settings.volumetricCloud;
        const bool procedural = frame.settings.skyAtmosphere.mode != 0u;
        decisions_.volumetricCloud = c.enabled && procedural && volumetricCloud_.Ready() && frame.dirLight && frame.camera &&
            D.cloudTrace.Get() != nullptr && D.cloudTraceDepth.Get() != nullptr && D.cloudResolved.Get() != nullptr &&
            D.cloudResolvedDepth.Get() != nullptr && P.cloudResolved.Get() != nullptr && P.cloudResolvedDepth.Get() != nullptr &&
            D.cloudTraceUAV.ptr != 0 && D.cloudTraceDepthUAV.ptr != 0 && D.cloudResolvedUAV.ptr != 0 && D.cloudResolvedDepthUAV.ptr != 0 &&
            D.cloudTraceSRV.ptr != 0 && D.cloudTraceDepthSRV.ptr != 0 && D.cloudResolvedSRV.ptr != 0 && D.cloudResolvedDepthSRV.ptr != 0 &&
            P.cloudResolvedSRV.ptr != 0 && P.cloudResolvedDepthSRV.ptr != 0 && D.depthSRV.ptr != 0;
        const UINT w = D.cloudResolvedWidth, h = D.cloudResolvedHeight; // the history's own size
        const std::uint64_t rev = frame.camera ? frame.camera->GetHistoryRevision() : 0ull;
        const bool sameHistory = cloudHistoryWidth_ == w && cloudHistoryHeight_ == h && cloudHistoryRevision_ == rev;
        decisions_.cloudHistoryValid = decisions_.volumetricCloud && c.temporal && cloudHistoryFrames_ > 0u && sameHistory;
        cloudHistoryFrames_ = decisions_.volumetricCloud ? (sameHistory ? cloudHistoryFrames_ + 1u : 1u) : 0u;
        cloudHistoryWidth_ = w;
        cloudHistoryHeight_ = h;
        cloudHistoryRevision_ = rev;
        const int state = decisions_.volumetricCloud
            ? (1 + (decisions_.cloudHistoryValid ? 1 : 0) + (c.shadowMap ? 2 : 0))
            : ((c.enabled && !procedural) ? -2 : 0);
        if (state != cloudLogged_)
        {
            if (c.enabled && !procedural)
            {
                LOG_WARNING(logging::LogCategory::Render, "volumetric clouds: the level authors clouds but its sky is a cubemap; "
                            "they need the Sky Atmosphere object (procedural sky) and stay off");
            }
            LOG_INFO(logging::LogCategory::Render, "volumetric clouds: on={} history={} shadowMap={} trace={}x{} resolved={}x{} (frame {})",
                     decisions_.volumetricCloud ? 1 : 0, decisions_.cloudHistoryValid ? 1 : 0,
                     (decisions_.volumetricCloud && c.shadowMap) ? 1 : 0, D.cloudWidth, D.cloudHeight, w, h,
                     renderer->GetTotalFrameNumber());
            cloudLogged_ = state;
        }
    }
}

// clouds' Reconcile (R8.2): the clouds' volumes give their memory back while the clouds are off.
void SceneRenderer::ReconcileClouds(Renderer* renderer, GpuIdlePoint& idle, const SceneFrameData& frame)
{
    ReleaseUnwantedClouds(renderer, frame.settings.volumetricCloud.enabled);
    // Plan part C: the clouds' fixed resources, once the level asks for them AND the sky is
    // procedural (their light and haze come from its LUTs; on a cubemap sky nothing is allocated).
    // R8.2d: made here, at the point (was EnsureFrameResources) -- their file uploads wait through it.
    if (frame.settings.skyAtmosphere.mode != 0u)
    {
        volumetricCloud_.Prepare(renderer, frame.settings.volumetricCloud, idle);
    }
}

bool SceneRenderer::ReleaseUnwantedClouds(Renderer* renderer, bool wanted)
{
    if (!renderer || wanted || !volumetricCloud_.Held()) { return false; }
    volumetricCloud_.Retire(); // R16.10: to render::deferred (the frames in flight read them); Prepare makes them again
    cloudHistoryFrames_ = 0u;
    cloudLogged_ = -1;
    LOG_INFO(logging::LogCategory::Render, "volumetric clouds: resources freed (cloud.enabled off)");
    return true;
}
