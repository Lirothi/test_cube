// The sky's steps of the frame (architecture plan R8.2, SceneRenderer_Graph.cpp kFrameSteps): its LUTs, the capture
// and the distant light in the prologue, the sky view and the aerial volume before the clouds' trace, the sky pixel
// after the lights, its debug views. The atmosphere's passes and resources are SkyAtmosphere (rendering/lighting).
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

namespace
{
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
        render::DirectPassInputs& direct = renderer->DirectInputsToPublish(); // R4.4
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

// sky.debug: the sky's debug views, after the forward passes.
void SceneRenderer::BuildSkyDebug(Renderer* renderer, GraphBuild& gb)
{
    gb.pSelectionOutline = skyAtmosphere_.BuildDebug(renderer, gb.rg, frame_->settings.skyAtmosphere, *frame_->camera, frame_->settings.skyAtmosphere.aerialStartDepthMetres, gb.pSelectionOutline, gb.pSkyLuts);
}
