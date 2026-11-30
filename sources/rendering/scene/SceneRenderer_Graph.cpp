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
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/ShadowGpuData.h"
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

namespace
{
    // Every pass that binds a texture for reading asks for BOTH shader-visible states:
    // the same target is read from pixel shaders and from compute in the same frame, and
    // one combined state is one barrier instead of a flip between them.
    constexpr D3D12_RESOURCE_STATES kSrvAll =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    SkyViewFrameData MakeSkyView(const SkyAtmosphereSettings& skySettings, float heightMetres,
                                 float preExposure, float sunRadius, const DirectionalLight* light,
                                 const SkyMoonFrame& moon, const NightSkyFrame& night)
    {
        SkyViewFrameData skyView{};
        const auto& a = skySettings.parameters;
        skyView.SkyPlanet[0] = a.AtmosphereRadii[0] + std::max(0.001f, heightMetres / kMetresPerKm);
        skyView.SkyPlanet[1] = a.AtmosphereRadii[0]; skyView.SkyPlanet[2] = a.AtmosphereRadii[1];
        skyView.SkyIlluminance[3] = skySettings.luminanceScale;
        skyView.SkyExposure[0] = preExposure;
        skyView.SkyExposure[1] = skySettings.skyLuminanceFactor; // UE SkyLuminanceFactor: the sky pixel, its capture, the distant light
        skyView.SkySunDirection[3] = sunRadius;
        if (light)
        {
            const auto d = -light->GetDirection();
            const float invLength = 1.0f / std::sqrt(std::max(1.e-12f, d.x*d.x + d.y*d.y + d.z*d.z));
            skyView.SkySunDirection[0] = d.x * invLength;
            skyView.SkySunDirection[1] = d.z * invLength;
            skyView.SkySunDirection[2] = d.y * invLength;
            // OUTER SPACE, not the attenuated colour: these LUTs integrate the extinction
            // themselves, so the attenuated one would count the atmosphere twice.
            const auto color = light->GetOuterSpaceIlluminance();
            skyView.SkyIlluminance[0] = color.x; skyView.SkyIlluminance[1] = color.y; skyView.SkyIlluminance[2] = color.z;
        }
        // Time-of-day plan N1: the moon, the atmosphere's second light, in the same local frame (x, z, y).
        if (moon.present)
        {
            skyView.SkyLight1Direction[0] = moon.toward[0];
            skyView.SkyLight1Direction[1] = moon.toward[2];
            skyView.SkyLight1Direction[2] = moon.toward[1];
            skyView.SkyLight1Direction[3] = moon.halfApexRad;
            for (int c = 0; c < 3; ++c)
            {
                skyView.SkyLight1Illuminance[c] = moon.illuminance[c];
                skyView.SkyMoonDisc[c] = moon.fullIlluminance[c];
            }
            skyView.SkyLight1Illuminance[3] = moon.earthshine;
            skyView.SkyMoonDisc[3] = moon.phaseAngleRad;
            skyView.SkyMoonDisc2[0] = moon.litScale;
            skyView.SkyMoonDisc2[2] = moon.discAdaptation; // N4: the eye's adaptation to the disc
            skyView.SkyMoonDisc2[3] = moon.limbAngle;      // N4: the bright limb's position angle
        }
        // Time-of-day plan N2: the night sky's light as a whole, for the distant light.
        if (night.present)
        {
            for (int c = 0; c < 3; ++c) { skyView.SkyNightGlow[c] = night.airglow[c]; }
            skyView.SkyNightGlow[3] = kNightStarsMeanRadiance * night.stars + kNightMilkyWayMeanRadiance * night.milkyWay;
        }
        return skyView;
    }

    // Time-of-day plan N2: the night sky as the sky pixel and its capture draw it. `mapReady`: the Milky
    // Way's map exists (generated this frame or before), else its layer is 0 and the map is not read.
    NightSkyFrameData MakeNightSky(const NightSkyFrame& night, bool mapReady)
    {
        NightSkyFrameData data{};
        if (!night.present) { return data; }
        for (int c = 0; c < 3; ++c) { data.nightGlow[c] = night.airglow[c]; }
        data.nightGlow[3] = kNightStarsMeanRadiance * night.stars + kNightMilkyWayMeanRadiance * night.milkyWay;
        data.nightLayers[0] = night.stars;
        data.nightLayers[1] = mapReady ? night.milkyWay : 0.0f;
        data.nightLayers[2] = night.twinkle;
        data.nightLayers[3] = night.timeSeconds;
        float* rows[3] = {data.nightRow0, data.nightRow1, data.nightRow2};
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c) { rows[r][c] = night.worldToEquatorial[r * 3 + c]; }
        }
        data.nightRow0[3] = 1.0f;
        return data;
    }
}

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
    { "lighting", nullptr, nullptr },
    { "glass", nullptr, nullptr },
    { "forward", nullptr, nullptr },
    { "overlays", nullptr, nullptr },
    { "post", nullptr, nullptr },
};

// The frame, in schedule order.
const SceneRenderer::Step SceneRenderer::kFrameSteps[] = {
    { "sky", "luts", &SceneRenderer::BuildSkyLuts },
    { "clouds", "environment", &SceneRenderer::BuildCloudEnvironment },
    { "sky", "environment", &SceneRenderer::BuildSkyEnvironment },
    { "prologue", "clearAndCompute", &SceneRenderer::BuildFramePrologue },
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
    { "ocean", "waterMask", &SceneRenderer::BuildWaterMask },
    { "ocean", "readback", &SceneRenderer::BuildOceanReadback },
    { "forward", "translucency", &SceneRenderer::BuildForward },
    { "lightShafts", "bloom", &SceneRenderer::BuildLightShafts },
    { "overlays", "debugAndSelection", &SceneRenderer::BuildOverlays },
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

// ------------------------------------------------------------------------------------------------ the steps, in order
// sky.luts: the sky's LUTs; the moon's and the night's maps, once.
void SceneRenderer::BuildSkyLuts(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    gb.pSkyLuts = skyAtmosphere_.Build(renderer, rg, frame_->settings.skyAtmosphere);
    // Plan part C: the noise set (seed-dirty) first -- the sky environment composites the clouds
    // from it (C4) -- then the environment, the distant light, and the cloud shadow map ahead of the
    // lighting and the fog that multiply it into the sun. The view trace itself is registered in
    // BuildCloudTrace (clouds.trace), after the aerial volume it reads.
    gb.pCloudNoise = GraphBuild::kNone;
    gb.pCloudShadow = GraphBuild::kNone;
    // Time-of-day N1: the moon's albedo + normal texture, generated once, the first frame a procedural
    // sky has a moon in it; the skybox that draws the disc is ordered behind it.
    gb.pSkyMoon = (frame_->settings.skyAtmosphere.mode != 0u && frame_->skyMoon.present)
        ? skyAtmosphere_.BuildMoon(renderer, rg) : GraphBuild::kNone;
    // N2: the Milky Way's map, once, the first frame a procedural sky has a night sky to draw (the
    // first such frame only asks for it; the next allocates and generates it).
    gb.pSkyNight = (frame_->settings.skyAtmosphere.mode != 0u && frame_->nightSky.present && frame_->nightSky.milkyWay > 0.0f)
        ? skyAtmosphere_.BuildNight(renderer, rg) : GraphBuild::kNone;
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

// sky.environment: the fog's sky light, the capture, the distant light.
void SceneRenderer::BuildSkyEnvironment(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto environmentView = MakeSkyView(frame_->settings.skyAtmosphere, 1.0f, 1.0f, 0.0f, frame_->skyLight,
                                             frame_->skyMoon, frame_->nightSky);
    // The height fog's colour this frame (UE ComputeInscatteringColor): the distant sky light times UE's
    // SkyLuminanceFactor, which UE bakes into that LUT and ours keeps out of the light. Every PackHeightFog reads it --
    // the sky's capture below too, so it is set first (the LUT's readback is a few frames old either way).
    {
        float distant[3]{};
        const float f = std::max(frame_->settings.skyAtmosphere.skyLuminanceFactor, 0.0f);
        g_fogDistantSkyLight = skyAtmosphere_.DistantSkyLight(distant)
            ? float4(distant[0] * f, distant[1] * f, distant[2] * f, 1.0f) : float4(0.0f, 0.0f, 0.0f, 0.0f);
        // The sky's fill for the lit particles: lighting_cs's own cube and scale.
        const Skybox* sky = frame_->skybox;
        const bool fill = sky && sky->HasIbl() && frame_->dirLight;
        render::DirectPassInputs& direct = renderer->DirectInputs(); // R4.4
        direct.skyIrradiance = fill ? sky->IrradianceSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
        direct.skyIrradianceScale = fill ? std::max(sky->GetExposure() * frame_->dirLight->GetSkyFillIntensity(), 0.0f) : 0.0f;
    }
    // UE's DistantHeightFog: the analytic fog at infinity in the sky's capture, so the probes -- the water's sky
    // reflection above all -- see the haze the frame shows (UE: the fog off, the far sea turns from the haze's grey to the
    // sunset's yellow; ours did not move). Compose's numbers; the probe at sea level (world height 0).
    {
        SkyEnvironmentFog fog{};
        if (g_fogInSkyCapture && frame_->dirLight)
        {
            const HeightFogPacked p = PackHeightFog(frame_->settings.heightFog, true, frame_->dirLight->GetOuterSpaceLuminance());
            const auto row = [](const float4& v) { return std::array<float, 4>{v.x, v.y, v.z, v.w}; };
            fog.params0 = row(p.params0);
            fog.params1 = row(p.params1);
            fog.params2 = row(p.params2);
            fog.inscatter = row(p.inscatter);
            fog.sunDirectional = row(p.sunDirectional);
            const float3 sun = frame_->dirLight->GetEffectiveColor();
            const float3 toSun = -frame_->dirLight->GetDirection();
            fog.sunColor = {sun.x, sun.y, sun.z, 0.0f};
            fog.sunDir = {toSun.x, toSun.y, toSun.z, 0.0f};
        }
        // Ultra Dynamic Sky's sky material: UDS's sky light captures its sky sphere, so the probes see the layer too.
        const UdsSkyFrameData& uds = frame_->udsSky;
        const auto row4 = [](const float v[4]) { return std::array<float, 4>{v[0], v[1], v[2], v[3]}; };
        fog.udsParams = row4(uds.params);
        fog.udsGlow = row4(uds.glow);
        fog.udsSun = row4(uds.sun);
        fog.udsMoon = row4(uds.moon);
        skyAtmosphere_.SetEnvironmentFog(fog);
    }
    const auto pEnvironment = skyAtmosphere_.BuildEnvironment(renderer, rg, frame_->settings.skyAtmosphere,
        environmentView, frame_->skybox, gb.pSkyLuts, &gb.cloudOverlay,
        MakeNightSky(frame_->nightSky, skyAtmosphere_.NightReady()), gb.pSkyNight);
    const auto pDistant = skyAtmosphere_.BuildDistant(renderer, rg, frame_->settings.skyAtmosphere, environmentView, pEnvironment);
    if (pDistant != GraphBuild::kNone) gb.environmentDeps.push_back(pDistant);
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

// rayTracing.accelerationStructures: the TLAS / BLAS build (async).
void SceneRenderer::BuildRtAccelerationStructures(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // The two async passes with nothing to wait for -- the RT acceleration-structure build and the cloud shadow map --
    // are ANCHORED to this frame's prologue clear (2026-10-23). With no prereq they floated onto the PREVIOUS frame's
    // tail: the CPU runs ahead of a GPU-bound frame, so a compute segment that waits on nothing executes the moment
    // the compute queue is free, and they landed beside Main_SpotLights / Main_PointLights -- compute against compute.
    // Waiting on `pClear` puts them beside this frame's shadow cull, point shadows and G-buffer raster, where the SMs
    // have room. Measured (wind_test, level camera, wind running, interleaved x3 in one binary, every anchored run
    // faster): CPU.Frame 3.846 -> 3.812 ms, PointLights -0.022, SpotLights -0.010, PointShadows +0.019.
    // `pClear` covers the cloud noise too: that is a graphics pass registered before it, and a cross-queue wait is
    // signalled after the producer's batch, so everything earlier on the graphics queue has completed.
    if (decisions_.rtBuildAS)
    {
        // pass-flow S5: AddPass2, though this pass declares NOTHING — measured: it performs no
        // transitions (the AS build bypasses the barrier compile entirely, the AS buffers stay in
        // RAYTRACING_ACCELERATION_STRUCTURE). The builder is the whole registration, so there is no
        // second lambda that could start declaring behind the body's back.
        // ASYNC COMPUTE (step 10). The cleanest mover in the frame, and the one that tests a
        // different WORKLOAD character than RTTrace did:
        //   - it declares NOTHING, so it has no D7 hand-over problem at all — the class of blocker
        //     that stopped the ocean sim;
        //   - it runs at the top of the frame and its only consumer is Main_RTTrace, after the
        //     G-buffer, so the slack is ~1.5 ms;
        //   - its cross-queue edge comes from Main_RTTrace's explicit mtDep on it, NOT from any
        //     resource declaration. That mtDep is load-bearing (R14) and must not be tidied away.
        // An acceleration-structure build is more fixed-function than the bandwidth-bound compute
        // RTTrace runs, which is exactly why it is worth measuring separately.
        gb.pBuildAS = rg.AddPass2(RenderPass::Main_BuildAS, RenderQueue::AsyncCompute, { gb.pClear },
            [this, renderer](RenderGraphPassContext&) -> std::function<void(RenderGraphPassContext)> {
                return [this, renderer](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassBuildAS);
                    rtAs_.Build(renderer, c, *frame_, resources_.GetRtWindDeformMaterial().get());
                };
            });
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

// skyOcclusion.map: the world from above, reduced (the sky visibility's fallback).
void SceneRenderer::BuildSkyOcclusionMap(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Plan S's fallback without RT (SkyOcclusionMap): the world drawn from above -- the casters top-down and bottom-up,
    // the terrain top-down -- on a frame the camera moved a snap step or the caster set changed, then reduced into the
    // two levels Main_SkyVisFallback marches. Pass_CSM's shape: the depths' point, then the casters' own (a GPU-instanced
    // caster's instance buffer, which its RecordShadow asks for by name). Empty on every other frame.
    const size_t pSkyOccDraw = rg.AddPass2(RenderPass::Main_SkyOcclusionMap, { gb.pGiCompute },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            SkyOcclusionMap* map = frame_->skyOcclusion;
            if (!map || !map->DrawThisFrame()) { return {}; }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->TopDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.Use(map->BottomDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.Use(map->TerrainDepth(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, &map->ObjectsView(), 1, /*indirect=*/false);
            PrepareOpaqueDrawStates(ctx, &map->TerrainView(), 1, /*indirect=*/false);
            map->MarkDrawRegistered();
            return [this, renderer, map, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSkyOcclusionMap);
                Pass_SkyOcclusionMap(renderer, c, *map, point);
            };
        });
    gb.pSkyOcclusion = rg.AddPass2(RenderPass::Main_SkyOcclusionReduce, { pSkyOccDraw },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            SkyOcclusionMap* map = frame_->skyOcclusion;
            if (!map || !map->DrawRegistered()) { return {}; }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->TopDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->BottomDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->TerrainDepth(), SkyOcclusionMap::kDepthRest);
            ctx.Use(map->NearLevel(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            const std::uint32_t pointFar = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->NearLevel(), SkyOcclusionMap::kLevelRest);
            ctx.Use(map->FarLevel(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(map->FarLevel(), SkyOcclusionMap::kLevelRest);
            // Cross-frame state, committed in the builder: from here the levels hold this placement.
            map->MarkReduced();
            return [this, renderer, map, point, pointFar, pointRest](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSkyOcclusionReduce);
                Pass_SkyOcclusionReduce(renderer, c, *map, point, pointFar, pointRest);
            };
        });
}

// shadows.sun: the GPU cull, the cascades and their light-space HZB cull.
void SceneRenderer::BuildSunShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Rung 0 / Step 4: GPU cull -> indirect shadow args, before the shadow passes (its output
    // is not consumed yet). Manages its own UAV states (declares none). Placed in the chain so
    // Step 6's ExecuteIndirect can consume it.
    // pass-flow S7a: PrepareCullPass RETURNS this frame's decisions (and the points it declared
    // them under); RecordCull takes them as a parameter. The two `Will*` predicates that existed
    // only to keep a Prepare and a Record from drifting are deleted.
    auto pShadowCull = rg.AddPass2(RenderPass::Main_ShadowCull, { gb.pShoreDepth },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->shadowGpu) { return {}; }
            ShadowGpuData::CullDecisions& dec = graphPass_.shadowCull; // read by the body (too big for its closure)
            dec = frame_->shadowGpu->PrepareCullPass(ctx);
            if (!dec.active) { return {}; }
            // Tessy: the clusters' sway pad takes the wind the views' PerView carry -- the atlas views', the camera's (N5).
            if ((dec.tessyAtlas || dec.tessyGBuffer || dec.tessyView) && frame_->wind)
            {
                const vfx::WindState& w = *frame_->wind;
                const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
            }
            return [this, renderer](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassShadowCull);
                Pass_ShadowCull(renderer, c, graphPass_.shadowCull);
            };
        });

    // Step 24f-2 (decided in DecideFrame): in VSM mode the CSM pass is omitted entirely and
    // downstream passes chain off the cull instead.
    // S15: SDSM omits it for a DIFFERENT reason -- the atlas is still the target, but its four
    // tiles are drawn by Main_SdsmShadow after the G-buffer, from partitions this frame's depth
    // produced. Leaving Main_CSM in would draw the Legacy cascades into the same tiles first, and
    // every texel of it would then be cleared and overwritten.
    if (decisions_.vsmActive || decisions_.sdsmActive)
    {
        gb.pShadow = pShadowCull;
    }
    else
    {
        // pass-flow S7c: the builder decides `indirect` ONCE and both the registration walk and
        // the per-cascade draw workers get that same value. It selects which objects draw at all
        // (GPU-instanced casters go through the cull when GI folding is active), so the two sides
        // disagreeing means a caster transitioning its instance buffer with nothing declared.
        gb.pShadow = rg.AddPass2(RenderPass::Main_CSM, { pShadowCull }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                // The sun under a closed deck casts nothing (FrameDecisions::sunShadowsOff): every
                // pass of the sun's chain registers EMPTY rather than leaving the graph -- the same
                // early-out a frame without cascades takes, so the barrier program keeps its shape.
                if (!frame_->cascadeViews || decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                const bool indirect = IndirectShadowDrawsActive();
                ctx.NextPoint();
                PrepareOpaqueDrawStates(ctx, frame_->cascadeViews->data(),
                                        frame_->cascadeViews->size(), indirect);
                return [this, renderer, atlasPoint, indirect](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCSM);
                    Pass_CSM(renderer, c, *frame_->cascadeViews, atlasPoint, indirect);
                };
            });

        // Occlusion plan S5b: the cascades' light-space two-pass HZB cull, three passes chained
        // off Main_CSM (pass A). Every one of them is empty on a frame the main cull did not test
        // (PrepareCullPass's decision, read here), and gb.pShadow moves to the last one so the
        // local-light passes and the lighting (which samples the atlas) order after pass B.
        //   Main_CsmHzb        the four tile pyramids from the atlas after pass A (atlas readable,
        //                      pyramids UAV -> readable);
        //   Main_ShadowCullPost the deferred casters against them -> pass-B args + list;
        //   Main_CSMPost       ExecuteIndirect of pass B into the same tiles, no clear.
        auto pCsmHzb = rg.AddPass2(RenderPass::Main_CsmHzb, { gb.pShadow },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ShadowGpuData* sg = frame_->shadowGpu;
                if (!sg || !sg->CascadeHzbCullThisFrame() || decisions_.sunShadowsOff) { return {}; }
                render::CascadeHzb& hzb = sg->CascadeHzbRef();
                const auto& DF = ctx.renderer->GetDeferredForFrame();
                if (!hzb.Ready() || DF.shadow == nullptr || DF.shadowSRV.ptr == 0) { return {}; }
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DF.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                {
                    ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                ctx.NextPoint();
                for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                {
                    ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                // Cross-frame state, committed with the decision: after this frame the pyramids
                // hold this frame's tiles, which is what next frame's main cull tests against.
                hzb.MarkBuilt(ctx.renderer->GetTotalFrameNumber());
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCsmHzb);
                    Pass_CsmHzb(renderer, c, point);
                };
            });
        auto pCullPost = rg.AddPass2(RenderPass::Main_ShadowCullPost, { pCsmHzb },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->shadowGpu || decisions_.sunShadowsOff) { return {}; }
                const ShadowGpuData::CullPostDecisions dec = frame_->shadowGpu->PrepareCullPostPass(ctx);
                if (!dec.active) { return {}; }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassShadowCullPost);
                    Pass_ShadowCullPost(renderer, c, dec);
                };
            });
        gb.pShadow = rg.AddPass2(RenderPass::Main_CSMPost, { pCullPost }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->cascadeViews || !frame_->shadowGpu || !frame_->shadowGpu->CascadeHzbCullThisFrame() ||
                    decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE, back from the pyramid build's read
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.NextPoint();
                return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCSMPost);
                    Pass_CSMPost(renderer, c, *frame_->cascadeViews, atlasPoint);
                };
            });
    }
}

// shadows.local: the local lights' cache, spot and point shadows.
void SceneRenderer::BuildLocalShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // No declarations: the per-light command lists are recorded in parallel with
    // no deterministic submit order inside the batch, so each list must register
    // the atlas state itself (first-use in whichever list lands first).
    // pass-flow S6: the VSM skip and the "only the ACTIVE views" clamp were computed here AND
    // recomputed by the body; now the builder decides `n` once and it rides into the record as a
    // capture. The clamp itself still matters for the same reason it always did: the view arrays
    // are fixed-size and their tail entries keep queues from earlier frames, whose object
    // pointers a level switch has already freed — reading past it crashed the stress harness
    // inside the very first SwitchLevel.
    // Local-light plan S7: the views whose cached static depth is missing render it into the cache pool (UE
    // SDCM_StaticPrimitivesOnly), in ONE list before the spot / point lists copy it in. Only on a frame the cull split
    // the static rows (LocalSplitFrame) with indirect shadow draws; any other frame commits no fill, so its misses stay
    // misses and the lists draw every caster themselves. The decision is this builder's, read by the two below.
    const size_t pLocalShadowCache = rg.AddPass2(RenderPass::Main_LocalShadowCache, { gb.pShadow },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            render::LocalShadowCache* cache = frame_->localShadowCache;
            if (!cache) { return {}; }
            const size_t nSpot = frame_->spotShadowViews
                ? std::min(frame_->spotShadowViews->size(), frame_->lightManager->GetShadowedSpotCount()) : 0u;
            const size_t nFace = frame_->pointShadowViews
                ? std::min(frame_->pointShadowViews->size(), frame_->lightManager->GetShadowedPointCount() * 6) : 0u;
            const bool split = !render::VsmActive() && frame_->shadowGpu && frame_->shadowGpu->LocalSplitFrame() &&
                               IndirectShadowDrawsActive() && cache->Pool() && cache->CopyMaterial(renderer);
            size_t misses = 0;
            for (size_t i = 0; i < nSpot; ++i) { misses += (*frame_->spotShadowViews)[i].cacheMode == 2 ? 1u : 0u; }
            for (size_t i = 0; i < nFace; ++i) { misses += (*frame_->pointShadowViews)[i].cacheMode == 2 ? 1u : 0u; }
            cache->CommitFills(split);
            if (!split || misses == 0) { return {}; }
            const std::uint32_t fillPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(cache->Pool(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            ctx.NextPoint();
            const std::uint32_t readPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(cache->Pool(), render::LocalShadowCache::kRestState);
            return [this, renderer, nSpot, nFace, fillPoint, readPoint](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassLocalShadowCache);
                Pass_LocalShadowCache(renderer, c, nSpot, nFace, fillPoint, readPoint);
            };
        });

    // S7: a pass copies cached statics in when the frame split the rows and the copy PSO is there; the pool rests in
    // LocalShadowCache::kRestState (the cache pass hands it back there), declared at the atlas point as a no-op transition.
    const auto localCacheUse = [this, renderer](RenderGraphPassContext& ctx, bool indirect) -> bool
    {
        render::LocalShadowCache* cache = frame_->localShadowCache;
        const bool use = indirect && cache && cache->Pool() && frame_->shadowGpu && frame_->shadowGpu->LocalSplitFrame() &&
                         cache->CopyMaterial(renderer);
        if (use) { ctx.Use(cache->Pool(), render::LocalShadowCache::kRestState); }
        return use;
    };

    gb.pSpotShadow = rg.AddPass2(RenderPass::Main_SpotShadows, { pLocalShadowCache },
        [this, renderer, localCacheUse](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (render::VsmActive()) { return {}; } // the spot atlas is a 1x1 placeholder there
            if (!frame_->spotShadowViews) { return {}; }
            const size_t n = std::min(frame_->spotShadowViews->size(),
                                      frame_->lightManager->GetShadowedSpotCount());
            if (n == 0) { return {}; }
            // One registration of the atlas state covers every per-light list: they all ask for
            // the same state, and only the first light's list actually transitions it.
            const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            const bool indirect = IndirectShadowDrawsActive(); // S7c: one decision for both sides
            ctx.Use(ctx.renderer->GetDeferredForFrame().spotShadow,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const bool cached = localCacheUse(ctx, indirect); // S7
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, frame_->spotShadowViews->data(), n, indirect);
            return [this, renderer, n, atlasPoint, indirect, cached](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSpotShadow);
                Pass_SpotShadows(renderer, c, *frame_->spotShadowViews, n, atlasPoint, indirect, cached);
            };
        });

    // B2b: point cube shadows. Same per-CL atlas-state registration story as spot
    // shadows (parallel per-face lists, no declared states). Runs before Pass_PointLights
    // (which samples the cube atlas in B3).
    gb.pPointShadow = rg.AddPass2(RenderPass::Main_PointShadows, { gb.pSpotShadow },
        [this, renderer, localCacheUse](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (render::VsmActive()) { return {}; } // same skip as the spot pass
            if (!frame_->pointShadowViews) { return {}; }
            const size_t n = std::min(frame_->pointShadowViews->size(),
                                      frame_->lightManager->GetShadowedPointCount() * 6);
            if (n == 0) { return {}; }
            const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
            const bool indirect = IndirectShadowDrawsActive(); // S7c: one decision for both sides
            ctx.Use(ctx.renderer->GetDeferredForFrame().pointShadow,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const bool cached = localCacheUse(ctx, indirect); // S7
            ctx.NextPoint();
            PrepareOpaqueDrawStates(ctx, frame_->pointShadowViews->data(), n, indirect);
            return [this, renderer, n, atlasPoint, indirect, cached](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassPointShadow);
                Pass_PointShadows(renderer, c, *frame_->pointShadowViews, n, atlasPoint, indirect, cached);
            };
        });
}

// gbuffer.base: the G-buffer and its two-pass HZB occlusion.
void SceneRenderer::BuildGBuffer(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // pass-flow S7d: the G-buffer's target states used to be written TWICE — here, and again as
    // the inner graph's driver `declares` — with a comment asking the two lists to stay in step.
    // Now there is ONE list, and the inner driver emits the point this builder declared instead of
    // applying a declaration of its own.
    gb.pGbuf = rg.AddPass2(RenderPass::Main_GBuffer, { gb.pPointShadow },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const std::uint32_t bindPoint = p.usePoint ? *p.usePoint : 0u;
        const auto& DG = p.renderer->GetDeferredForFrame();
        p.Use(DG.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#if WITH_EDITOR
        p.Use(DG.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#endif
        p.Use(DG.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DG.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);

        // Objects transition their own buffers inside Render, on the fan-out worker (GPU-
        // instanced clouds flip the instance buffer back to SRV).
        p.NextPoint();
        // The G-buffer never draws through the indirect shadow path, so its walk registers every
        // visible opaque object.
        if (frame_->mainView) { PrepareOpaqueDrawStates(p, frame_->mainView, 1, /*indirect=*/false); }
        return [this, renderer, bindPoint](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassGBuffer);
            Pass_GBuffer(renderer, c, *frame_->camera, *frame_->mainView, bindPoint);
        };
    });

    // Occlusion plan S5: the camera's two-pass HZB occlusion. The main cull (Main_ShadowCull)
    // deferred every indirect G-buffer candidate LAST frame's pyramid hid; pass A (the indirect
    // half of Main_GBuffer) drew the rest. Now: the pyramid of pass A's depth (Main_HzbA), the
    // deferred candidates retested against it with this frame's matrices (Main_CamCullPost), and
    // pass B into the same G-buffer (Main_GBufferB). Everything that used to chain off
    // Main_GBuffer chains off `pGbufDone` -- pass B when it exists -- so no consumer reads a
    // G-buffer still missing pass B's pixels. Registered only on frames DecideFrame turned the
    // feature on; the registry can still decline in its own builder (CamHzbThisFrame), in which
    // case the three are empty and the frame equals an off frame.
    gb.pHzbA = GraphBuild::kNone;
    gb.pCamCullPost = GraphBuild::kNone;
    gb.pGbufB = GraphBuild::kNone;
    if (decisions_.camHzb)
    {
        gb.pHzbA = rg.AddPass2(RenderPass::Main_HzbA, { gb.pGbuf },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& D = renderer->GetDeferredForFrame();
                if (!frame_->shadowGpu || !frame_->shadowGpu->CamHzbThisFrame()) { return {}; }
                if (!resources_.GetHzbMaterial() || resources_.GetHzbCBSizeBytes() == 0u ||
                    D.depthSRV.ptr == 0 || D.hzb.Get() == nullptr || D.hzbClosest.Get() == nullptr ||
                    D.hzbMips == 0)
                {
                    return {};
                }
                ctx.NextPoint();
                const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                // The shape of Main_Hzb below, minus the gb1 hand-over: that belongs to the FINAL
                // pyramid's pass, which is the one Main_RTTrace depends on.
                ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.NextPoint();
                ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassHzbA);
                    Pass_Hzb(renderer, c, point, /*passA=*/true);
                };
            });
        gb.pCamCullPost = rg.AddPass2(RenderPass::Main_CamCullPost, { gb.pHzbA },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->shadowGpu) { return {}; }
                ShadowGpuData::CamCullPostDecisions dec = frame_->shadowGpu->PrepareCamCullPostPass(ctx);
                if (!dec.active) { return {}; }
                if (dec.tessy && frame_->wind) // Tessy N5: the deferred clusters' sway pad, as pass A padded them
                {
                    const vfx::WindState& w = *frame_->wind;
                    const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                    const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                    for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
                }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassCamCullPost);
                    Pass_CamCullPost(renderer, c, dec);
                };
            });
        gb.pGbufB = rg.AddPass2(RenderPass::Main_GBufferB, { gb.pCamCullPost },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->shadowGpu || !frame_->shadowGpu->CamHzbThisFrame()) { return {}; }
                const std::uint32_t bindPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                // Main_GBuffer's target list, verbatim: pass B draws with the same PSOs into the
                // same targets (Main_HzbA read depth in between).
                const auto& DG = ctx.renderer->GetDeferredForFrame();
                ctx.Use(DG.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#if WITH_EDITOR
                ctx.Use(DG.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#endif
                ctx.Use(DG.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                ctx.Use(DG.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
                return [this, renderer, bindPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassGBufferB);
                    Pass_GBufferB(renderer, c, *frame_->camera, bindPoint);
                };
            });
    }
    gb.pGbufDone = (gb.pGbufB != GraphBuild::kNone) ? gb.pGbufB : gb.pGbuf;
}

// visibility.occlusionQueries: the camera's box queries against the depth.
void SceneRenderer::BuildOcclusionQueries(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Occlusion plan S3a: the camera prepare's box queries, drawn against the G-buffer depth
    // (read-only, no colour) right after the G-buffer -- UE's RenderOcclusion sits after the base
    // pass, before translucency, so glass and water never occlude. The builder declares nothing
    // on frames without a plan (method off, nothing to ask); Main_Hzb lists this pass as a
    // prerequisite so the depth's DEPTH_READ use is ordered before its NON_PIXEL consumers.
    gb.pOcclusion = rg.AddPass2(RenderPass::Main_OcclusionQueries, { gb.pGbufDone },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const vis::OcclusionQueryPlan* plan = frame_->occlusionPlan;
            const auto& D = renderer->GetDeferredForFrame();
            if (!plan || plan->method != vis::OcclusionMethod::Queries || plan->batches.empty() ||
                !frame_->occlusionQueries || D.dsv.ptr == 0)
            {
                return {};
            }
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_READ);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassOcclusionQueries);
                Pass_OcclusionQueries(renderer, c, point);
            };
        });
}

// shadows.vsmPages: the virtual shadow map's page request and page render.
void SceneRenderer::BuildVsmPages(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Rung 2 / Step 19: VSM page-request pass — reads the camera depth (after GBuffer), marks the
    // virtual pages the frame needs. Independent consumer of depth (its output is unused for now),
    // so it doesn't gate lighting. Manages the request-buffer UAV state itself.
    // pass-flow S3c: authored with AddPass2 — one gate decides declarations and record, and the
    // barrier-point indices travel as a by-value capture. The depth read is registered by the
    // builder itself (NOT via the declare list): this pass runs right after the G-buffer, which
    // leaves depth in DEPTH_WRITE, and reading it without the graph transitioning it was GBV
    // id=1358 on all three Deferred[N].Depth.
    auto pVsmPageRequest = rg.AddPass2(RenderPass::Main_VsmPageRequest, { gb.pGbufDone },
        [this, renderer](RenderGraphPassContext& ctx)
            -> std::function<void(RenderGraphPassContext)> {
            // `decisions_.vsmSkipUpdate` is decided before the graph is built and does not change during
            // the frame, so this gate is exact.
            if (!render::VsmActive() || decisions_.vsmSkipUpdate) { return {}; }
            if (!frame_->vsm || !frame_->vsm->IsAllocated()) { return {}; }
            // Async-compute step 8 (D7): NON_PIXEL, not kSrvAll. This pass reads depth from a
            // COMPUTE shader, so the PIXEL bit was never anything but the "one combined state
            // instead of a flip" optimisation — and that bit is illegal on a compute queue, so
            // leaving it set here would hand Main_RTTrace a state it cannot legally take.
            // The hand-over is the producer's job (D7), and this is the producer.
            ctx.Use(ctx.renderer->GetDeferredForFrame().depth.Get(),
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // The pixel's normal and shading model: one turned away from a light asks for no page of it.
            ctx.Use(ctx.renderer->GetDeferredForFrame().gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(ctx.renderer->GetDeferredForFrame().gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // VSM owns the buffers its Record* functions barrier, so it declares them itself.
            // Plan S10c: first, which lights changed view since the pool's pages were made (their pages move along), and
            // which left or came back (their pages park, return, or go).
            frame_->vsm->PlanViewRemap(ctx.renderer->GetTotalFrameNumber());
            frame_->vsm->PlanClipmapPan(frame_->clipmapSquares);
            const VirtualShadowMap::PageRequestPoints pts =
                frame_->vsm->PrepareRequestPass(ctx);
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassVsmPageRequest);
                Pass_VsmPageRequest(renderer, c, pts);
            };
        });
    (void)pVsmPageRequest;

    // Rung 2 / Step 22: render shadow casters into the resident physical pages (depth-only into the
    // VSM pool). Only wired when the VSM path is on, so the default render is untouched. Consumes
    // Step 20's page table + Rung 0's per-view cull; the light passes (Step 21) read the pool.
    // The skip-when-still decision (and the cross-frame stillness counters behind it) is taken in
    // DecideFrame; here it only selects whether the pass exists.
    gb.pVsmPageRender = static_cast<size_t>(-1);
    if (decisions_.vsmActive)
    {
        // No declared pool state: RecordPageRender transitions the pool DEPTH_WRITE itself (the
        // light passes declare it back to SRV). Ordering to the light passes is via their prereq.
        // pass-flow S3: authored with AddPass2 — ONE gate decides both the declarations and the
        // record, and the PageRenderDecisions travel as a by-value lambda capture instead of a
        // class-member bridge Prepare and Record could disagree over.
        gb.pVsmPageRender = rg.AddPass2(RenderPass::Main_VsmPageRender, { pVsmPageRequest },
            [this, renderer](RenderGraphPassContext& ctx)
                -> std::function<void(RenderGraphPassContext)> {
                if (decisions_.vsmSkipUpdate || !frame_->shadowGpu) { return {}; }
                PlanVsmDistantLights(ctx.renderer); // plan S10d: before the decisions that carry its masks
                const VirtualShadowMap::PageRenderDecisions dec =
                    frame_->vsm->PrepareRenderPass(ctx, frame_->shadowGpu, frame_->wind);
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassVsmPageRender);
                    Pass_VsmPageRender(renderer, c, dec);
                };
            });
    }
}

// shadows.sdsm: the sun's SDSM chain after the G-buffer.
void SceneRenderer::BuildSdsmShadows(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // ---- S15 (SDSM): analyze -> cull -> shadow, all AFTER the G-buffer -------------------------
    // This is the mode's defining structural change. Legacy renders the sun's cascades at the head
    // of the frame because their fit is CPU-side and depends on nothing this frame draws; SDSM
    // fits its partitions to THIS frame's depth buffer, so the whole directional chain moves here.
    // The cost of that is the same one VSM already pays -- the shadow work no longer overlaps the
    // G-buffer -- which is why the acceptance criterion is GPU.Frame, not the pass.
    //
    // `frame_->sdsm` is the single gate (Scene::UpdateSdsmFrameParams): mode is Sdsm AND the
    // resources built AND the atlas exists. A null there leaves all three passes unregistered, so
    // a failure degrades to Legacy's own chain rather than to an empty atlas.
    gb.pSdsmAnalyze = GraphBuild::kNone;
    gb.pSdsmCull = GraphBuild::kNone;
    gb.pSdsmShadow = GraphBuild::kNone;
    if (decisions_.sdsmActive)
    {
        gb.pSdsmAnalyze = rg.AddPass2(RenderPass::Main_SdsmAnalyze, { gb.pGbufDone },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                // The sun under a closed deck (FrameDecisions::sunShadowsOff): the whole SDSM chain
                // registers empty. The camera depth's hand-over to compute readers this pass would
                // have made is Main_Hzb's too (as in Legacy, which has no analyze).
                if (!frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                const SdsmShadows::AnalyzeDecisions dec = frame_->sdsm->PrepareAnalyzePass(ctx);
                if (!dec.active) { return {}; }
                return [this, renderer, dec](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSdsmAnalyze);
                    Pass_SdsmAnalyze(renderer, c, dec);
                };
            });

        gb.pSdsmCull = rg.AddPass2(RenderPass::Main_SdsmCull, { gb.pSdsmAnalyze },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->sdsm || !frame_->shadowGpu || decisions_.sunShadowsOff) { return {}; }
                ShadowGpuData::DirectionalCullDecisions& dec = graphPass_.sdsmCull; // read by the body
                dec = frame_->shadowGpu->PrepareDirectionalCullPass(ctx, frame_->sdsm->FrustumSrv(),
                                                                    frame_->sdsm->FrameParams().partitions,
                                                                    frame_->sdsm->CullCbAddress(),
                                                                    decisions_.sdsmHzb);
                if (!dec.active) { return {}; }
                if (dec.tessySun && frame_->wind) // tessy.sdsm: the clusters' sway pad, as the main cull's
                {
                    const vfx::WindState& w = *frame_->wind;
                    const float w0[4] = { w.time, w.prevTime, w.windDirXZ.x, w.windDirXZ.y };
                    const float w1[4] = { w.swayAmplitude, w.swayFrequency, w.gustMul, w.prevGustMul };
                    for (int i = 0; i < 4; ++i) { dec.tessyWind0[i] = w0[i]; dec.tessyWind1[i] = w1[i]; }
                }
                if (dec.tessySun) // tessy.clusterCull: the partitions' matrices and the viewport they are drawn into
                {
                    dec.partitionSrv = frame_->sdsm->PartitionSrv();
                    dec.tileTexels = renderer->ShadowTileContentTexels();
                }
                return [this, renderer](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassShadowCull);
                    Pass_SdsmCull(renderer, c, graphPass_.sdsmCull);
                };
            });

        gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_SdsmShadow, { gb.pSdsmCull }, /*mtDeps=*/{},
            { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!frame_->sdsm || !frame_->shadowGpu || !frame_->shadowGpu->SdsmDrawReady() || decisions_.sunShadowsOff) { return {}; }
                ctx.UseDeclared(); // the CSM atlas -> DEPTH_WRITE
                const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.NextPoint();
                return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSdsmShadow);
                    Pass_SdsmShadow(renderer, c, atlasPoint, /*passB=*/false);
                };
            });

        // Occlusion S5b for SDSM -- the same three passes the Legacy chain has, and the same enum
        // values: they build the same pyramids from the same atlas and draw into the same tiles.
        // Only the MATRICES differ, and those the analyze wrote into a GPU constant block, so not
        // one of the three shaders knows which mode it is serving.
        if (decisions_.sdsmHzb)
        {
            auto pSdsmHzb = rg.AddPass2(RenderPass::Main_CsmHzb, { gb.pSdsmShadow },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    ShadowGpuData* sg = frame_->shadowGpu;
                    if (!sg || !sg->CascadeHzbCullThisFrame() || decisions_.sunShadowsOff) { return {}; }
                    render::CascadeHzb& hzb = sg->CascadeHzbRef();
                    const auto& DF = ctx.renderer->GetDeferredForFrame();
                    if (!hzb.Ready() || DF.shadow == nullptr || DF.shadowSRV.ptr == 0) { return {}; }
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.Use(DF.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                    {
                        ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    ctx.NextPoint();
                    for (unsigned c = 0; c < render::CascadeHzb::kCascades; ++c)
                    {
                        ctx.Use(hzb.Pyramid(c), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    hzb.MarkBuilt(ctx.renderer->GetTotalFrameNumber());
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassCsmHzb);
                        Pass_CsmHzb(renderer, c, point);
                    };
                });
            auto pSdsmCullPost = rg.AddPass2(RenderPass::Main_ShadowCullPost, { pSdsmHzb },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->shadowGpu || !frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                    const ShadowGpuData::CullPostDecisions dec =
                        frame_->shadowGpu->PrepareSdsmCullPostPass(ctx, frame_->sdsm->CullCbAddress());
                    if (!dec.active) { return {}; }
                    return [this, renderer, dec](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassShadowCullPost);
                        Pass_SdsmCullPost(renderer, c, dec);
                    };
                });
            gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_CSMPost, { pSdsmCullPost }, /*mtDeps=*/{},
                { { D.shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE } },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->sdsm || !frame_->shadowGpu || !frame_->shadowGpu->CascadeHzbCullThisFrame() ||
                        decisions_.sunShadowsOff) { return {}; }
                    ctx.UseDeclared(); // the atlas -> DEPTH_WRITE, back from the pyramid build's read
                    const std::uint32_t atlasPoint = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.NextPoint();
                    return [this, renderer, atlasPoint](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassCSMPost);
                        Pass_SdsmShadow(renderer, c, atlasPoint, /*passB=*/true);
                    };
                });
        }
        // S16: the finished depth tiles -> EVSM4 moments. AFTER pass B, because it converts the
        // FINISHED tile: converting before it would bake the main cull's bad occlusion guesses in.
        if (decisions_.sdsmEvsm)
        {
            gb.pSdsmShadow = rg.AddPass2(RenderPass::Main_SdsmMoments, { gb.pSdsmShadow },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    if (!frame_->sdsm || decisions_.sunShadowsOff) { return {}; }
                    const SdsmShadows::MomentsDecisions dec = frame_->sdsm->PrepareMomentsPass(ctx);
                    if (!dec.active) { return {}; }
                    return [this, renderer, dec](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassSdsmMoments);
                        Pass_SdsmMoments(renderer, c, dec);
                    };
                });
        }
        // The sun's consumers order after the LAST pass that writes the atlas, not after the (now
        // stale) Main_CSM slot.
        gb.pShadow = gb.pSdsmShadow;
    }
}

// visibility.hzb: the depth pyramid.
void SceneRenderer::BuildHzb(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // P6C: the depth pyramid. Ordered after the G-buffer (it reduces the depth buffer) and before
    // anything that would consume it -- GTAO's horizon search (step 5) and SSR's HiZ march (step 6).
    gb.pHzb = rg.AddPass2(RenderPass::Main_Hzb, { gb.pGbufDone, gb.pOcclusion },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& D = renderer->GetDeferredForFrame();
            if (!resources_.GetHzbMaterial() || resources_.GetHzbCBSizeBytes() == 0u ||
                D.depthSRV.ptr == 0 || D.hzb.Get() == nullptr || D.hzbClosest.Get() == nullptr ||
                D.hzbMips == 0)
            {
                return {};
            }
            // Occlusion plan S5: the stamp next frame's DecideFrame reads to trust this pyramid
            // as "last frame's" -- cross-frame state, committed in the (serial) builder.
            camHzbBuilt_[renderer->GetCurrentFrameIndex()] = CamHzbBuilt{
                renderer->GetTotalFrameNumber(), renderer->GetRenderWidth(), renderer->GetRenderHeight(),
                frame_->camera ? frame_->camera->GetHistoryRevision() : 0ull };
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            // Async-compute step 8 (D7): NON_PIXEL for the same reason as Main_VsmPageRequest —
            // the pyramid build is a compute shader, and the PIXEL bit would make the state
            // illegal for Main_RTTrace to take on the compute queue.
            ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // D7 HAND-OVER, and the only declaration in this pass for a resource it does not use.
            //
            // `Main_RTTrace` runs on the compute queue and reads gb1, but the G-buffer leaves gb1 in
            // RENDER_TARGET — a DIRECT-queue-only state. A consumer normally acquires for itself,
            // and that is exactly what breaks here: the acquire's BEFORE state would be
            // RENDER_TARGET on a compute list. So the graphics side has to hand it over, in a pass
            // RTTrace explicitly depends on — this one. It costs one transition and rides the point
            // this pass already emits, so no body changed.
            //
            // Before the move RTTrace declared kSrvAll and acquired gb1 itself, which worked only
            // because it happened to be scheduled after the G-buffer's other consumers. That was
            // incidental ordering, not a dependency; the async move turned it into a hard error and
            // this declaration plus RTTrace's new prereq on this pass is the fix.
            ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // The whole chain in ONE state for the whole build; the mips are separated by UAV
            // barriers, not transitions. See the shader header for why.
            ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // The closest chain is declared UNCONDITIONALLY, even on frames the shader does not
            // write it. Its descriptors sit in the same VOLATILE table either way, and a barrier
            // set that changes with a UI setting is exactly the kind of thing that compiles fine
            // and then breaks the one configuration nobody screenshots.
            ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // ...and back to their resting state, which is what GTAO, SSR and the inspector read.
            ctx.NextPoint();
            ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(D.hzbClosest.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassHzb);
                Pass_Hzb(renderer, c, point);
            };
        });
}

// visibility.hzbTest: the camera's boxes against the pyramid.
void SceneRenderer::BuildVisTest(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Occlusion plan S3b: the camera prepare's boxes tested against the pyramid just built --
    // UE's FHZBOcclusionTester::Submit runs right after its HZB build, for the same reason. Two
    // points: the dispatch (pyramid readable, results UAV) and the readback copy (results
    // COPY_SOURCE, which is where the frame leaves them). Nothing downstream depends on this
    // pass; its output is read by the CPU `vis.queryLatency` frames later. The gate repeats the
    // pyramid's own: a plan with the Hzb method on a frame with no pyramid must not run a test
    // against whatever the texture holds.
    gb.pVisTest = rg.AddPass2(RenderPass::Main_VisTest, { gb.pHzb },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const vis::OcclusionQueryPlan* plan = frame_->occlusionPlan;
            vis::HzbOcclusionTester* tester = frame_->hzbTester;
            const auto& D = renderer->GetDeferredForFrame();
            const bool hzbBuilt = resources_.GetHzbMaterial() && resources_.GetHzbCBSizeBytes() != 0u &&
                                  D.depthSRV.ptr != 0 && D.hzb.Get() != nullptr && D.hzbClosest.Get() != nullptr &&
                                  D.hzbMips != 0;
            if (!plan || plan->method != vis::OcclusionMethod::Hzb || plan->boxes.empty() ||
                !tester || !tester->Ready() || !hzbBuilt || D.hzbSRV.ptr == 0)
            {
                return {};
            }
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(tester->ResultsBuffer(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            ctx.Use(tester->ResultsBuffer(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassVisTest);
                Pass_VisTest(renderer, c, point);
            };
        });
}

// ao.gtao: ground-truth ambient occlusion.
void SceneRenderer::BuildGtao(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // P6B: AO reads the G-buffer normal and depth and writes its own half-res target, so it only
    // has to order after the G-buffer. Lighting and compose consume it, so they order after this.
    // Skipped entirely when disabled -- an unregistered pass costs nothing, whereas a registered
    // one still pays its barriers.
    // AddPass2: the builder makes the decision ONCE and declares from it, so a disabled frame
    // declares nothing and the body is empty -- no separate Prepare to keep in sync, which is the
    // whole point of the form.
    // P6C: the horizon search reads the pyramid, so GTAO orders after the build.
    //
    // ASYNC COMPUTE: TRIED AND REJECTED (2026-09-14), and the numbers are the reason to leave it
    // here. Every stage is a compute dispatch and the move is cheap to express -- one D7 hand-over
    // (`gbVelocity`, in Main_Hzb) on a pass that runs anyway, the shape that made CloudShadow pay.
    // It scheduled exactly as intended: the compute queue waited on Main_Hzb and ran alongside
    // Main_VsmPageRender + Main_VolumetricFog. Measured on the owner's camera, 3 interleaved runs
    // per arm, GPU.Frame 4.097 -> 4.100 ms -- a WASH. The per-pass rows say why: Pass_Gtao itself
    // went 0.090 -> 0.169 ms and VsmPageRender 1.33 -> 1.64 ms. The overlap is real; the silicon it
    // would need is not. The window this pass can hide in is owned by VsmPageRender, which already
    // saturates the SMs, so the second queue interleaves the two instead of filling a gap.
    // Don't retry until that window contains something that LEAVES the GPU idle.
    gb.pGtao = rg.AddPass2(RenderPass::Main_Gtao, { gb.pGbufDone, gb.pHzb },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const GtaoSettings& s = frame_->settings.gtao;
            const auto& D = renderer->GetDeferredForFrame();
            const auto& P = renderer->GetDeferredForPrevFrame();
            // Every material and every handle the chain needs, checked HERE rather than in the
            // body: a body that early-outs after the declarations have been made loses the pass's
            // barriers silently. Deciding once is the whole reason this is an AddPass2.
            const bool ready = s.enabled && resources_.GetGtaoMaterial() &&
                resources_.GetGtaoFilterMaterial() && resources_.GetGtaoTemporalMaterial() &&
                resources_.GetGtaoUpsampleMaterial() && resources_.GetGtaoCBSizeBytes() != 0u &&
                resources_.GetGtaoFilterCBSizeBytes() != 0u &&
                resources_.GetGtaoTemporalCBSizeBytes() != 0u &&
                resources_.GetGtaoUpsampleCBSizeBytes() != 0u &&
                D.depthSRV.ptr != 0 && D.gbSRV[1].ptr != 0 && D.gbSRV[3].ptr != 0 &&
                D.gtaoUAV.ptr != 0 && D.gtaoFilteredUAV.ptr != 0 &&
                D.gtaoHistoryUAV.ptr != 0 && D.gtaoUpsampledUAV.ptr != 0 &&
                P.gtaoHistorySRV.ptr != 0;
            if (!ready)
            {
                // Nothing declared, nothing recorded — and the history counter resets, so the
                // temporal stage re-seeds instead of reading a frame that was never written.
                gtaoHistoryFrames_ = 0u;
                return {};
            }

            constexpr D3D12_RESOURCE_STATES kAoRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            GtaoChain chain{};
            chain.denoise = s.denoise;
            chain.temporal = s.temporal;
            chain.frameIndex = gtaoFrameCounter_++;

            // Cross-frame state is committed HERE, in the serial Prepare, not in the body.
            const uint32_t aoW = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
            const uint32_t aoH = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);
            if (aoW != gtaoHistoryWidth_ || aoH != gtaoHistoryHeight_)
            {
                gtaoHistoryWidth_ = aoW;
                gtaoHistoryHeight_ = aoH;
                gtaoHistoryFrames_ = 0u; // the whole Deferred set was recreated: no valid history
            }
            chain.historyValid = chain.temporal && gtaoHistoryFrames_ > 0u;
            gtaoHistoryFrames_ = chain.temporal ? std::min(gtaoHistoryFrames_ + 1u, 4u) : 0u;

            // --- declarations, from the same decision ---
            // The chain's own targets are declared NON_PIXEL only: every reader of them is a
            // compute shader, here and in the consumers P6B item 7 will add. Declaring kSrvAll
            // instead would leave them one state away from their canonical at frame end for no
            // reader's benefit — which --canonical-check duly reported. The G-buffer inputs keep
            // kSrvAll because the later forward passes really do sample them from a pixel shader.
            ctx.NextPoint();
            chain.pointRaw = ctx.usePoint ? *ctx.usePoint : 0u;
            // Async-compute step 8 (D7): NON_PIXEL, not kSrvAll — a deliberate reversal of the
            // note above, and it costs one flip.
            //
            // GTAO reads both from a compute shader; kSrvAll was here only so the later FORWARD
            // passes would not have to raise them again. But `Main_RTTrace` now runs on the compute
            // queue and reads the same two, and GTAO shares its dependencies (both hang off
            // pGbuf/pHzb) — so whichever of the two the topological order happens to put first,
            // this pass must not leave them in a state the other cannot legally take. Declaring
            // NON_PIXEL here makes the result INDEPENDENT of that order, which is worth more than
            // the flip it costs: the alternative is a correctness property that holds by accident.
            //
            // Ordering GTAO after RTTrace instead would be worse — it would make the graphics queue
            // wait on the async pass, which is precisely the overlap this move exists to create.
            ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // The pyramid rests in this state, so this normally compiles to no barrier -- declaring
            // it is what makes that a fact the compile knows rather than an assumption.
            ctx.Use(D.hzb.Get(), kAoRead);
            ctx.Use(D.gtao.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            // Each stage reads what the previous one wrote, so every stage boundary is a
            // UAV -> SRV flip on one target and a fresh UAV on the next. The source chain below
            // has to match the record body's exactly; both read it off `chain`.
            if (chain.denoise)
            {
                ctx.NextPoint();
                chain.pointDenoise = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.gtao.Get(), kAoRead);
                ctx.Use(D.gtaoFiltered.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (chain.temporal)
            {
                ctx.NextPoint();
                chain.pointTemporal = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(chain.denoise ? D.gtaoFiltered.Get() : D.gtao.Get(), kAoRead);
                // The previous frame's accumulation. It rests shader-readable (the upsample read
                // it last frame), so this usually compiles to no barrier at all — but declaring it
                // is what makes that a fact the compile knows rather than an assumption.
                ctx.Use(P.gtaoHistory.Get(), kAoRead);
                ctx.Use(D.gbVelocity.Get(), kSrvAll);
                ctx.Use(D.gtaoHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            ctx.NextPoint();
            chain.pointUpsample = ctx.usePoint ? *ctx.usePoint : 0u;
            ID3D12Resource* const upsampleSrc = chain.temporal ? D.gtaoHistory.Get()
                : (chain.denoise ? D.gtaoFiltered.Get() : D.gtao.Get());
            ctx.Use(upsampleSrc, kAoRead);
            ctx.Use(D.gtaoUpsampled.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            // ...and back to its resting state. Every other target in this chain ends the frame
            // shader-readable because the next stage reads it; the last one has no next stage, so
            // it says so explicitly instead of resting as a UAV.
            ctx.NextPoint();
            chain.pointRestore = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(D.gtaoUpsampled.Get(), kAoRead);

            return [this, renderer, chain](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassGtao);
                Pass_Gtao(renderer, c, *frame_->camera, chain);
            };
        });
}

// reflections.rtTrace: the RT reflection's gather (async).
void SceneRenderer::BuildRtReflectionTrace(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Gather-then-shade split (async-compute prep): the RT reflection's GATHER phase, added HERE
    // -- before the shadow/lighting passes -- because its inputs (TLAS, depth, gb1, the sky
    // cubes, the CPU-filled spot/point light buffers) are complete once the G-buffer and
    // Pass_BuildAS are done. On the direct queue this only moves the cost earlier in the frame;
    // when the async plan lands, THIS pass moves to the compute queue and overlaps
    // VsmPageRender + lighting. Two landmines for that move, both deliberate today:
    //   - the TLAS/bindless reads BYPASS the barrier compile (AS buffers are undeclared), so the
    //     cross-queue edge to Pass_BuildAS must become an EXPLICIT fence -- undeclared reads
    //     generate no edge;
    //   - depth/gb1 are declared kSrvAll here (their resting state at this point, no barrier);
    //     kSrvAll contains PIXEL_SHADER_RESOURCE, which is ILLEGAL on a compute queue, so the
    //     move must re-declare them NON_PIXEL_SHADER_RESOURCE.
    if (decisions_.rtReflect && gb.pBuildAS != static_cast<size_t>(-1))
    {
        const auto& DT = gb.D;
        // ASYNC COMPUTE (step 8) — the plan's first real user of the second queue.
        //
        // Both landmines above are now handled, not merely noted:
        //   - the cross-queue edge to Pass_BuildAS comes from the explicit mtDep `{ gb.pBuildAS }`.
        //     The AS buffers are undeclared, so no resource-derived edge exists; the graph turns a
        //     graph DEPENDENCY into the fence instead (step 6), which is exactly why that mtDep is
        //     load-bearing and must not be "cleaned up" as redundant with the prereq.
        //   - depth and gb1 are declared NON_PIXEL here, and the producers (Main_VsmPageRequest,
        //     Main_Hzb) hand them over in that state (D7). kSrvAll would be illegal on this queue
        //     and the compile refuses it by name.
        // The prereq on `pHzb` is NEW and load-bearing: it is the pass that hands depth and gb1
        // over in a compute-legal state (D7). Before the move this pass acquired them itself and
        // relied on being scheduled after the G-buffer's other readers — incidental ordering that
        // the compile now rejects by name rather than tolerating.
        gb.pRtTrace = rg.AddPass2(RenderPass::Main_RTTrace, RenderQueue::AsyncCompute,
            { gb.pGbufDone, gb.pBuildAS, gb.pHzb }, { gb.pBuildAS },
            { { DT.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { DT.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { DT.rtPayload.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { DT.rtPayloadUv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { DT.rtPayloadSky.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& DP = renderer->GetDeferredForFrame();
                if (!resources_.GetRtTraceMaterial() || DP.rtPayloadUAV.ptr == 0 ||
                    DP.rtPayloadUvUAV.ptr == 0 || DP.rtPayloadSkyUAV.ptr == 0)
                {
                    return {};
                }
                ctx.UseDeclared();
                if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTTrace);
                    Pass_RTTrace(renderer, c, *frame_->camera, point);
                };
            });
    }
}

// skyVis.trace: the RT sky visibility, or its fallback.
void SceneRenderer::BuildSkyVisibility(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // Interior lighting plan S: the RT sky visibility (UE DFAO's bent normal, traced on the TLAS at
    // half resolution; a second dispatch filters each frame's rays in space and accumulates them). On the DIRECT queue: lighting
    // waits on it, and its cost is measured before it is moved anywhere. The mtDep on Pass_BuildAS is
    // load-bearing as for RTTrace: the TLAS and the bindless table are undeclared reads, and the body
    // decides from FrameReady, which the BuildAS recording sets.
    if (!decisions_.skyVis || gb.pBuildAS == static_cast<size_t>(-1))
    {
        skyVisHistoryFrames_ = 0u; // off this frame: whatever the history holds is stale when it returns
        // ...and WITHOUT the trace, its fallback (skyVis.fallback): the same bent normal into the same target, marched
        // through the world seen from above (SkyOcclusionMap). The RT frame never comes here, so it does not move.
        if (!decisions_.skyVis && frame_->skyOcclusion)
        {
            gb.pSkyVis = rg.AddPass2(RenderPass::Main_SkyVisFallback, { gb.pGbufDone, gb.pSkyOcclusion },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    const auto& D = renderer->GetDeferredForFrame();
                    SkyOcclusionMap* map = frame_->skyOcclusion;
                    if (!map || !map->Valid() || !map->TraceMaterial() || D.skyVisUAV.ptr == 0 ||
                        D.skyVisSRV.ptr == 0 || D.gbSRV[1].ptr == 0 || D.depthSRV.ptr == 0)
                    {
                        return {};
                    }
                    decisions_.skyVisFallback = true;
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    // NON_PIXEL for depth/gb1, as GTAO and the RT trace leave them (D7).
                    ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    ctx.Use(map->NearLevel(), SkyOcclusionMap::kLevelRest);
                    ctx.Use(map->FarLevel(), SkyOcclusionMap::kLevelRest);
                    ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    ctx.NextPoint();
                    const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    return [this, renderer, map, point, pointRest](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassSkyVisFallback);
                        Pass_SkyVisFallback(renderer, c, *frame_->camera, *map, point, pointRest);
                    };
                });
        }
    }
    else
    {
        gb.pSkyVis = rg.AddPass2(RenderPass::Main_SkyVis, { gb.pGbufDone, gb.pBuildAS, gb.pHzb }, { gb.pBuildAS }, {},
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& D = renderer->GetDeferredForFrame();
                const auto& P = renderer->GetDeferredForPrevFrame();
                if (!resources_.GetSkyVisMaterial() || !resources_.GetSkyVisAccumulateMaterial() ||
                    !resources_.GetSkyVisFilterHistoryMaterial() || D.skyVisUAV.ptr == 0 ||
                    D.skyVisSRV.ptr == 0 || D.skyVisAccumUAV.ptr == 0 || D.skyVisAccumSRV.ptr == 0 ||
                    D.skyVisRawUAV.ptr == 0 || D.skyVisRawSRV.ptr == 0 ||
                    P.skyVisAccumSRV.ptr == 0 || D.skyVisCountUAV.ptr == 0 || P.skyVisCountSRV.ptr == 0 ||
                    D.gbSRV[1].ptr == 0 || D.gbSRV[3].ptr == 0 || D.depthSRV.ptr == 0)
                {
                    skyVisHistoryFrames_ = 0u;
                    return {};
                }
                decisions_.skyVisTraced = true;
                SkyVisChain chain{};
                chain.frameIndex = skyVisFrameCounter_++;
                // Cross-frame state, committed here in the serial Prepare (GTAO's rule).
                const uint32_t w = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
                const uint32_t h = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);
                if (w != skyVisHistoryWidth_ || h != skyVisHistoryHeight_)
                {
                    skyVisHistoryWidth_ = w;
                    skyVisHistoryHeight_ = h;
                    skyVisHistoryFrames_ = 0u; // the Deferred sets were recreated
                }
                chain.historyValid = skyVisHistoryFrames_ > 0u;
                skyVisHistoryFrames_ = std::min(skyVisHistoryFrames_ + 1u, 4u);

                ctx.NextPoint();
                chain.point = ctx.usePoint ? *ctx.usePoint : 0u;
                // NON_PIXEL for depth/gb1, as GTAO and RTTrace leave them (D7); the velocity as GTAO reads it.
                ctx.Use(D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.gbVelocity.Get(), kSrvAll);
                ctx.Use(P.skyVisAccum.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // last frame's, at rest
                ctx.Use(P.skyVisCount.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // the counts likewise
                // The trace writes this frame's rays; the accumulate dispatch writes the accumulation, its counts and
                // the target lighting and compose read.
                ctx.Use(D.skyVisRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVisAccum.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVisCount.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                // Between the two: this frame's rays become readable (the gather reads its neighbours')...
                ctx.NextPoint();
                chain.pointFilter = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVisRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // ...after the accumulate dispatch the accumulation (next frame's history) and its counts rest, and the
                // A/B's filter-after-the-history reads the accumulation from here (`skyVis.filterFirst:0`)...
                ctx.NextPoint();
                chain.pointAccum = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVisAccum.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(D.skyVisCount.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // ...and the target goes back to its resting state for lighting and compose.
                ctx.NextPoint();
                chain.pointRestore = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, chain](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassSkyVis);
                    Pass_SkyVis(renderer, c, *frame_->camera, chain);
                };
            });
    }
}

// sky.view: the sky view LUT and the aerial volume.
void SceneRenderer::BuildSkyView(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // THE SKY VIEW, THE AERIAL VOLUME AND THE CLOUDS' VIEW TRACE COME FIRST, ahead of the fog and the
    // lights. None of them reads anything the lighting writes -- the sky's LUTs, the camera, the depth
    // -- and they used to be registered after the point lights only by position (the SkyView LUT took
    // `pPointLights` as its "after"). That position is what kept the cloud trace off the async compute
    // queue: its prereq chain (aerial <- sky view <- point lights) would have started it after all the
    // lighting, with nothing left to hide behind. Here, the trace (compute queue) starts as soon as the
    // aerial volume is written and runs beside the fog, the lights, the sky and the reflections, until
    // compose waits for it (VolumetricCloud::BuildTrace has the measured result: -0.15..-0.20 ms).
    const auto& skySettings = frame_->settings.skyAtmosphere;
    gb.skyView = MakeSkyView(skySettings, frame_->camera->GetPosition().y, preExposure_,
                               frame_->skyLight ? frame_->skyLight->GetSunHalfApexRadians() : 0.0f, frame_->skyLight,
                               frame_->skyMoon, frame_->nightSky);
    const auto pSkyView = skyAtmosphere_.BuildView(renderer, rg, skySettings, gb.skyView, gb.pGbufDone, gb.pSkyLuts);
    gb.skyView.SkyPlanet[3] = pSkyView != gb.pGbufDone ? 1.0f : 0.0f;
    // THE AIR UNDER AN OVERCAST DECK is in its shadow (CloudAirSunScale). The aerial perspective
    // between the camera and everything it hazes -- the ground, the water, the deck's own underside --
    // is lit by what comes through the deck, not by the sun: without this a closed deck kept a bright
    // blue horizon band, where a real overcast's horizon is a third of its zenith (the CIE overcast sky).
    SkyViewFrameData aerialView = gb.skyView;
    {
        const float scale = CloudAirSunScale(frame_->dirLight ? frame_->dirLight->GetCloudVisibility() : 1.0f);
        // Both lights: the deck shades the air from the moon as from the sun.
        for (int c = 0; c < 3; ++c) { aerialView.SkyIlluminance[c] *= scale; aerialView.SkyLight1Illuminance[c] *= scale; }
    }
    gb.pAerial = skyAtmosphere_.BuildAerial(renderer, rg, skySettings, aerialView,
        *frame_->camera, skySettings.aerialStartDepthMetres, pSkyView);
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

// fog.volume: the froxel volume.
void SceneRenderer::BuildVolumetricFog(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Volumetric fog (plan part A): the froxel volume, after the shadows it samples (the CSM
    // atlas or the VSM pool + table -- the mtDep on pShadow and the prereq on the page render
    // order it) and before compose reads it. Registered only on frames DecideFrame said so;
    // the shadow source is declared here the way Main_Lighting declares its own.
    gb.pFog = GraphBuild::kNone;
    if (decisions_.volumetricFog)
    {
        const bool vsmShadows = decisions_.vsmActive && gb.pVsmPageRender != GraphBuild::kNone;
        auto fogBuilder = [this, renderer, vsmShadows](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DF = renderer->GetDeferredForFrame();
            const auto& PF = renderer->GetDeferredForPrevFrame();
            // The MAJOR revision: a sun moving a little each frame rebuilds the distant light each frame,
            // and the history must survive that (SkyAtmosphere::DistantMajorRevision).
            const unsigned distantRevision = skyAtmosphere_.DistantActive() ? skyAtmosphere_.DistantMajorRevision() : 0u;
            if (fogDistantRevision_ != distantRevision) decisions_.fogHistoryValid = false;
            fogDistantRevision_ = distantRevision;
            if (skyAtmosphere_.DistantActive()) ctx.Use(skyAtmosphere_.DistantResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // Plan C3: the cloud shadow map, multiplied into the sun in the air (its rest; named).
            if (volumetricCloud_.ShadowBuilt()) ctx.Use(volumetricCloud_.ShadowResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            FogPoints pts{};
            pts.scatter = ctx.usePoint ? *ctx.usePoint : 0u;
            if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (vsmShadows && frame_->vsm && frame_->vsm->IsAllocated())
            {
                ctx.Use(frame_->vsm->PagePool(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(frame_->vsm->PageTable(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            else
            {
                ctx.Use(DF.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            ctx.Use(DF.fogScatter.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(PF.fogScatter.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); // the history (its rest)
            if (decisions_.fogLocalLights && !vsmShadows)
            {
                // A4: the Legacy local atlases, the state Main_SpotLights / Main_PointLights declare.
                if (DF.spotShadow) { ctx.Use(DF.spotShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
                if (DF.pointShadow) { ctx.Use(DF.pointShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
                // Plan S7, the direct read: the shadow cache pool (t14), at its rest.
                if (ID3D12Resource* pool = LocalShadowPoolResource()) { ctx.Use(pool, render::LocalShadowCache::kRestState); }
            }
            if (decisions_.fogConservativeDepth || decisions_.fogDepthConstraint)
            {
                // A3: this frame's furthest pyramid (and the depth constraint's mip 0), already at rest; declared so
                // the reads are named. The conservative depth's history test reads last frame's too.
                ctx.Use(DF.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (decisions_.fogConservativeDepth) { ctx.Use(PF.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
            }
            ctx.NextPoint();
            pts.integrate = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(DF.fogScatter.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ctx.Use(DF.fogIntegrated.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            pts.restore = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(DF.fogIntegrated.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassVolumetricFog);
                Pass_VolumetricFog(renderer, c, *frame_->camera, pts);
            };
        };
        // The VSM edge exists only in VSM mode: a run-time list, not a conditional braced one (a
        // temporary initializer_list's array dies with the full expression).
        RenderGraph<kMainRenderGraphPassCount>::DependencyList fogPrereqs;
        fogPrereqs.push_back(gb.pGbufDone);
        if (vsmShadows) { fogPrereqs.push_back(gb.pVsmPageRender); }
        // S15: same reason as lighting -- the fog's scatter samples the sun's shadow map, and in
        // SDSM that map is not finished until after the G-buffer.
        if (gb.pSdsmShadow != GraphBuild::kNone) { fogPrereqs.push_back(gb.pSdsmShadow); }
        // A3: the conservative depth (and the depth constraint) reads this frame's FINAL furthest pyramid.
        if ((decisions_.fogConservativeDepth || decisions_.fogDepthConstraint) && gb.pHzb != GraphBuild::kNone)
        {
            fogPrereqs.push_back(gb.pHzb);
        }
        // C3: the cloud shadow map, on the frames it was built.
        if (gb.pCloudShadow != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(fogPrereqs, gb.pCloudShadow); }
        // A4: the local lights' shadows -- the point cube pass is a prereq (as Main_PointLights
        // takes it), the spot atlas an mtDep (as Main_SpotLights takes it).
        if (decisions_.fogLocalLights && gb.pPointShadow != GraphBuild::kNone)
        {
            RenderGraph<kMainRenderGraphPassCount>::PushDependency(fogPrereqs, gb.pPointShadow);
        }
        // The air's sky visibility traces the TLAS, an undeclared read like Main_SkyVis's: the prereq orders it, the
        // mtDep makes the cross-queue edge to the async build an explicit fence (the body checks the TLAS is there).
        const bool fogTracesSky = decisions_.fogSkyVis && gb.pBuildAS != static_cast<size_t>(-1);
        if (fogTracesSky) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(fogPrereqs, gb.pBuildAS); }
        // A run-time list too: the AS edge only when the air traces the sky. It was `fogTracesSky ? pBuildAS : -1` in a
        // braced list, and the -1 is past the graph -- Release dropped it silently, Debug asserted on every frame with
        // the RT sky visibility off (2026-11-09, the owner's settings: skyVis and GI off).
        RenderGraph<kMainRenderGraphPassCount>::DependencyList fogMtDeps;
        if (gb.pShadow != GraphBuild::kNone) { fogMtDeps.push_back(gb.pShadow); }
        if (gb.pSpotShadow != GraphBuild::kNone) { fogMtDeps.push_back(gb.pSpotShadow); }
        if (fogTracesSky) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(fogMtDeps, gb.pBuildAS); }
        gb.pFog = rg.AddPass2(RenderPass::Main_VolumetricFog, fogPrereqs, fogMtDeps, {}, fogBuilder);
    }
}

// lighting.lights: the directional, spot and point lighting.
void SceneRenderer::BuildLights(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // pass-flow S5: ONE builder shared by both variants below (VSM vs Legacy declare different
    // first-use sets, but the readiness decision and the record are identical). It owns the
    // gate Pass_Lighting used to repeat AFTER declaring — a missing material, a zero CB size or a
    // null staged SRV made the body return without emitting a single one of the eleven barriers
    // it had already declared, which under compiled barriers leaves every later reader of the
    // G-buffer with a wrong before-state.
    auto lightBuilder = [this, renderer](RenderGraphPassContext& ctx)
        -> std::function<void(RenderGraphPassContext)> {
        if (!resources_.GetLightingMaterial() || resources_.GetLightingCBSizeBytes() == 0)
        {
            return {};
        }
        const auto& DL = renderer->GetDeferredForFrame();
        if (DL.gbSRV[0].ptr == 0 || DL.gbSRV[1].ptr == 0 || DL.gbSRV[2].ptr == 0 ||
            DL.gbSRV[3].ptr == 0 || DL.gbAuxSRV.ptr == 0 || DL.depthSRV.ptr == 0 ||
            DL.shadowSRV.ptr == 0)
        {
            return {};
        }
        ctx.UseDeclared();
        if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // Plan C3: the cloud shadow map, at its rest; declared so the read is named (GBV flags a
        // descriptor over an undeclared resource even unread).
        if (volumetricCloud_.ShadowBuilt()) ctx.Use(volumetricCloud_.ShadowResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // Plan D: the GI probe volumes, each bound whenever it exists (near t18-t20, far t21-t23), at rest.
        for (const DdgiVolume& volume : ddgi_)
        {
            if (!volume.Ready()) { continue; }
            ctx.Use(volume.Irradiance(), DdgiVolume::kRestState);
            ctx.Use(volume.Depth(), DdgiVolume::kRestState);
            ctx.Use(volume.State(), DdgiVolume::kRestState);
        }
        const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
        return [this, renderer, point](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassLighting);
            Pass_Lighting(renderer, c, *frame_->camera, point);
        };
    };
    size_t pLight;
    // Step 24f: in VSM mode the directional shader samples the clipmap (VSM page pool + table), so it
    // must order AFTER the page render and declare those SRV-readable. Legacy = the CSM-only decls.
    // P6B item 7: lighting now SAMPLES the AO target, so it must order after the chain that writes
    // it. Until this step the AO pass was a leaf nobody depended on, and the two were free to run
    // concurrently -- correct only while nothing read the result.
    // Plan C3: the cloud shadow map is one more input, on the frames it was built (a run-time list:
    // a temporary initializer_list's array dies with the full expression).
    RenderGraph<kMainRenderGraphPassCount>::DependencyList lightPrereqs;
    lightPrereqs.push_back(gb.pGbufDone);
    if (decisions_.vsmActive && gb.pVsmPageRender != static_cast<size_t>(-1)) { lightPrereqs.push_back(gb.pVsmPageRender); }
    // S15: in SDSM the sun's atlas is finished AFTER the G-buffer, so lighting has to order after
    // the depth pass the same way it orders after the VSM page render. A REAL prerequisite, not
    // just the mtDep `gb.pShadow` already carries: the atlas content is what this pass samples.
    if (gb.pSdsmShadow != GraphBuild::kNone) { lightPrereqs.push_back(gb.pSdsmShadow); }
    lightPrereqs.push_back(gb.pGtao);
    if (gb.pCloudShadow != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(lightPrereqs, gb.pCloudShadow); }
    // Plan S: the RT sky visibility, read by lighting (and by compose, transitively after it).
    if (gb.pSkyVis != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(lightPrereqs, gb.pSkyVis); }
    // Plan D: the GI probe volume's update, read by lighting.
    if (gb.pGiUpdate != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(lightPrereqs, gb.pGiUpdate); }
    if (decisions_.vsmActive && gb.pVsmPageRender != static_cast<size_t>(-1))
    {
        ID3D12Resource* vpool = frame_->vsm->PagePool();
        ID3D12Resource* vpt = frame_->vsm->PageTable();
        pLight = rg.AddPass2(RenderPass::Main_Lighting, lightPrereqs, { gb.pShadow },
            { { D.gb0.Get(), kSrvAll }, { D.gb1.Get(), kSrvAll }, { D.gb2.Get(), kSrvAll },
              { D.gbVelocity.Get(), kSrvAll }, { D.gbAux.Get(), kSrvAll }, { D.depth.Get(), kSrvAll },
              { D.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { vpool, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { vpt, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gtaoUpsampled.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE }, // plan S (its rest; bound every frame)
              { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            lightBuilder);
    }
    else
    {
        pLight = rg.AddPass2(RenderPass::Main_Lighting, lightPrereqs, { gb.pShadow },
            { { D.gb0.Get(), kSrvAll },
              { D.gb1.Get(), kSrvAll },
              { D.gb2.Get(), kSrvAll },
              { D.gbVelocity.Get(), kSrvAll },
              { D.gbAux.Get(), kSrvAll },
              { D.depth.Get(), kSrvAll },
              { D.shadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gtaoUpsampled.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE }, // plan S (its rest; bound every frame)
              { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            lightBuilder);
    }

    // Step 21: the spot lighting shader always binds the VSM page-table (t7) + pool (t8) SRVs, so
    // when the VSM is allocated they must be in a readable state on entry (declared here). When VSM
    // sampling is active, also order after the page render (fresh page content this frame).
    // pass-flow S6: ONE builder for every variant. The old Prepare gated on the light COUNT only
    // ("body early-outs"), but the body had four more early-outs after it — the light buffer, its
    // CPU pointer and SRV, the staged G-buffer handles, and VSM readiness in VSM mode — each of
    // which returned with ten states already declared. All of them are frame state, knowable
    // here, so they decide once and the pass declares nothing on a frame it will not record.
    auto spotBuilder = [this, renderer](RenderGraphPassContext& ctx)
        -> std::function<void(RenderGraphPassContext)> {
        LightManager& lm = *frame_->lightManager;
        const size_t spotCount = lm.GetSpotLightCount();
        if (spotCount == 0 || !lm.HasSpotLightBuffer(spotCount)) { return {}; }
        const UINT frameIdx = renderer->GetCurrentFrameIndex();
        if (!lm.GetSpotLightBufferCPU(frameIdx) || lm.GetSpotLightSrv(frameIdx).ptr == 0)
        {
            return {};
        }
        const auto& DS = renderer->GetDeferredForFrame();
        if (DS.gbSRV[0].ptr == 0 || DS.gbSRV[1].ptr == 0 || DS.gbSRV[2].ptr == 0 ||
            DS.gbSRV[3].ptr == 0 || DS.gbAuxSRV.ptr == 0 || DS.depthSRV.ptr == 0 ||
            DS.spotShadowSRV.ptr == 0)
        {
            return {};
        }
        // Only when VSM SAMPLING is requested but the pool is not ready (startup / OOM) — never
        // in Legacy mode, which must still light through the atlas.
        const bool vsmReady = frame_->vsm && frame_->vsm->IsAllocated() &&
                              frame_->vsm->PageTableSrv().ptr != 0 &&
                              frame_->vsm->PagePoolSrv().ptr != 0;
        if (render::VsmActive() && !vsmReady) { return {}; }
        ctx.UseDeclared();
        // Plan S7, the direct read: the shadow cache pool, read at its rest (t10).
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { ctx.Use(pool, render::LocalShadowCache::kRestState); }
        const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
        return [this, renderer, point](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassSpotLights);
            Pass_SpotLights(renderer, c, *frame_->camera, point);
        };
    };
    const bool vsmAlloc = frame_->vsm && frame_->vsm->IsAllocated();
    size_t pSpotLights;
    if (vsmAlloc)
    {
        ID3D12Resource* vpool = frame_->vsm->PagePool();
        ID3D12Resource* vpt = frame_->vsm->PageTable();
        const std::initializer_list<ResourceStateDecl> spotDecls = {
            { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { D.gb0.Get(), kSrvAll }, { D.gb1.Get(), kSrvAll }, { D.gb2.Get(), kSrvAll },
            { D.gbVelocity.Get(), kSrvAll }, { D.gbAux.Get(), kSrvAll }, { D.depth.Get(), kSrvAll },
            { D.spotShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { vpool, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { vpt, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } };
        if (decisions_.vsmActive && gb.pVsmPageRender != static_cast<size_t>(-1))
        {
            pSpotLights = rg.AddPass2(RenderPass::Main_SpotLights, { pLight, gb.pVsmPageRender }, { gb.pSpotShadow }, spotDecls, spotBuilder);
        }
        else
        {
            pSpotLights = rg.AddPass2(RenderPass::Main_SpotLights, { pLight }, { gb.pSpotShadow }, spotDecls, spotBuilder);
        }
    }
    else
    {
        pSpotLights = rg.AddPass2(RenderPass::Main_SpotLights, { pLight }, { gb.pSpotShadow },
            { { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { D.gb0.Get(), kSrvAll }, { D.gb1.Get(), kSrvAll }, { D.gb2.Get(), kSrvAll },
              { D.gbVelocity.Get(), kSrvAll }, { D.gbAux.Get(), kSrvAll }, { D.depth.Get(), kSrvAll },
              { D.spotShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
            spotBuilder);
    }

    // Depends on gb.pPointShadow too: the cube must be rendered + transitioned to a
    // shader-readable state before this pass samples it (B3). kSrvAll keeps it readable
    // by both this compute pass and the later transparent (glass) pixel pass. Step 21: the point
    // shader also binds the VSM page-table (t7) + pool (t8) SRVs; ordering after the page render is
    // transitive (this pass depends on pSpotLights, which depends on gb.pVsmPageRender when active).
    auto pointBuilder = [this, renderer](RenderGraphPassContext& ctx)
        -> std::function<void(RenderGraphPassContext)> {
        LightManager& lm = *frame_->lightManager;
        const size_t pointCount = lm.PointLights().size();
        if (pointCount == 0 || !lm.HasPointLightBuffer(pointCount)) { return {}; }
        const UINT frameIdx = renderer->GetCurrentFrameIndex();
        if (!lm.GetPointLightBufferCPU(frameIdx) || lm.GetPointLightSrv(frameIdx).ptr == 0)
        {
            return {};
        }
        const auto& DP = renderer->GetDeferredForFrame();
        if (DP.gbSRV[0].ptr == 0 || DP.gbSRV[1].ptr == 0 || DP.gbSRV[2].ptr == 0 ||
            DP.gbSRV[3].ptr == 0 || DP.gbAuxSRV.ptr == 0 || DP.depthSRV.ptr == 0)
        {
            return {};
        }
        const bool vsmReady = frame_->vsm && frame_->vsm->IsAllocated() &&
                              frame_->vsm->PageTableSrv().ptr != 0 &&
                              frame_->vsm->PagePoolSrv().ptr != 0;
        if (render::VsmActive() && !vsmReady) { return {}; }
        ctx.UseDeclared();
        // Plan S7, the direct read: the shadow cache pool, read at its rest (t10).
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { ctx.Use(pool, render::LocalShadowCache::kRestState); }
        const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
        return [this, renderer, point](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassPointLights);
            Pass_PointLights(renderer, c, *frame_->camera, point);
        };
    };
    if (vsmAlloc)
    {
        gb.pPointLights = rg.AddPass2(RenderPass::Main_PointLights, { pSpotLights, gb.pPointShadow }, /*mtDeps=*/{},
            { { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { D.gb0.Get(), kSrvAll }, { D.gb1.Get(), kSrvAll }, { D.gb2.Get(), kSrvAll },
              { D.gbVelocity.Get(), kSrvAll }, { D.gbAux.Get(), kSrvAll }, { D.depth.Get(), kSrvAll },
              { D.pointShadow, kSrvAll },
              { frame_->vsm->PagePool(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { frame_->vsm->PageTable(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
            pointBuilder);
    }
    else
    {
        gb.pPointLights = rg.AddPass2(RenderPass::Main_PointLights, { pSpotLights, gb.pPointShadow }, /*mtDeps=*/{},
            { { D.light.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { D.gb0.Get(), kSrvAll }, { D.gb1.Get(), kSrvAll }, { D.gb2.Get(), kSrvAll },
              { D.gbVelocity.Get(), kSrvAll }, { D.gbAux.Get(), kSrvAll }, { D.depth.Get(), kSrvAll },
              { D.pointShadow, kSrvAll } },
            pointBuilder);
    }

    // pass-flow S5/S6: all three lighting passes have several variants (VSM vs Legacy, with or
    // without spot/point shadows), but each variant declares its own first-use set, so ONE builder
    // per pass covers all of them — and every variant always creates a real pass, so no builder
    // can land on a pass index that aliases somebody else's.
}

// sky.skybox: the sky pixel, after the lights.
void SceneRenderer::BuildSkybox(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // pass-flow S5: the builder owns the `frame_->skybox` gate the body used to repeat after the
    // declarations were already made. The sky view and the aerial volume are built at the top of
    // this function now (see there), so the lights are named here: the sky draws after them.
    RenderGraph<static_cast<size_t>(RenderPass::Main_Count)>::DependencyList skyDeps;
    skyDeps.push_back(gb.pAerial);
    skyDeps.push_back(gb.pPointLights);
    if (gb.pSkyMoon != GraphBuild::kNone) { skyDeps.push_back(gb.pSkyMoon); }
    if (gb.pSkyNight != GraphBuild::kNone) { skyDeps.push_back(gb.pSkyNight); }
    // The moon's texture is drawn from only once generated (or generating this frame, ordered above).
    // The two views go to graphPass_ (too big for the builder's closure).
    SkyViewFrameData& drawView = graphPass_.skyDrawView;
    drawView = gb.skyView;
    const bool moonTexture = gb.skyView.SkyPlanet[3] != 0 && gb.skyView.SkyLight1Direction[3] > 0.0f && skyAtmosphere_.MoonReady();
    drawView.SkyMoonDisc2[1] = moonTexture ? 1.0f : 0.0f;
    // N2: so is the Milky Way's map.
    graphPass_.skyNightView = MakeNightSky(frame_->nightSky, skyAtmosphere_.NightReady());
    const bool nightMap = gb.skyView.SkyPlanet[3] != 0 && graphPass_.skyNightView.nightLayers[1] > 0.0f;
    gb.pSky = rg.AddPass2(RenderPass::Main_Skybox, skyDeps, /*mtDeps=*/{},
        { { D.light.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
          { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
          { D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_READ } },
        [this, renderer, moonTexture, nightMap](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            if (!frame_->skybox) { return {}; }
            const SkyViewFrameData& drawView = graphPass_.skyDrawView;
            const NightSkyFrameData& nightView = graphPass_.skyNightView;
            ctx.UseDeclared();
            if (drawView.SkyPlanet[3] != 0)
            {
                ctx.Use(skyAtmosphere_.ViewResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                ctx.Use(skyAtmosphere_.TransmittanceResource(), kSrvAll);
                if (moonTexture) { ctx.Use(skyAtmosphere_.MoonResource(), kSrvAll); }
                if (nightMap) { ctx.Use(skyAtmosphere_.NightResource(), kSrvAll); }
            }
            frame_->skybox->SetSkyAtmosphere(drawView, skyAtmosphere_.ViewSrv(), skyAtmosphere_.TransmittanceSrv(),
                                             moonTexture ? skyAtmosphere_.MoonSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{});
            frame_->skybox->SetNightSky(nightView, nightMap ? skyAtmosphere_.NightSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{});
            // N4: the moon's glow, drawn with its disc (none over an HDRI sky or with no moon).
            const SkyMoonFrame& moon = frame_->skyMoon;
            const bool glow = drawView.SkyPlanet[3] != 0 && moon.present;
            frame_->skybox->SetMoonGlow(glow ? moon.glow : 0.0f, glow ? moon.glowRadiusRad : 0.0f);
            // Ultra Dynamic Sky's sky material over the atmosphere (procedural sky only; skybox.hlsl applies it there).
            frame_->skybox->SetUdsSky(frame_->udsSky);
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassSkybox);
                Pass_Skybox(renderer, c, *frame_->camera, point);
            };
        });
}

// reflections.toCompose: the reflection source, temporal, blur and compose (one CL group).
void SceneRenderer::BuildReflectionChain(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // CL group (step 5): reflection source -> reflection blur -> compose is a sequential single-dispatch
    // chain with no mtDeps. Grouping collapses its 3 command lists into 1 — the
    // per-CL prologue/acquire overhead dominates these passes' tiny record cost,
    // and the inter-pass acquire barriers become correctly-placed intra-CL barriers.
    rg.BeginCLGroup();
    // Reflection source (S8): whichever variant runs writes the same premultiplied
    // reflection buffer, so the blur + compose chain is identical. RT (S7) runs
    // instead of the screen-space source (mt-dep on Main_BuildAS; its TLAS SRV
    // bypasses the state tracker); None/SkyOnly clear the reflection buffer and
    // compose decides whether the skybox fallback is enabled.
    // Compose samples the shore-wetness texture that Main_ShoreWetness writes, but Compose is a
    // NON-FIRST member of this CL group and BeginCLGroup's contract allows an outside prereq only
    // on the FIRST member — a grouped list records as one unit, so nothing can wait in its middle.
    // The dependency therefore rides the group's first member, which orders the whole list after
    // the wetness update and keeps Compose's guarantee. Reflection waiting too costs nothing:
    // wetness is the tail of the early compute group and has long since finished.
    // The opaque RT reflection is the gather-then-shade split (Main_RTTrace upstream +
    // Main_RTResolve here); the old monolithic dispatch was deleted after a pixel-parity A/B
    // (only the HUD digits differed). rt_reflections_cs.hlsl survives for the GLASS dispatch.
    gb.useRtReflections = decisions_.rtReflect && gb.pBuildAS != (size_t)-1 &&
                                  gb.pRtTrace != (size_t)-1;
    const std::initializer_list<ResourceStateDecl> reflectDecls = {
        { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { P.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        // P6C step 6: the HiZ tracer's pyramid. Already its resting state, so this compiles to no
        // barrier -- declaring it is what makes that a fact the compile knows.
        { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } };
    // Volumetric fog (plan A): compose samples the integrated volume, and compose is a NON-FIRST
    // member of this group too -- so the fog edge rides the first member exactly like the wetness
    // one above (RenderGraph.h:623 asserts on anything else). A run-time list: the pass exists
    // only on the frames DecideFrame registered it.
    const auto withFog = [&gb](std::initializer_list<size_t> base) {
        RenderGraph<kMainRenderGraphPassCount>::DependencyList deps;
        for (size_t d : base) { deps.push_back(d); }
        if (gb.pFog != GraphBuild::kNone) { deps.push_back(gb.pFog); }
        // Plan C2: compose reads the resolved clouds too, under the same group rule. This is compose's
        // ONLY wait on the async trace: dropped (the list was full at 4), compose read the slot's pair
        // from kFrameCount frames back whenever it got there first.
        if (gb.pCloud != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(deps, gb.pCloud); }
        return deps;
    };
    size_t pReflectionSource; // node the blur depends on (reflection chain end)
    if (gb.useRtReflections)
    {
        // The SHADE phase of the split: payload + lit HDR -> reflection. The only RT dispatch
        // that waits for the lighting output; the expensive trace ran long before, upstream.
        pReflectionSource = rg.AddPass2(RenderPass::Main_RTResolve,
            withFog({ gb.pSky, gb.pWetness, gb.pRtTrace }), { gb.pSky, gb.pBuildAS },
            { { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayloadUv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayloadSky.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              // An off-screen hit's sky is occluded by the reflector's sky visibility (rt_resolve_cs.hlsl).
              { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTResolve);
                    Pass_RTResolve(renderer, c, point);
                };
            });
    }
    else if (decisions_.clearReflections)
    {
        pReflectionSource = rg.AddPass2(RenderPass::Main_ReflectionSource, withFog({ gb.pSky, gb.pWetness }), /*mtDeps=*/{},
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionSource);
                    Pass_ClearReflections(renderer, c, point);
                };
            });
    }
    else
    {
        // P6C step 6: the HiZ technique marches the depth pyramid, so this orders after the build.
        // The GLASS SSR pass needs the same guarantee and gets it transitively -- it hangs off
        // Compose, which hangs off the blur, which hangs off this node.
        pReflectionSource = rg.AddPass2(RenderPass::Main_ReflectionSource, withFog({ gb.pSky, gb.pWetness, gb.pHzb }), /*mtDeps=*/{},
            reflectDecls,
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionSource);
                    Pass_ScreenSpaceReflections(renderer, c, *frame_->camera, point);
                };
            });
    }
    // pass-flow S5: each of the three variants (RT / clear / SSR) is authored with its own
    // AddPass2 — same builder shape, different pass name and first-use set. Which one exists is a
    // GRAPH-SHAPE decision and stays out here; the builder only owns what happens inside the pass.

    // SSR temporal resolve, between the trace and the glossy blur. Skipped entirely when it is not
    // active -- an unregistered pass costs nothing, a registered one still pays its barriers.
    size_t pReflectionFiltered = pReflectionSource;
    if (decisions_.reflectionTemporal)
    {
        pReflectionFiltered = rg.AddPass2(RenderPass::Main_ReflectionTemporal, { pReflectionSource },
            /*mtDeps=*/{},
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              // The reflection hit's history (RT): the depth, GB0's roughness and the payload's hit distance, at rest.
              { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.reflectionHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionTemporal);
                    Pass_SsrTemporal(renderer, c, point);
                };
            });
    }

    // First-use states only; the blur ping-pongs reflection<->scratch states between
    // its two dispatches inside the pass body.
    // Barrier plan step 3 chose this pass as the comparator's first test subject because it
    // exercises the hard cases in one place — `reflection` and `reflectionScratch` each take TWO
    // states inside the body, and the second pair is behind a predicate. That predicate was
    // evaluated in the Prepare AND in the body, and the note left here said "that duplication is
    // exactly what D1.1 forbids; step 5 hoists it into pass state". Step 5 never did.
    // pass-flow S6 does: the builder decides `blur` once, declares the ping-pong point from it,
    // and the body emits markers for both points and re-decides nothing.
    // The RT reflection's glossy filter (reflection_glossy_cs.hlsl) needs the trace's hit distances (the payload), so it
    // is the RT path's alone; SSR keeps the separable blur. Decided here, once, with the graph's shape.
    const bool lobeBlur = gb.useRtReflections && frame_->settings.reflectionLobeBlur && D.reflectionPyramidMips > 0 &&
                          resources_.GetReflectionPyramidMaterial() && resources_.GetReflectionGlossyMaterial();
    auto pBlur = rg.AddPass2(RenderPass::Main_ReflectionBlur, { pReflectionFiltered }, /*mtDeps=*/{},
        { { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // The resolve's output is the blur's first input; declared unconditionally so the
          // compiled barrier set does not change with a UI toggle.
          { D.reflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.reflectionScratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE }, // S16: roughness drives glossy blur
          // The glossy filter's, on the same rule: the two pyramids it builds (the reflection's, the geometry's from the
          // normals and depth), the trace's hit distances.
          { D.reflectionPyramid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.reflectionGeomPyramid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
        [this, renderer, lobeBlur](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DB = renderer->GetDeferredForFrame();
            BlurPoints pts{};
            ctx.UseDeclared();
            pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
            pts.lobe = lobeBlur;
            pts.blur = !lobeBlur && resources_.GetBlurMaterial() && resources_.GetBlurCBSizeBytes() != 0;
            if (pts.lobe)
            {
                ctx.NextPoint(); // the gather reads the built pyramids and writes the reflection
                pts.gather = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DB.reflectionPyramid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflectionGeomPyramid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            else if (pts.blur)
            {
                ctx.NextPoint(); // the vertical dispatch ping-pongs the two targets
                pts.pingPong = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DB.reflectionScratch.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassReflectionBlur);
                Pass_ReflectionBlur(renderer, c, pts);
            };
        });

    // First-use states only; Compose transitions scene back to RENDER_TARGET
    // for the transparent pass at the end of its body.
    // gb.pWetness is deliberately NOT listed here: see the CL-group note above the reflection source.
    // It is carried by the group's first member, which orders this whole list after it.
    // Volumetric fog: compose samples the integrated volume; the ordering edge rides the group's
    // FIRST member (withFog above), because a non-first member cannot take an outside prereq.
    gb.pCompose = rg.AddPass2(RenderPass::Main_Compose, { pBlur }, /*mtDeps=*/{},
        { { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gb2.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // P6B item 7: compose samples the AO for specular occlusion. Ordering to the AO pass is
          // transitive through lighting, which now depends on it directly.
          { D.gtaoUpsampled.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // Plan S: the sky specular's occlusion, lighting's own texel (ordered through lighting).
          { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
        // pass-flow S6: the wetness read is gated, the hand-back point is NOT — Compose gives
        // `scene` back to the transparent pass as a render target on EVERY path, both early-outs
        // and the success tail, so the POINT is unconditional and only its content is decided.
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DC = renderer->GetDeferredForFrame();
            ctx.UseDeclared();
            const std::uint32_t apply = ctx.usePoint ? *ctx.usePoint : 0u;
            if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (frame_->ocean && frame_->ocean->IsWetnessReady())
            {
                ctx.Use(frame_->ocean->GetWetnessResource(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // Volumetric fog: the integrated volume (its resting state; declared so the read is
            // named on the frames it happens).
            if (skyAtmosphere_.AerialBuilt()) ctx.Use(skyAtmosphere_.AerialResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // B6.2: compose reads the SkyView LUT for the fog's sky colour. Declared on every frame
            // the resource exists, not only when the shader reads it -- GBV flags a descriptor over
            // a NON_PIXEL resource even unread, the same rule the volume's binding follows (A5).
            if (skyAtmosphere_.ViewResource() != nullptr)
            {
                ctx.Use(skyAtmosphere_.ViewResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (decisions_.volumetricFog && DC.fogIntegrated.Get())
            {
                ctx.Use(DC.fogIntegrated.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // Plan C2: the resolved cloud pair (its rest; named on the frames it is read).
            if (decisions_.volumetricCloud && DC.cloudResolved.Get() && DC.cloudResolvedDepth.Get())
            {
                ctx.Use(DC.cloudResolved.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DC.cloudResolvedDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // The furthest HZB (t18, trace mode 0's bilateral upsampling): bound on every frame, so
            // declared on every frame -- at its rest, which Main_Hzb left it in.
            if (DC.hzb.Get())
            {
                ctx.Use(DC.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // The sky's transmittance LUT (t19, the sun's disc): bound whenever it exists, so declared then
            // -- in the state the skybox leaves it, so no barrier between them.
            if (skyAtmosphere_.TransmittanceResource() != nullptr)
            {
                ctx.Use(skyAtmosphere_.TransmittanceResource(), kSrvAll);
            }
            ctx.NextPoint();
            const std::uint32_t handBack = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(DC.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            return [this, renderer, apply, handBack](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassCompose);
                Pass_Compose(renderer, c, *frame_->camera, apply, handBack);
            };
        });
    rg.EndCLGroup();
}

// rayTracing.debugView: the RT debug visualization.
void SceneRenderer::BuildRtDebugView(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // RT debug visualization (S6): runs AFTER the reflection group so it can overwrite
    // the already-consumed reflection target with ray-hit data for inspection via
    // TextureDebugViewer -> Reflection, without disturbing the composited scene. Needs
    // the TLAS (mtDep on Main_BuildAS) and reflection free (prereq/mtDep on Compose).
    // The TLAS SRV bypasses the state tracker (staged as a plain descriptor).
    if (decisions_.rtDebugView && gb.pBuildAS != (size_t)-1)
    {
        // pass-flow S5: the TLAS SRV is staged as a plain descriptor and never transitioned, so
        // the declared trio is the whole ENTRY list — but the body also hands `reflection` back to
        // its resting read state on the frames it traces, and that transition was never registered
        // at all (silently dropped: a request may only match the current point, and there was no
        // second point). The builder decides `trace` once and declares the restore point with it.
        rg.AddPass2(RenderPass::Main_RTDebug, { gb.pCompose }, { gb.pCompose, gb.pBuildAS },
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                RtDebugPoints pts{};
                ctx.UseDeclared();
                pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
                const UINT frameIndex = renderer->GetCurrentFrameIndex();
                pts.trace = resources_.GetRtDebugMaterial() && rtAs_.Bindless().FrameReady(frameIndex) &&
                            rtAs_.Manager().TlasSrvCpu(frameIndex).ptr != 0 &&
                            rtAs_.Manager().TlasInstanceCount(frameIndex) != 0;
                if (pts.trace)
                {
                    ctx.NextPoint();
                    pts.restore = ctx.usePoint ? *ctx.usePoint : 0u;
                    ctx.Use(renderer->GetDeferredForFrame().reflection.Get(),
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                return [this, renderer, pts](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTDebug);
                    Pass_RTDebug(renderer, c, *frame_->camera, pts);
                };
            });
    }
}

// glass.reflections: the glass front faces and their reflections.
void SceneRenderer::BuildGlassReflections(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // Off-screen glass reflections (S15b): render a glass front-face G-buffer (normal+depth)
    // then compute reflections over it into glassReflection (sampled by the forward glass pass).
    // Active in RT mode (rt_reflections_cs, incl. off-screen recompute) AND SSR mode (ssr_cs).
    // Runs after Compose so the lit opaque `light` buffer is the on-screen color source.
    // None/SkyOnly skip these passes; glass.hlsl independently suppresses or samples
    // its skybox fallback through the second b1 flag.
    gb.pGlassReflect = (size_t)-1;
    if (decisions_.glassRefl)
    {
        // pass-flow S5: the prepass-material readiness is the builder's — the body used to break
        // out of the pass AFTER declaring both targets, emitting neither barrier.
        size_t pGlassGbuf = rg.AddPass2(RenderPass::Main_GlassReflGbuffer, { gb.pCompose }, /*mtDeps=*/{},
            { { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
              { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!resources_.GetGlassReflPrepassMaterial()) { return {}; }
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassGlassReflGbuffer);
                    Pass_GlassReflGbuffer(renderer, c, *frame_->camera, *frame_->mainView, point);
                };
            });
        const std::initializer_list<ResourceStateDecl> glassReflDecls = {
            { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            // P6C step 6: only the SSR variant reads it, but the RT variant declaring a resource
            // already in that state costs nothing and keeps ONE decl list for both branches.
            { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            // The RT variant occludes an off-screen hit's sky by it (rt_reflect_common.hlsli
            // RtReflectorSkyVisibility); already in that state, as the HZB.
            { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.glassReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } };
        if (gb.useRtReflections && gb.pBuildAS != (size_t)-1)
        {
            // RT mode: dispatch rt_reflections_cs (needs the TLAS, so mt-dep on gb.pBuildAS).
            gb.pGlassReflect = rg.AddPass2(RenderPass::Main_GlassReflections, { pGlassGbuf }, { pGlassGbuf, gb.pBuildAS },
                glassReflDecls,
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    ctx.UseDeclared();
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassGlassReflections);
                        Pass_GlassReflections(renderer, c, *frame_->camera, point);
                    };
                });
        }
        else
        {
            // SSR mode: dispatch ssr_cs over the glass G-buffer (no TLAS, works on all HW).
            gb.pGlassReflect = rg.AddPass2(RenderPass::Main_GlassReflections, { pGlassGbuf }, /*mtDeps=*/{},
                { { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { P.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.glassReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    ctx.UseDeclared();
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassGlassReflections);
                        Pass_GlassReflectionsSSR(renderer, c, *frame_->camera, point);
                    };
                });
        }
    }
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

// forward.translucency: the transparents, the water's reflection, their fog, the translucents.
void SceneRenderer::BuildForward(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // No declarations: the driver sequences depth/scene copies (COPY_SOURCE/DEST flips mid-list)
    // before rebinding the targets — inherently ordered work. When glass reflections are active,
    // order the transparent pass after the glass-reflection compute (it samples glassReflection;
    // gb.pCompose + the AS build are covered transitively through it).
    //
    // ASYNC COMPUTE: `gb.pObjectCompute` runs on the compute queue and this is its ONLY graphics
    // consumer — the ocean surface samples the sim's maps here, and particle emitters are
    // transparent objects drawn in this same pass. The graph derives a cross-queue fence from
    // prereqs and mtDeps and NOT from resource declarations, so this entry is what makes the wait
    // exist at all. Dropping it as "already covered by the barriers" would be a read of maps the
    // compute queue is still writing.
    RenderGraph<kMainRenderGraphPassCount>::DependencyList transpDeps;
    transpDeps.push_back(gb.pCompose);
    if (decisions_.glassRefl) { transpDeps.push_back(gb.pGlassReflect); }
    transpDeps.push_back(gb.pObjectCompute);
    transpDeps.push_back(gb.pWaterMask);
    auto pTransp = rg.AddPass2(RenderPass::Main_Transparent, transpDeps, /*mtDeps=*/{}, /*declares=*/{},
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DT = p.renderer->GetDeferredForFrame();
        TransparentPoints pts{};
        pts.copyDepth = DT.depthCopy.Get() != nullptr;
        pts.copyScene = DT.sceneOpaque.Get() != nullptr;
        // 1. Snapshot depth + opaque colour for the refraction/reflection reads.
        pts.copy = p.usePoint ? *p.usePoint : 0u;
        if (pts.copyDepth)
        {
            p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (pts.copyScene)
        {
            p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        // 2. The copies become PS-readable for the water draw, on every path. (The reflection
        // compute that used to sit between the copy and this point traces after the draw now, in
        // Main_WaterReflection, from the water's G-buffer layer.)
        p.NextPoint();
        pts.pixel = p.usePoint ? *p.usePoint : 0u;
        if (frame_->skybox) frame_->skybox->DeclareEnvironment(p, kSrvAll);
        // Plan S7, the direct read: glass binds the shadow cache pool (t14), at its rest.
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { p.Use(pool, render::LocalShadowCache::kRestState); }
        p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // The water masks' crossings (Main_WaterMask left them there; the surface reads them at t30).
        if (frame_->ocean) { frame_->ocean->DeclareWaterMaskRead(p); }
        // Volumetric fog (plan A5): the ocean, glass and particles bind the integrated volume EVERY
        // frame (their tables must stay populated; the shaders gate on fogVolumeParams.x), so it is
        // declared PS-readable every frame too -- a descriptor over a NON_PIXEL resource is what GBV
        // flags on the ocean's fallback slots. On fog frames this is the UAV -> NPS -> PIXEL tail.
        if (DT.fogIntegrated.Get())
        {
            p.Use(DT.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        // Plan C3 on the water: the cloud shadow map, PIXEL-readable for the ocean's forward draw
        // (its rest is NON_PIXEL, the lighting's and the fog's state). "Built this frame" was
        // committed by the cloud shadow builder earlier in this phase; the ocean gets the SRV and
        // the projection together, or nothing (its gate is then 0 and the table holds a dummy).
        if (frame_->ocean)
        {
            if (volumetricCloud_.ShadowBuilt())
            {
                p.Use(volumetricCloud_.ShadowResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                frame_->ocean->SetCloudShadow(volumetricCloud_.ShadowViewProj(),
                    float4(volumetricCloud_.ShadowSurfaceStrength(), volumetricCloud_.ShadowFarDepthKm(),
                           std::clamp(frame_->settings.volumetricCloud.oceanBodyShadow, 0.0f, 1.0f), 0.0f),
                    volumetricCloud_.ShadowSrv());
            }
            else
            {
                frame_->ocean->SetCloudShadow(mat4{}, float4(0.0f, 0.0f, 0.0f, 0.0f), {});
            }
        }
        // 3. Rebind the forward targets. The fan-out chunks re-apply the velocity/objectID
        // pair per chunk; same states, so one registration covers them.
        p.NextPoint();
        pts.rebind = p.usePoint ? *p.usePoint : 0u;
        p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
        p.Use(DT.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#if WITH_EDITOR
        p.Use(DT.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#endif
        // Plan S1 (docs/ocean_gbuffer_ssr_unification_plan.md): the water's G-buffer layer, UE's
        // SingleLayerWater. Lighting and compose are done with these four, so the water overwrites
        // them where it covers the opaque scene. Main_WaterReflection reads them and returns them
        // to their resting state -- the out-of-graph peeks (texture inspector, debug preview)
        // borrow from there.
        pts.water = WaterDrawsThisFrame();
        if (pts.water)
        {
            p.Use(DT.gb0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gb1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gb2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.Use(DT.gbAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        p.Use(DT.glassReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // 4. Per-object reads (ocean displacement, particle sim buffers), on fan-out workers.
        if (frame_->objects)
        {
            p.NextPoint();
            for (const auto& obj : *frame_->objects)
            {
                // B6.1: only the depth-writing half draws here. The rest is Main_Translucent's.
                if (!obj || !obj->IsTransparent() || !obj->IsDepthWritingTransparent()) { continue; }
                obj->PrepareRender(p);
            }
        }
        return [this, renderer, pts](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassTransparent);
            Pass_Transparent(renderer, c, *frame_->camera, *frame_->mainView, pts);
        };
    });

    // Ocean G-buffer plan S3/S4 (docs/ocean_gbuffer_ssr_unification_plan.md): the water's reflection,
    // traced AFTER the water draw from its G-buffer layer, resolved and composited into scene colour
    // before the fog. Its own OUTER pass and not points inside Main_Transparent: the trace reads the
    // depth the water wrote, a DEPTH_WRITE -> shader-read flip that cannot sit between that pass's
    // fan-out water chunks (the same reason Main_TransparentFog is a pass of its own, see below).
    auto pWater = rg.AddPass2(RenderPass::Main_WaterReflection, { pTransp },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DW = p.renderer->GetDeferredForFrame();
        const auto& PW = p.renderer->GetDeferredForPrevFrame();
        WaterReflectionPoints pts{};
        const bool water = WaterDrawsThisFrame();
        const auto ssr = resources_.GetSsrMaterial();
        pts.trace = water && ssr && ssr->GetPipelineState() && resources_.GetSsrCBSizeBytes() != 0u &&
                    DW.depthCopy.Get() != nullptr && DW.depthCopySRV.ptr != 0 &&
                    DW.oceanReflection.Get() != nullptr && DW.oceanReflectionUAV.ptr != 0 &&
                    PW.sceneSRV.ptr != 0;
        // The resolve, with its own history at the water reflection's size (same rules as the opaque one).
        {
            const auto temporal = resources_.GetSsrTemporalMaterial();
            const UINT ow = p.renderer->GetOceanReflectionTextureWidth();
            const UINT oh = p.renderer->GetOceanReflectionTextureHeight();
            // UE's rule (SceneFrameData waterReflectionTemporal): not while DLSS accumulates the frame itself.
            pts.temporalRun = pts.trace && frame_->settings.waterReflectionTemporal &&
                (!decisions_.willDlss || frame_->settings.waterReflectionTemporalUnderDlss) &&
                temporal && temporal->GetPipelineState() && resources_.GetSsrTemporalCBSizeBytes() != 0u &&
                DW.oceanReflectionHistory.Get() != nullptr && DW.oceanReflectionHistoryUAV.ptr != 0 &&
                PW.oceanReflectionHistorySRV.ptr != 0 && DW.oceanReflectionSRV.ptr != 0;
            const bool sameSize = oceanHistoryWidth_ == ow && oceanHistoryHeight_ == oh;
            oceanHistoryValid_ = pts.temporalRun && oceanHistoryFrames_ > 0u && sameSize;
            oceanHistoryFrames_ = pts.temporalRun ? (sameSize ? oceanHistoryFrames_ + 1u : 1u) : 0u;
            oceanHistoryWidth_ = ow;
            oceanHistoryHeight_ = oh;
        }
        const auto composite = resources_.GetWaterCompositeMaterial();
        pts.compositeRun = pts.trace && composite && composite->GetPipelineState() &&
                           resources_.GetWaterCompositeCBSizeBytes() != 0u && DW.sceneUAV.ptr != 0;

        // 1. The layer back to rest (every frame the water drew -- also the frames nothing traces), and
        // the trace's reads and target.
        pts.entry = p.usePoint ? *p.usePoint : 0u;
        if (water)
        {
            p.Use(DW.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gb2.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.trace)
        {
            p.Use(DW.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.depthCopy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (DW.hzb.Get()) { p.Use(DW.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
            p.Use(DW.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(PW.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        // 2. The resolve.
        p.NextPoint();
        pts.temporal = p.usePoint ? *p.usePoint : 0u;
        if (pts.temporalRun)
        {
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.Use(DW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            p.Use(PW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // 3. The composite -- and, whether or not it runs, both reflection targets back to rest.
        p.NextPoint();
        pts.composite = p.usePoint ? *p.usePoint : 0u;
        if (pts.trace)
        {
            p.Use(DW.oceanReflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.temporalRun)
        {
            p.Use(DW.oceanReflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (pts.compositeRun)
        {
            p.Use(DW.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        return [this, renderer, pts](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassWaterReflection);
            Pass_WaterReflection(renderer, c, *frame_->camera, pts);
        };
    });

    // B6.1: the alpha-blended forward draws, split out of Main_Transparent so that a screen-space fog
    // pass can sit between the two. Glass and particles neither write depth nor sit in the depth buffer,
    // so that pass cannot reach them -- they carry fog in their own shaders, as UE's translucency does,
    // and drawing them after it is what keeps the fog from reaching them twice. No copies and no ocean
    // reflection here: those belong to the water half and already ran.
    // B6.1: the fog, between the depth-writing transparents and the alpha-blended ones. Its own
    // OUTER pass and not a sub-pass of either, because it flips `depth` from DEPTH_WRITE to a shader
    // read and back -- a real state change, which the barrier compile expresses between passes but
    // not between two groups of fan-out chunks inside one (those resolve against a single current
    // point and can only ask for states already canonical there).
    auto pFog = rg.AddPass2(RenderPass::Main_TransparentFog, { pWater }, /*mtDeps=*/{},
        { { D.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
          { D.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
          { D.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET } },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            ctx.UseDeclared();
            if (frame_->skybox) { frame_->skybox->DeclareEnvironment(ctx, kSrvAll); }
            // D7 HAND-BACK for `Main_CloudShadow`, which is on the ASYNC COMPUTE queue -- and the
            // only declaration in this pass for a resource it does not use.
            //
            // The dependency it serves is CROSS-FRAME. The ocean samples the cloud shadow map in a
            // pixel shader (Main_Transparent, :1785) and leaves it in PIXEL_SHADER_RESOURCE; NEXT
            // frame the compute queue wants to write it, and an async acquire may not start from a
            // direct-queue-only state. So the graphics side hands it back here -- the first pass
            // after the ocean, registered unconditionally, riding a point it already emits.
            //
            // Guarded on ShadowBuilt() for the same reason the ocean's declaration is: with clouds
            // off the map is never written and never read, and a transition for a resource nobody
            // touched is noise in the barrier program.
            if (volumetricCloud_.ShadowBuilt())
            {
                ctx.Use(volumetricCloud_.ShadowResource(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            const auto& DF = ctx.renderer->GetDeferredForFrame();
            if (DF.fogIntegrated.Get())
            {
                ctx.Use(DF.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            // Part-B review: the water gets the aerial perspective the opaque scene got in compose.
            // Declared only on the frames the volume was built (the shader gates on aerialParams.x).
            if (skyAtmosphere_.AerialBuilt())
            {
                ctx.Use(skyAtmosphere_.AerialResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassTransparent);
                Pass_TransparentFog(renderer, c, *frame_->camera, point);
            };
        });

    gb.pTranslucent = rg.AddPass2(RenderPass::Main_Translucent, { pFog },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        const auto& DT = p.renderer->GetDeferredForFrame();
        // 0. The depth with the water in it (Main_Transparent drew it), copied for the particles' soft fade
        // (DirectPassInputs::particleDepthWater): a drop falling into the sea fades instead of being cut by the water's depth.
        // The point is emitted every frame, the copy only when it is wanted.
        const bool copyWater = g_particleSoftWater && WaterDrawsThisFrame() && DT.depthWater.Get() != nullptr &&
                               DT.depthWaterSRV.ptr != 0;
        p.renderer->DirectInputs().particleDepthWater = copyWater ? DT.depthWaterSRV : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const std::uint32_t copyWaterPoint = p.usePoint ? *p.usePoint : 0u;
        if (copyWater)
        {
            p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.Use(DT.depthWater.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        }
        p.NextPoint();
        // 1. Everything the alpha-blended draws read, plus the forward targets. Nothing flips state
        // inside this pass, so it is one point; the fan-out chunks re-apply the same states per chunk.
        const std::uint32_t rebind = p.usePoint ? *p.usePoint : 0u;
        if (copyWater) { p.Use(DT.depthWater.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); }
        if (frame_->skybox) { frame_->skybox->DeclareEnvironment(p, kSrvAll); }
        // Plan S7, the direct read: glass binds the shadow cache pool (t14), at its rest.
        if (ID3D12Resource* pool = LocalShadowPoolResource()) { p.Use(pool, render::LocalShadowCache::kRestState); }
        p.Use(DT.sceneOpaque.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        p.Use(DT.depthCopy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (DT.fogIntegrated.Get())
        {
            p.Use(DT.fogIntegrated.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        p.Use(DT.glassReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // Plan S on glass slots (t19): bound every frame, read when glassSkyVis.x says it was traced.
        if (DT.skyVis.Get()) { p.Use(DT.skyVis.Get(), kSrvAll); }
        p.Use(DT.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.Use(DT.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
        p.Use(DT.gbVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#if WITH_EDITOR
        p.Use(DT.objectID.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
#endif
        // 2. Per-object reads (particle sim buffers), on fan-out workers -- the same shape the
        // undivided pass had, and the point the workers' own Transition calls resolve against.
        if (frame_->objects)
        {
            p.NextPoint();
            for (const auto& obj : *frame_->objects)
            {
                if (!obj || !obj->IsTransparent() || obj->IsDepthWritingTransparent()) { continue; }
                obj->PrepareRender(p);
            }
        }
        return [this, renderer, rebind, copyWaterPoint, copyWater](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassTransparent);
            Pass_Translucent(renderer, c, *frame_->camera, *frame_->mainView, rebind, copyWaterPoint, copyWater);
        };
    });
}

// lightShafts.bloom: UE's light shaft bloom into scene colour.
void SceneRenderer::BuildLightShafts(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Plan A7: UE's LightShaftBloom, added into scene colour right after the transparents (UE: after
    // translucency, before post-processing -- RenderLightShaftBloom with RenderAfterDOF 0) and BEFORE the
    // debug draw, so debug geometry never blooms. DecideFrame registers it only with the sun in front of
    // the camera and everything it needs ready; five points, five dispatches, no gates in the body.
    gb.pLightShafts = gb.pTranslucent;
    if (decisions_.lightShafts)
    {
        gb.pLightShafts = rg.AddPass2(RenderPass::Main_LightShafts, { gb.pTranslucent },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                constexpr D3D12_RESOURCE_STATES kNps = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                constexpr D3D12_RESOURCE_STATES kSrvAllLs =
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const auto& DL = renderer->GetDeferredForFrame();
                const auto& PL = renderer->GetDeferredForPrevFrame();
                LightShaftPoints pts{};
                // 1. Downsample + mask: scene colour and depth read, A written.
                pts.downsample = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DL.scene.Get(), kNps);
                ctx.Use(DL.depth.Get(), kNps);
                ctx.Use(DL.lightShaftA.Get(), kUav);
                // 2. Temporal: A and last frame's history (the previous slot's, at rest) read with the
                // G-buffer velocity, this slot's history written -- next frame's history.
                ctx.NextPoint();
                pts.temporal = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DL.lightShaftA.Get(), kNps);
                ctx.Use(PL.lightShaftHistory.Get(), kNps);
                ctx.Use(DL.gbVelocity.Get(), kSrvAllLs);
                ctx.Use(DL.lightShaftHistory.Get(), kUav);
                // 3-5. Three radial blurs, history -> B -> A -> B (r.LightShaftBlurPasses 3).
                for (uint32_t pass = 0u; pass < 3u; ++pass)
                {
                    ctx.NextPoint();
                    pts.blur[pass] = ctx.usePoint ? *ctx.usePoint : 0u;
                    ID3D12Resource* src = pass == 0u ? DL.lightShaftHistory.Get()
                                        : (pass == 1u ? DL.lightShaftB.Get() : DL.lightShaftA.Get());
                    ID3D12Resource* dst = pass == 1u ? DL.lightShaftA.Get() : DL.lightShaftB.Get();
                    ctx.Use(src, kNps);
                    ctx.Use(dst, kUav);
                }
                // 6. Additive apply: B read, scene colour read-modify-written in place. Both targets end at
                // their rest (NPS); the scene's next consumer declares its own state, as after the outline.
                ctx.NextPoint();
                pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DL.lightShaftB.Get(), kNps);
                ctx.Use(DL.scene.Get(), kUav);
                return [this, renderer, pts](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassLightShafts);
                    Pass_LightShafts(renderer, c, *frame_->camera, pts);
                };
            });
    }
}

// overlays.debugAndSelection: the object-id pick, the debug draw, the selection outline.
void SceneRenderer::BuildOverlays(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
#if WITH_EDITOR
    size_t pObjectIdReadback = gb.pLightShafts;
    if (renderer->HasPendingObjectIdPick())
    {
        // pass-flow S5: with AddPass2 the builder is attached at Add time, so the old trap this
        // `if` guarded against (a Prepare set on an index that ALIASES pTransp when there is no
        // pending pick) cannot happen — there is no second call to misplace.
        pObjectIdReadback = rg.AddPass2(RenderPass::Main_ObjectIdReadback, { gb.pLightShafts }, /*mtDeps=*/{},
            { { D.objectID.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE } },
            [renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [renderer, point](RenderGraphPassContext c) {
                    auto t = c.BeginCL();
                    SetCommandListName(t.cl, c.pass);
                    renderer->EmitPoint(t.cl, point);
                    renderer->RecordObjectIdPickReadback(t.cl);
                    c.EndCL(t);
                };
            });
    }
#else
    const size_t pObjectIdReadback = gb.pLightShafts;
#endif

    auto pDebugDraw = rg.AddPass2(RenderPass::Main_DebugDraw, { pObjectIdReadback }, /*mtDeps=*/{},
        { { D.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
          { D.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE } },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            DebugDrawSystem* const dd = renderer->GetDebugDrawSystem();
            // Tessy's cluster view draws here too; Main_ShadowCull's builder (earlier in this build) decided it.
            const bool tessyView = frame_->shadowGpu && frame_->shadowGpu->TessyViewThisFrame();
            if ((!dd || !dd->HasCommands()) && !tessyView) { return {}; } // nothing submitted this frame
            ctx.UseDeclared();
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassDebugDraw);
                Pass_DebugDraw(renderer, c, *frame_->camera, point);
            };
        });

    gb.pSelectionOutline = pDebugDraw;
#if WITH_EDITOR
    if (frame_->selectedEditorObjectCount != 0)
    {
        // pass-flow S5: the material / CB-size / handle checks the body used to make AFTER
        // declaring depth -> NPS and scene -> UAV are the builder's now.
        gb.pSelectionOutline = rg.AddPass2(RenderPass::Main_SelectionOutline, { pDebugDraw }, /*mtDeps=*/{},
            { { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!resources_.GetSelectionOutlineMaterial() ||
                    resources_.GetSelectionOutlineCBSizeBytes() == 0)
                {
                    return {};
                }
                const auto& DS = renderer->GetDeferredForFrame();
                if (DS.stencilSRV.ptr == 0 || DS.sceneUAV.ptr == 0) { return {}; }
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    Pass_SelectionOutline(renderer, c, point);
                };
            });
    }
#endif
}

// sky.debug: the sky's debug views, after the forward passes.
void SceneRenderer::BuildSkyDebug(Renderer* renderer, GraphBuild& gb)
{
    gb.pSelectionOutline = skyAtmosphere_.BuildDebug(renderer, gb.rg, frame_->settings.skyAtmosphere, *frame_->camera, frame_->settings.skyAtmosphere.aerialStartDepthMetres, gb.pSelectionOutline, gb.pSkyLuts);
}

// exposure.metering: the histogram metering of the HDR image.
void SceneRenderer::BuildExposureMetering(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // Ensure tonemapping runs after the debug draw pass so the resolved backbuffer
    // always includes any debug geometry submitted during rendering.
    // Only the unconditional outputs are declared; the tonemap source (scene or
    // DLSS output) and the backbuffer copy are handled inside the pass body.
    // CL group (step 5): the optional debug-texture draw follows tonemap on the
    // same target with no mtDeps; share one command list (Debug usually early-outs).
    // P2: metering runs on the finished scene-referred HDR image, before the tone curve consumes
    // it. Deliberately OUTSIDE the tonemap CL group: it is the group's external prereq, and the
    // group contract only allows that on the first member (see the reflection group above).
    // Scheduled unconditionally but early-outs in the body when the camera is dormant, so a
    // disabled camera costs one empty command list rather than a graph-shape change per frame.
    gb.pExposure = rg.AddPass2(RenderPass::Main_ExposureMetering, { gb.pSelectionOutline },
        /*mtDeps=*/{},
        { { D.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // The histogram's open-sky share (t1, read when traced); already in that state, its rest.
          { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            ExposurePoints pts{};
            // UNCONDITIONAL, and it has to be: the body hands `scene` to the metering read BEFORE
            // it checks whether the camera is dormant, so this happens on every frame including
            // the ones with no dispatches. Returning above it left the body performing a
            // transition the compile had never registered -- the comparator's FATAL direction,
            // "MISSING (performed, never registered) res=Deferred[N].Scene". It only reproduced on
            // a level with NO cameraExposure block at all (d_emissive_test).
            ctx.UseDeclared();
            pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;

            ExposureMetering& metering = renderer->Exposure();
            // The body needs all three materials too — checking only `enabled` + IsReady() here
            // left the two remaining points declared on a frame whose body broke out before them.
            pts.meter = frame_->cameraExposure.enabled && metering.IsReady() &&
                        resources_.GetExposureClearMaterial() &&
                        resources_.GetExposureBuildMaterial() &&
                        resources_.GetExposureSolveMaterial();
            // A dormant camera builds no grid: the tonemap must not blend last frame's (or a
            // never-written) grid in. Set again below once the real decision is made.
            exposureBilateralRan_ = false;
            if (!pts.meter)
            {
                return [this, renderer, pts](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassExposureMetering);
                    Pass_ExposureMetering(renderer, c, pts);
                };
            }
            // The histogram and exposure buffers rest at UNORDERED_ACCESS and are used at
            // UNORDERED_ACCESS, so declaring them emits no barrier -- but declaring them is what
            // makes them legal to touch at all, since an undeclared resource is an invariant
            // failure.
            ctx.Use(metering.HistogramResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(metering.ExposureResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            pts.baseLum = resources_.GetExposureBaseLumMaterial() != nullptr;
            // The bilateral grid rides the base layer's two points: written right after it, back
            // to its read state with it. Without the base layer there is no blend to feed.
            pts.bilateral = pts.baseLum && resources_.GetExposureBilateralMaterial() != nullptr;
            if (pts.baseLum)
            {
                // P3B: the base layer leaves its resting read state only for this pass...
                ctx.Use(metering.BaseLumResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                // ...beside the blur's intermediate, which rests in UNORDERED_ACCESS: declared so it
                // is legal to touch, no barrier.
                ctx.Use(metering.BaseLumBlurResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (pts.bilateral)
                {
                    ctx.Use(metering.BilateralGridResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                ctx.NextPoint();
                pts.baseLumRead = ctx.usePoint ? *ctx.usePoint : 0u;
                // ...and is back in it before the solve runs, which is why this is its OWN point.
                ctx.Use(metering.BaseLumResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (pts.bilateral)
                {
                    ctx.Use(metering.BilateralGridResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
            // The tonemap's builder runs after this one in the same serial phase and reads this
            // to decide whether the grid may be blended in (pass-flow S8: one conjunction, decided
            // where it is declared from, not re-derived in the consumer).
            exposureBilateralRan_ = pts.bilateral;
            // The dev-UI readback copies AFTER the solve, then straight back to canonical so the
            // tonemap's UAV binding needs no barrier of its own.
            ctx.NextPoint();
            pts.copySrc = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(metering.ExposureResource(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            ctx.Use(metering.HistogramResource(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            ctx.NextPoint();
            pts.restore = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(metering.ExposureResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(metering.HistogramResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassExposureMetering);
                Pass_ExposureMetering(renderer, c, pts);
            };
        });
}

// dlss.upscale: the DLSS upscale.
void SceneRenderer::BuildDlss(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // DLSS-split: the upscale is its own pass, recorded CONCURRENTLY with the tonemap's bloom and
    // tone curve rather than in front of them in one command list. Three things make that legal:
    //   * GPU order comes from SUBMISSION order, and `pDlss` is in the tonemap's PREREQS (batch
    //     order) while its mtDeps stay empty (no record-time wait) — so the two tasks run on
    //     different workers and the lists still reach the queue in the right order.
    //   * The barrier compile walks the schedule, so this pass's points compile before the
    //     tonemap's, exactly as when they shared a body.
    //   * `ranDlss` is PREDICTED (Renderer::WillEvaluateDlss) instead of being discovered inside
    //     the record — the one thing the split really costs. See DlssHandler::WillEvaluate.
    // Its prereq is the selection outline, NOT the exposure metering: the upscale does not read
    // the metered exposure, so it can start recording while metering is still being recorded.
    // The prediction itself is DecideFrame's; this only selects whether the pass exists.
    const bool willDlss = decisions_.willDlss;
    gb.pDlss = static_cast<size_t>(-1);
    if (willDlss)
    {
        gb.pDlss = rg.AddPass2(RenderPass::Main_DLSS, { gb.pSelectionOutline },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& DD = renderer->GetDeferredForFrame();
                DlssPoints pts{};
                pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
                // Inside EvaluateDLSS (DlssHandler): the three inputs plus the upscaled output.
                ctx.Use(DD.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DD.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DD.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DD.dlssOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ctx.NextPoint();
                pts.output = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DD.dlssOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, pts](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassDlss);
                    Pass_Dlss(renderer, c, pts);
                };
            });
    }
}

// post.tonemap: the tonemap, the inspector's preview, the debug texture (one CL group).
void SceneRenderer::BuildTonemap(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // The upscale's prediction, as BuildDlss read it (DecideFrame's).
    const bool willDlss = decisions_.willDlss;
    rg.BeginCLGroup();
    // The tonemap's prereqs carry BOTH the metering (its exposure input) and the upscale (its
    // colour input); neither is an mtDep, so neither makes this task wait to be recorded.
    const std::initializer_list<size_t> tonemapPrereqs = willDlss
        ? std::initializer_list<size_t>{ gb.pExposure, gb.pDlss }
        : std::initializer_list<size_t>{ gb.pExposure };
    // pass-flow S8: the last pass on the old API, and the one the plan called a counterexample.
    // It is not one any more — the DLSS split took the only mid-record discovery out of it, so
    // every remaining gate (bloom method, flares, FXAA readiness, the tonemap material, the
    // backbuffer) is frame state the builder can decide once and the body just walks.
    auto pTone = rg.AddPass2(RenderPass::Main_Tonemap, tonemapPrereqs, /*mtDeps=*/{},
        { { D.tonemap.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.fxaa.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
        [this, renderer, willDlss](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
        RenderGraphPassContext& p = ctx;
        constexpr D3D12_RESOURCE_STATES kNps = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        TonemapPoints& pts = graphPass_.tonemap; // read by the body (too big for its closure)
        pts = TonemapPoints{};
        pts.ranDlss = willDlss;
        // The body records the bloom, the FXAA and the resolve only AFTER it has a tone-curve
        // material, so every one of those points has to be gated on it too — declaring them
        // without it left five points behind a `break`.
        const bool haveTonemap = resources_.GetTonemapMaterial() != nullptr;
        pts.bloom = haveTonemap && bloom_.Active();
        // The METHOD comes from the same flag the readiness check produced. The body used to read
        // `settings.bloom.method` directly, so a frame with method=convolution but an unready
        // convolution (no baked kernel, missing FFT material) recorded the convolution against
        // declarations made for the PYRAMID — its FFT grids then went to UAV with no barrier at all.
        pts.convolution = bloom_.Convolution();
        pts.flares = bloom_.Flares();
        pts.fxaa = haveTonemap && frame_->settings.doFxaa && resources_.GetFxaaMaterial() &&
                   resources_.GetFxaaCBSizeBytes() > 0 &&
                   renderer->GetWidth() > 0 && renderer->GetHeight() > 0;
        pts.resolve = haveTonemap && renderer->GetCurrentBackbuffer() != nullptr;
        // P3B: decided by the metering builder, which ran earlier in this same serial phase.
        pts.bilateral = exposureBilateralRan_;

        p.UseDeclared(); // tonemap + fxaa -> UAV
        pts.apply = p.usePoint ? *p.usePoint : 0u;
        // P2: the exposure record is bound to the tonemap dispatch on every path. It rests at
        // UNORDERED_ACCESS and is used at UNORDERED_ACCESS, so this declares intent without
        // emitting a barrier — but an undeclared resource would be an invariant failure.
        if (ExposureMetering& metering = p.renderer->Exposure(); metering.IsReady())
        {
            p.Use(metering.ExposureResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        const auto& DTM = p.renderer->GetDeferredForFrame();
        p.NextPoint();
        pts.source = p.usePoint ? *p.usePoint : 0u;
        if (!willDlss)
        {
            // Hand the forward targets back. The transparent pass ends with depth as DEPTH_WRITE
            // and velocity as RENDER_TARGET because that is what it drew into, and with DLSS on
            // the upscale pass returns both to a read state as a side effect of consuming them.
            // With DLSS off nothing did, so the frame ended off-canonical on all three frame sets
            // -- an invariant that must not depend on which upscaler path is selected.
            p.Use(DTM.gbVelocity.Get(), kNps);
            p.Use(DTM.depth.Get(), kNps);
        }
        // The tonemap source. With the upscale split out, this is `scene` only when DLSS is not
        // running; the DLSS pass leaves `dlssOutput` shader-readable for the other case, and
        // declaring it here as well costs nothing and keeps the read legal for the compile.
        p.Use(willDlss ? DTM.dlssOutput.Get() : DTM.scene.Get(), kNps);
        // The scene BEFORE the upscaler is read here too: by the bloom's light when
        // BloomSettings::convBeforeUpscale -- the convolution's setup (DLSS flattens small glints) and
        // the ghosts and the streak of either method (DLSS rings on the sun disc's edge differently
        // every frame, and the ghosts flickered with it) -- by the sun probe (where the disc shows, its
        // visible share) and by the debug pixel probe (debugProbeSource 1).
        const BloomSettings& bloomSettings = frame_->settings.bloom;
        const bool sunProbe = bloomSettings.sunGlareIntensity > 0.0f || bloomSettings.sunRaysIntensity > 0.0f;
        if (willDlss && ((pts.bloom && bloomSettings.convBeforeUpscale) || sunProbe ||
                         (frame_->settings.debugProbeRadiusPx > 0.0f && frame_->settings.debugProbeSource == 1u)))
        {
            p.Use(DTM.scene.Get(), kNps);
        }
        // P8: the bloom pyramid, built between the upscale above and the tone curve below. Both
        // chains go to UNORDERED_ACCESS for the build and come back shader-readable -- the same
        // shape as the HZB pyramid, and for the same reason: a level reads the level above it
        // through its own UAV because this barrier layer transitions whole resources.
        if (pts.bloom)
        {
            // R3: the four bloom points are declared by the subsystem that records them, from
            // the decision it took in Decide(). It advances the cursor four times whatever those
            // decisions are — a point is a POSITION in this pass's program, so only its CONTENT
            // is gated.
            bloom_.Declare(p, pts.bloom_);
        }
        p.NextPoint();
        pts.fxaaRead = p.usePoint ? *p.usePoint : 0u;
        // `pts.fxaa` needed ALL of the material, the CB size, a non-zero output size AND the
        // setting — gating on the setting alone registered the FXAA resolve source on frames the
        // FXAA pass could not run.
        if (pts.fxaa) { p.Use(DTM.tonemap.Get(), kNps); } // FXAA input
        if (pts.resolve)
        {
            p.NextPoint();
            pts.resolveCopy = p.usePoint ? *p.usePoint : 0u;
            // The resolve reads whichever of the two actually produced this frame.
            // The backbuffer is NOT registered: it is driven from outside the graph (present
            // epilogue + RecordBindAndClear both write it with hand-rolled barriers), so the body
            // resolves it with Renderer::TransitionExplicit and the compile models only the source.
            p.Use(pts.fxaa ? DTM.fxaa.Get() : DTM.tonemap.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            p.NextPoint();
            pts.resolveBack = p.usePoint ? *p.usePoint : 0u;
            p.Use(pts.fxaa ? DTM.fxaa.Get() : DTM.tonemap.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // ...and `tonemap` with it on the FXAA path. The body has always asked for this (a
            // trailing `Transition(tonemap, UAV)`), but no point ever named it, so the request was
            // dropped and the pass left `tonemap` shader-readable instead of at its canonical UAV.
            if (pts.fxaa) { p.Use(DTM.tonemap.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
        }
        return [this, renderer](RenderGraphPassContext c) {
            CPU_SCOPE(ProfilerScopes::kPassTonemap);
            Pass_Tonemap(renderer, c, graphPass_.tonemap);
        };
    });

    // The inspector's preview. Must complete before the overlay draws ImGui, which is what will
    // sample it. The request was left during UI building, which happens before Scene::Render.
    const size_t pDebugPreview = rg.AddPass2(RenderPass::Main_DebugPreview, { pTone },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DD = renderer->GetDeferredForFrame();
            const Renderer::DebugPreviewRequest& req = renderer->DebugPreviewRequestRef();
            if (req.resource == nullptr || !resources_.GetDebugPreviewMaterial() ||
                resources_.GetDebugPreviewCBSizeBytes() == 0u || DD.debugPreviewUAV.ptr == 0)
            {
                return {};
            }
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            // The SOURCE is whatever the user picked and is deliberately NOT declared: it can be
            // any target, in any of several resting states, and the graph would have to model all
            // of them. It is transitioned explicitly from its canonical and back, the same way the
            // overlay borrows a texture for display.
            ctx.Use(DD.debugPreview.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            ctx.Use(DD.debugPreview.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            return [this, renderer, point](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassDebug);
                Pass_DebugPreview(renderer, c, point);
            };
        });
    (void)pDebugPreview;

    const DebugTexPick debugPick = PickDebugTexTarget(D, frame_->settings.debugTexTarget);
    const bool debugTexOn = frame_->settings.debugTexMode && debugPick.resource != nullptr &&
                            debugPick.srv.ptr != 0;
    // The state this target rests in, which is where the blit has to put it back. Read from the
    // registry rather than assumed, because the list spans targets with different resting states.
    const D3D12_RESOURCE_STATES debugCanon =
        debugPick.resource ? renderer->GetCanonicalState(debugPick.resource)
                           : D3D12_RESOURCE_STATE_COMMON;
    // The blit binds the backbuffer RTV/DSV and draws a triangle, so the only state it needs is the
    // one texture it samples — in a PIXEL shader, which is why it must be declared rather than
    // assumed (it used to be assumed, and got away with it because the shadow atlas happened to be
    // readable). It then puts the target BACK: the overlay's texture inspector transitions out of a
    // resource's CANONICAL state without transitioning back, so every graph pass has to leave its
    // resources where the registry says they rest.
    // pass-flow S6: the pick was already decided once above and captured into BOTH lambdas; now
    // the builder is its single home, and the two points ride with it.
    rg.AddPass2(RenderPass::Main_Debug, { pTone },
        [this, renderer, debugTexOn, debugPick, debugCanon](RenderGraphPassContext& ctx)
            -> std::function<void(RenderGraphPassContext)> {
            if (!debugTexOn) { return {}; }
            DebugBlitPoints pts{};
            pts.read = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(debugPick.resource, kSrvAll);
            ctx.NextPoint();
            pts.restore = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(debugPick.resource, debugCanon);
            return [this, renderer, debugPick, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassDebug);
                Pass_Debug(renderer, c, debugPick, pts);
            };
        });
    rg.EndCLGroup();
}
