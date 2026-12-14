// R2 (docs/scene_renderer_refactor_plan.md): the lit image: AO inputs, the three light passes, the sky and the composite.
//
// Moved out of SceneRenderer.cpp VERBATIM — same class, same methods, one subject per
// file. The include block is the one the original file carries; trimming it per TU is
// deliberately NOT part of this step, because an unused include is not a defect and a
// trimmed one is a second thing to review.

#include <cmath>
#include "rendering/scene/SceneRenderer.h"
#include "shaders/shared/compose_slots.h" // R5.3: the compose pass's registers by name
#include "shaders/shared/lighting_slots.h" // the lighting pass's registers by name (architecture plan R5.3)

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <fstream>
#include <DirectXPackedVector.h> // P8C-2o: the kernel is FP16 on disk
#include <memory>
#include <utility>
#include <vector>

#include "rendering/core/RenderConstants.h"

#include "rendering/view/Camera.h"
#include "rendering/debug/DebugDraw.h"
#include "core/Helpers.h" // GetTimeSeconds (P2 adaptation delta)
#include "core/diagnostics/DiagPaths.h" // P8C-2o kernel survey verdict
#include "rendering/core/ComputeDispatch.h"
#include "rendering/core/DirectPassInputs.h" // L2: the light grid published for the direct draws
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/RenderGraph.h"
#include "rendering/core/RenderPass.h"
#include "rendering/renderables/GBufferRenderable.h" // per-slot RT materials (B3 follow-up)
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/VirtualShadowMap.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "rendering/shadows/ShadowSettings.h"
#include "ocean/OceanRenderable.h" // caustics: flipbook SRV + water level + shared clock
#include "rendering/wind/WindState.h" // W3: fold WindState into the gbuffer per-view CB
#include "core/task/TaskSystem.h"
#include "text/TextManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/containers/inl_vector.h"

// R1 (docs/scene_renderer_refactor_plan.md): the helpers every pass body uses moved to an
// INTERNAL header, verbatim, so the bodies can be split across translation units. The
// using-directive keeps every call site spelled exactly as it was.
#include "rendering/scene/SceneRenderInternal.h"
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <string>
#include <string_view>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <initializer_list>
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include "rendering/core/ExposureMetering.h"
#include "rendering/lighting/LightGrid.h"
#include "rendering/lighting/LightGridSettings.h"
#include "rendering/lighting/LightManager.h"
#include "rendering/lighting/WorldLightGrid.h" // L8: the world grid for the ray hits
#include "core/logging/Log.h"
#include <optional>
using namespace scene_internal;

// ---- Pass_Hzb + Pass_Gtao ----
void SceneRenderer::Pass_Hzb(Renderer* renderer, RenderGraphPassContext ctx, uint32_t point, bool passA)
{
    auto material = resources_.GetHzbMaterial();
    const UINT cbSize = resources_.GetHzbCBSizeBytes();
    const auto& D = renderer->GetDeferredForFrame();

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        // Occlusion plan S5: the same build twice a frame -- pass A's depth (Main_HzbA, for the
        // deferred retest) and the final depth (Main_Hzb, for everything else and next frame's
        // main cull) -- under their own scopes, so the profdump shows the second build's cost.
        const Profiler::ScopeNameKey gpuScope = passA ? ProfilerScopes::kPassHzbA : ProfilerScopes::kPassHzb;
        GPU_SCOPE(t.cl, gpuScope);
        renderer->EmitPoint(t.cl, point);

        const auto samplerDescs = std::array{ *SamplerManager::PointClamp() };
        const D3D12_GPU_DESCRIPTOR_HANDLE samplerTable =
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);

        UINT srcW = renderer->GetRenderWidth();
        UINT srcH = renderer->GetRenderHeight();
        for (UINT mip = 0; mip < D.hzbMips; ++mip)
        {
            const UINT dstW = std::max(1u, D.hzbWidth >> mip);
            const UINT dstH = std::max(1u, D.hzbHeight >> mip);

            HzbPassConstants c{};
            c.dstSize = uint2{ dstW, dstH };
            c.srcSize = uint2{ srcW, srcH };
            c.fromDepth = (mip == 0) ? 1u : 0u;
            c.writeClosest = decisions_.ssrHiz ? 1u : 0u;

            // u0/u2 are the source mips. For mip 0 the source is the depth SRV instead, but the
            // table must stay fully populated, so they are bound to mip 0 as inert placeholders.
            const D3D12_CPU_DESCRIPTOR_HANDLE srcUav =
                (mip == 0) ? D.hzbMipUAV[0] : D.hzbMipUAV[mip - 1];
            const D3D12_CPU_DESCRIPTOR_HANDLE srcUavClosest =
                (mip == 0) ? D.hzbClosestMipUAV[0] : D.hzbClosestMipUAV[mip - 1];

            RecordComputeDispatch(renderer, t.cl, material.get(), cbSize,
                [&](uint8_t* dest) { resources_.WriteHzbConstants(c, dest); },
                { D.depthSRV },
                { srcUav, D.hzbMipUAV[mip], srcUavClosest, D.hzbClosestMipUAV[mip] },
                samplerTable,
                dstW, dstH,
                D.hzb.Get()); // UAV barrier: the next level reads what this one just wrote
            if (decisions_.ssrHiz)
            {
                // Same reason, second resource: RecordComputeDispatch only barriers one.
                renderer->UAVBarrier(t.cl, D.hzbClosest.Get());
            }

            srcW = dstW;
            srcH = dstH;
        }

        // Back to shader-readable for this frame's consumers.
        renderer->EmitPoint(t.cl, point + 1u);
    }
    ctx.EndCL(t);
}

// P6B. The whole AO chain records into ONE command list: raw estimate -> bilateral denoise ->
// temporal accumulation -> edge-aware upsample. Four dispatches of ~0.03 ms each do not each
// deserve their own pass and their own command list; the stage boundaries are ordinary barrier
// points, exactly as the reflection blur ping-pongs its two dispatches inside one pass.
//
// NO EARLY RETURN AFTER BeginCL. Every gate was evaluated in the builder, which declared from the
// same decision; a body that stopped half way through would leave declared barrier points
// unemitted, and the pass after this one would read a target the compile believes was already
// transitioned. `chain` is that decision, arrived by value.
void SceneRenderer::Pass_Gtao(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
    const GtaoChain& chain)
{
    auto material = resources_.GetGtaoMaterial();
    const UINT cbSize = resources_.GetGtaoCBSizeBytes();

    const auto& D = renderer->GetDeferredForFrame();
    const auto& P = renderer->GetDeferredForPrevFrame();

    const UINT aoW = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
    const UINT aoH = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);

    GtaoPassConstants c{};
    c.view = camera.GetViewMatrix();
    c.invProj = camera.GetInvProjMatrix();
    c.aoSize = float2(static_cast<float>(aoW), static_cast<float>(aoH));
    c.invAoSize = float2(1.0f / static_cast<float>(aoW), 1.0f / static_cast<float>(aoH));
    // The engine's standard linearisation pair, same as the RT passes use.
    const float zNear = camera.GetZNear();
    const float zFar = camera.GetZFar();
    c.depthA = zNear / (zNear - zFar);
    c.depthB = (zNear * zFar) / (zFar - zNear);
    const GtaoSettings& s = frame_->settings.gtao;
    c.worldRadius = s.worldRadius;
    c.thickness = s.thickness;
    c.intensity = s.intensity;
    c.fadeStart = s.fadeStart;
    c.fadeEnd = s.fadeEnd;
    c.numAngles = s.numAngles;
    c.numSteps = s.numSteps;
    // The vertical half-FOV reciprocal turns a world radius into pixels; the shader multiplies it
    // by the AO height, so it must be the VERTICAL one whatever the aspect ratio is. The camera
    // stores the HORIZONTAL fov, so derive it through the aspect ratio.
    const float aspect = static_cast<float>(renderer->GetRenderWidth()) /
                         static_cast<float>(std::max(1u, renderer->GetRenderHeight()));
    const float tanHalfV = std::tan(camera.GetHFov() * 0.5f) / std::max(aspect, 1e-4f);
    c.invTanHalfFovY = 1.0f / std::max(tanHalfV, 1e-4f);
    // Rotates the sampling directions frame to frame, which is what gives the temporal step
    // something to average instead of a fixed pattern. Committed in the builder.
    c.frameIndex = chain.frameIndex;
    c.useGBufferNormal = s.useGBufferNormal ? 1u : 0u;
    // P6C: only walk the pyramid if one was actually built this frame.
    c.useHzb = (s.useHzb && D.hzbMips > 0u) ? 1u : 0u;
    c.hzbMipBias = s.hzbMipBias;
    c.hzbMipCount = std::max(1u, D.hzbMips);
    // P16.4: the medium radius for the sky-fill channel. The kernel treats `skyRadius <=
    // worldRadius` as OFF and copies the contact answer into both channels, so the settings value
    // passes through untouched and one comparison in the shader is the whole gate.
    c.skyRadius = s.skyRadius;
    c.skyMipBias = s.skyMipBias;
    c.skyIntensity = s.skyIntensity; // 0 = the kernel's sky walk is a dead branch (exact no-op)

    // Shared by all three filter kernels; only the sizes and the stage's own field differ.
    GtaoFilterConstants f{};
    f.aoSize = c.aoSize;
    f.invAoSize = c.invAoSize;
    f.outSize = c.aoSize;
    f.invOutSize = c.invAoSize;
    f.depthA = c.depthA;
    f.depthB = c.depthB;
    f.planeTolerance = std::max(s.filterPlaneTolerance, 1e-4f);
    f.blendWeight = std::clamp(s.temporalBlendWeight, 0.0f, 1.0f);
    f.upsampleTolerance = std::max(s.upsampleTolerance, 1e-4f);
    f.historyValid = chain.historyValid ? 1u : 0u;
    f.filterRadius = std::min(s.filterRadius, 4u);
    f.temporalClampRange = std::clamp(s.temporalClampRange, 0.0f, 1.0f);

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGtao);
        const auto samplerDescs = std::array{ *SamplerManager::PointClamp(), *SamplerManager::LinearClamp() };
        const D3D12_GPU_DESCRIPTOR_HANDLE samplerTable =
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);

        // 1. raw horizon-search AO.
        renderer->EmitPoint(t.cl, chain.pointRaw);
        RecordComputeDispatch(renderer, t.cl, material.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteGtaoConstants(c, dest); },
            { D.depthSRV, D.gbSRV[1], D.hzbSRV },
            { D.gtaoUAV },
            samplerTable,
            aoW, aoH,
            D.gtao.Get());

        // The stage that produced what comes next. Kept as one variable so the record order and
        // the builder's declaration order cannot disagree about which target is being read.
        D3D12_CPU_DESCRIPTOR_HANDLE srcSRV = D.gtaoSRV;

        // 2. bilateral denoise.
        if (chain.denoise)
        {
            renderer->EmitPoint(t.cl, chain.pointDenoise);
            RecordComputeDispatch(renderer, t.cl, resources_.GetGtaoFilterMaterial().get(),
                resources_.GetGtaoFilterCBSizeBytes(),
                [&](uint8_t* dest) { resources_.WriteGtaoFilterConstants(f, dest); },
                { srcSRV, D.depthSRV, D.gbSRV[1] },
                { D.gtaoFilteredUAV },
                samplerTable,
                aoW, aoH,
                D.gtaoFiltered.Get());
            srcSRV = D.gtaoFilteredSRV;
        }

        // 3. temporal accumulation against the previous frame's result.
        if (chain.temporal)
        {
            renderer->EmitPoint(t.cl, chain.pointTemporal);
            RecordComputeDispatch(renderer, t.cl, resources_.GetGtaoTemporalMaterial().get(),
                resources_.GetGtaoTemporalCBSizeBytes(),
                [&](uint8_t* dest) { resources_.WriteGtaoTemporalConstants(f, dest); },
                { srcSRV, P.gtaoHistorySRV, D.gbSRV[3] },
                { D.gtaoHistoryUAV },
                samplerTable,
                aoW, aoH,
                D.gtaoHistory.Get());
            srcSRV = D.gtaoHistorySRV;
        }

        // 4. edge-aware upsample to the render resolution. Runs unconditionally: whatever the
        // chain produced, the consumers (P6B item 7) sample one target at one resolution.
        renderer->EmitPoint(t.cl, chain.pointUpsample);
        f.outSize = float2(static_cast<float>(renderer->GetRenderWidth()),
                           static_cast<float>(renderer->GetRenderHeight()));
        f.invOutSize = float2(1.0f / std::max(f.outSize.x, 1.0f), 1.0f / std::max(f.outSize.y, 1.0f));
        RecordComputeDispatch(renderer, t.cl, resources_.GetGtaoUpsampleMaterial().get(),
            resources_.GetGtaoUpsampleCBSizeBytes(),
            [&](uint8_t* dest) { resources_.WriteGtaoUpsampleConstants(f, dest); },
            { srcSRV, D.depthSRV },
            { D.gtaoUpsampledUAV },
            samplerTable,
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.gtaoUpsampled.Get());

        // Back to the resting state the rest of the engine assumes for it.
        renderer->EmitPoint(t.cl, chain.pointRestore);
    }
    ctx.EndCL(t);
}

// ---- Pass_Lighting + Pass_SpotLights + Pass_PointLights + Pass_Skybox ----
// The lighting pass's per-frame constants, shared with the volumetric fog's scatter pass (its b0
// is the same cbuffer, lighting_cb.hlsli): filled here once per consumer so the sun's shadow is
// sampled from identical values in both. Moved out of Pass_Lighting verbatim.
void SceneRenderer::FillLightingConstants(Renderer* renderer, const Camera& camera, LightingPassConstants& constants,
                                          D3D12_CPU_DESCRIPTOR_HANDLE& causticsSrv, bool& vsmDir) const
{
    const DirectionalLight& dirLight = *frame_->dirLight;
    constants = LightingPassConstants{};
    const mat4& view = camera.GetViewMatrix();
    const mat4& invView = camera.GetInvViewMatrix();
    const mat4& invProj = camera.GetInvProjMatrix();
    const float3 camDir = camera.GetDirection();
    constants.sunDir = dirLight.GetDirection();
    constants.ambient = dirLight.GetAmbient();
    // P4: the sun intensity rides in the colour. lighting_cs multiplies BOTH its fill term
    // (`ambient * lightRgb`) and its direct term by this, which is exactly how the legacy
    // trailing `* exposure` behaved -- hence the migration leaves `ambient` untouched.
    constants.lightRgb = dirLight.GetEffectiveColor();
    constants.ambientRgb = dirLight.GetEffectiveAmbientColor();
    // F8: a real sky fill whenever this level's sky brought prefiltered derivatives with it.
    const Skybox* iblSky = frame_->skybox;
    constants.skyIrradianceEnabled = (iblSky && iblSky->HasIbl()) ? 1u : 0u;
    // Sky intensity (how bright this sky is) times the fill strength (how much of it the
    // diffuse response takes). Two different questions, so two fields.
    // P6B items 6-7. The pass writes gtaoUpsampled only when it runs, so `enabled` gates the
    // read rather than relying on the target holding 1.
    constants.gtaoEnabled = frame_->settings.gtao.enabled ? 1u : 0u;
    constants.gtaoStrength = std::clamp(frame_->settings.gtao.strength, 0.0f, 1.0f);
    constants.skyIrradianceScale =
        (iblSky ? iblSky->GetExposure() : 1.0f) * dirLight.GetSkyFillIntensity();
    // P16.12: the other half of the fill -- what comes back UP off the ground. The shader
    // treats a zero here as "term off", so a level that wants none writes zero rather than
    // needing a second boolean.
    constants.groundAlbedoRgb = dirLight.GetGroundAlbedo();
    constants.foliageBackSky = frame_->settings.foliageBackSky ? 1.0f : 0.0f;
    constants.foliageTransmissionUe = frame_->settings.foliageTransmissionUe ? 1.0f : 0.0f;
    constants.roughDiffuse = frame_->settings.roughDiffuse ? 1.0f : 0.0f;
    constants.bumpShadowing = frame_->settings.bumpShadowing ? 1.0f : 0.0f;
    // The sky's indirect SPECULAR, moved out of compose so the screen-space reflection pass
    // (which samples this target) sees a metal with its environment on it. These three MUST
    // match compose's own values exactly -- one pass adds the term, the other subtracts the
    // part a reflection replaced, and they only cancel while both agree.
    constants.enableSkySpecular =
        frame_->settings.reflectionSource != ReflectionSource::None ? 1u : 0u;
    constants.skySpecMipCount = (iblSky && iblSky->HasIbl()) ? iblSky->GetSpecMips() : 0u;
    constants.skyboxIntensity = iblSky ? iblSky->GetExposure() : 1.0f;
    constants.exposure = dirLight.GetExposure();
    constants.camPos = camera.GetPosition();
    constants.camDir = camDir;
    constants.invView = invView;
    constants.invProj = invProj;
    const SceneFrameData::CascadeData& cascades = frame_->cascades;
    for (size_t i = 0; i < constants.lightViewProj.size(); ++i)
    {
        constants.lightViewProj[i] = cascades.lightView[i] * cascades.lightProj[i];
        constants.cascadeScaleBias[i] = float4(cascades.atlasScale[i].x, cascades.atlasScale[i].y, cascades.atlasBias[i].x, cascades.atlasBias[i].y);
    }
    constants.cascadeSplits = float4(cascades.splitsVS[0], cascades.splitsVS[1], cascades.splitsVS[2], cascades.splitsVS[3]);
    const float shadowRes = static_cast<float>(renderer->GetDeferredForFrame().shadowRes);
    constants.shadowAtlasSize = float2(shadowRes, shadowRes);
    constants.shadowBiasNDC = float4(cascades.depthBiasNDC[0], cascades.depthBiasNDC[1], cascades.depthBiasNDC[2], cascades.depthBiasNDC[3]);
    constants.cascadeTexelWS = float4(cascades.cascadeTexelWS[0], cascades.cascadeTexelWS[1], cascades.cascadeTexelWS[2], cascades.cascadeTexelWS[3]);
    // S15: in SDSM the six cascade fields just written are the CPU's Legacy fit and are WRONG --
    // the shader overwrites them from the partition buffer. Non-zero here is the only thing that
    // makes it do so, so it is also the switch: SDSM is decided once, in DecideFrame, and read here.
    // Not under a closed deck (FrameDecisions::sunShadowsOff): no analyze wrote the partitions this
    // frame -- possibly none ever has, if the level opened overcast -- so even the cascade debug
    // tint, the one read the lightRgb == 0 branch does not skip, stays on the CPU's finite fit.
    // Plan S: the RT sky visibility -- applied when its pass was registered this frame (the body
    // writes the target on every path), with the settings' strengths. compose takes the same values.
    constants.skyVisParams = SkyVisShaderParams();
    // Plan D: the GI probe volumes -- where each stands and whether lighting adds its bounce this frame.
    FillGiShaderParams(0u, constants.ddgiBase.data(), constants.ddgiParams);
    FillGiShaderParams(1u, constants.ddgiFarBase.data(), constants.ddgiFarParams);
    constants.csmSdsmPartitions = decisions_.sdsmActive && frame_->sdsm && !decisions_.sunShadowsOff
        ? std::min<std::uint32_t>(frame_->sdsm->FrameParams().partitions, render::sdsm::kMaxPartitions)
        : 0u;
    const float width = static_cast<float>(std::max(renderer->GetRenderWidth(), 1u));
    const float height = static_cast<float>(std::max(renderer->GetRenderHeight(), 1u));
    constants.screenSize = float2(width, height);
    constants.invScreenSize = float2(width > 0.f ? (1.0f / width) : 0.0f, height > 0.f ? (1.0f / height) : 0.0f);
    constants.sunMetalSpec = frame_->settings.sunMetalSpecInfluence;
    constants.sunAngularSize = frame_->dirLight ? frame_->dirLight->GetSunHalfApexRadians() : 0.0f;
    constants.sunSoftRadius = frame_->dirLight ? frame_->dirLight->GetSoftSourceRadius() : 0.0f;
    constants.sunTerminator = static_cast<float>(frame_->settings.sunGeometricTerminator);
    constants.terminatorOffset = frame_->settings.terminatorOffset;
    // The light target is pre-exposed (lighting_cb.hlsli lightPreExposure); 1 when pre-exposure is off.
    constants.lightPreExposure = render::g_preExposure;

    // Underwater caustics. Everything comes from the ocean: no water in the level means the
    // whole block stays zeroed and the shader skips it (causticsTint.w == 0).
    causticsSrv = {};
    if (frame_->ocean)
    {
        if (const OceanSimulation* oceanSim = frame_->ocean->GetSimulation())
        {
            const OceanRenderConfig& oc = oceanSim->GetRenderConfig();
            causticsSrv = frame_->ocean->GetCausticsSrvCPU();
            if (oc.causticsEnabled && oc.causticsIntensity > 0.0f && causticsSrv.ptr != 0)
            {
                // World metres covered by one screen pixel at one metre of view depth; the
                // shader turns it into a mip level so distant caustics stop aliasing. Pixels
                // are square, so the horizontal FOV over the render width gives both axes.
                const float pixelWorldScale = width > 0.0f
                    ? (2.0f * std::tan(0.5f * camera.GetHFov()) / width)
                    : 0.0f;
                constants.causticsTint =
                    float4(oc.causticsTint.x, oc.causticsTint.y, oc.causticsTint.z, 1.0f);
                constants.causticsParams0 = float4(oc.causticsIntensity, oc.causticsScale,
                    oc.causticsSpeed, frame_->ocean->GetRenderWaterLevel());
                constants.causticsParams1 = float4(oc.causticsDepthFade, oc.causticsSurfaceFade,
                    oc.causticsUpFacing, oc.causticsBias);
                constants.causticsParams2 = float4(oc.causticsDispersion, oc.causticsLayerBlend,
                    frame_->ocean->GetRenderElapsedTime(), pixelWorldScale);
                constants.causticsAtlasLayout = frame_->ocean->GetCausticsAtlasLayout();
                constants.causticsFrameSize = frame_->ocean->GetCausticsFrameSize();
            }
        }
    }

    // Step 24f: sample directional shadows from the VSM clipmap in VSM mode (else CSM cascades).
    // t6/t7 bind valid dummy SRVs when VSM isn't resident (Legacy) — useVsm=0 never samples them.
    vsmDir = render::VsmActive() && frame_->vsm && frame_->vsm->IsAllocated() &&
                        frame_->vsm->PageTableSrv().ptr != 0 && frame_->vsm->PagePoolSrv().ptr != 0;
    constants.useVsm = vsmDir ? 1u : 0u;
    // S0.3: cascade-tint debug. Forced off whenever the clipmap is the shadow source — the
    // tint visualizes CSM cascades, which that path does not sample.
    constants.csmDebugMode = vsmDir ? 0u : static_cast<uint32_t>(render::g_csmDebugMode);
    {
        // UE maps the artist's 0..1 Shadow Filter Sharpen to shader units as x*7+1 (see
        // ShadowRendering.h:1299). Done on the CPU, once, exactly as they do it.
        const CascadeShadowConfig* cfg = frame_->cascadeConfig;
        constants.csmFilterMode = cfg ? cfg->filterMode : 1u; // 0 box, 1 = 4x4 tent, 2 = 6x6 tent
        // S10: splitsVS[4] cannot ride cascadeSplits (that float4 is splits 0..3), so the last
        // cascade's far plane travels here -- without it c3 has no slice length to fade over.
        constants.csmFadeParams = float4(cascades.splitsVS[kCascades],
                                         cfg ? cfg->blendFraction : 0.1f,
                                         cfg ? cfg->distanceFadeFraction : 0.1f, 0.0f);
        constants.csmFilterParams = cfg
            ? float4(cfg->csmReceiverBias, cfg->shadowFilterSharpen * 7.0f + 1.0f,
                     cfg->pcfOverBlurCorrection ? 1.0f : 0.0f, cfg->normalBiasInTexels)
            : float4(0.9f, 1.0f, 1.0f, 1.0f);
    }
    // Both of these are NDC values that mean a WORLD distance, so both must be divided by the
    // level's depth range -- see vsm::ClipmapRangeMultiple(). `vsmDepthBias` is authored against
    // the historical range and resolution (vsm::ClipmapDepthBiasNdc); the floor is authored in TEXELS
    // and converted with the same multiple.
    // Leaving a hardcoded 6 here is what made ZRangeScale 10 -> 50 detach shadows from casters.
    const float clipRangeMul = vsm::ClipmapRangeMultiple();
    constants.vsmDepthBias = vsm::ClipmapDepthBiasNdc();
    constants.clipmapDepthBiasDecay = vsm::g_clipmapDepthBiasDecay;
    constants.clipmapDepthBiasFloorNdc =
        vsm::g_clipmapDepthBiasFloorTexels / (clipRangeMul * (float)vsm::kClipmapVirtualRes);
    constants.clipmapFirstLevel = static_cast<float>(vsm::g_clipmapFirstLevel);
    // P16.16: UE divide their CVar by 1000 before it reaches the shader
    // (GetNormalBiasForShader, VirtualShadowMapArray.cpp:561). Same here, so the authored
    // number stays directly comparable to `r.Shadow.Virtual.NormalBias`.
    constants.clipmapNormalBias = vsm::g_clipmapNormalBias * 0.001f;
    // SMRT (docs/vsm_smrt_plan.md). rayCount 0 = the single-tap path, bit-for-bit unchanged.
    constants.smrtRayCount = vsm::g_smrtRayCount;
    constants.smrtSamplesPerRay = vsm::g_smrtSamplesPerRay;
    constants.smrtRayLengthScale = vsm::g_smrtRayLengthScale;
    constants.smrtExtrapolateMaxSlope = vsm::g_smrtExtrapolateMaxSlope;
    // Degrees of full ANGLE -> sin of the angular RADIUS, which is what the shader jitters by.
    constants.smrtSourceRadius =
        std::sin(0.5f * vsm::g_smrtSourceAngleDeg * 3.14159265f / 180.0f);
    constants.smrtTexelDitherScale = vsm::g_smrtTexelDitherScale;
    constants.smrtClipResBias = vsm::g_clipmapFrameBias;
    // 0 is the reserved "no temporal rotation" value, so the phase runs 1..64.
    constants.smrtFrameIndex = frame_->smrtFrameIndex;
    constants.smrtAdaptiveRayCount = vsm::g_smrtAdaptiveRayCount;
    // Plan C3: the cloud shadow map, on the frames it was built; both consumers of this fill (the
    // lighting pass and the fog's scatter) multiply it into the sun through the same helper.
    if (volumetricCloud_.ShadowBuilt())
    {
        constants.cloudShadowViewProj = volumetricCloud_.ShadowViewProj();
        // z: how much of it the SURFACES take (ShadowSurfaceStrength, 0 toward the horizon); the fog keeps all of it.
        constants.cloudShadowParams = float4(1.0f, volumetricCloud_.ShadowFarDepthKm(), volumetricCloud_.ShadowSurfaceStrength(), 0.0f);
    }
    constants.smrtScreenRayLength = vsm::g_smrtScreenRayLength;
    constants.smrtScreenRaySamples = vsm::g_smrtScreenRaySamples;
    // World -> clip for the screen-space ray. The CB carries only the inverses today, and
    // inverting them back in the shader would cost a matrix inverse per pixel.
    constants.viewProj = camera.GetViewMatrix() * camera.GetProjMatrix();
    constants.projMatrix = camera.GetProjMatrix();
    // The master switch folds into the length: 0 means the shader takes no samples at all,
    // so "off" costs literally nothing rather than costing a branch per pixel.
    constants.contactShadowLength = render::contact::g_enabled ? render::contact::g_length : 0.0f;
    constants.contactShadowLengthInWS = render::contact::g_lengthInWorldSpace ? 1u : 0u;
    constants.contactShadowNormalOffset = render::contact::g_normalOffsetFrac;
    constants.contactShadowGrazingFade = render::contact::g_grazingFadeNdotL;
    constants.contactShadowMinDist = render::contact::g_minDistanceM;
    constants.contactShadowMaxDist = render::contact::g_maxDistanceM;
    constants.contactShadowFadeBand = render::contact::g_fadeBandM;
    constants.contactShadowThickness = render::contact::g_maxThicknessFrac;
    // UE's StateFrameIndexMod8, +1 so that 0 stays the "static dither" sentinel.
    constants.contactShadowFrameId = render::contact::g_temporalDither
        ? static_cast<std::uint32_t>((renderer->GetTotalFrameNumber() & 7ull) + 1ull)
        : 0u;
    constants.contactShadowIntensity = render::contact::g_intensity;
    constants.contactShadowSteps = render::contact::g_steps;
    if (frame_->clipmapViews)
    {
        for (size_t i = 0; i < constants.clipmapViewProj.size() && i < frame_->clipmapViews->size(); ++i)
        {
            const SceneView& cv = (*frame_->clipmapViews)[i];
            constants.clipmapViewProj[i] = cv.view * cv.proj;
        }
        // P16.16: the receiver-plane transform, built from level 0. The gradient the shader
        // takes from it is a ratio in which the level's extent cancels, so one matrix serves
        // every level -- same construction as UE's CalcTranslatedWorldToShadowUVNormalMatrix.
        constants.clipmapUvNormal = vsm::CalcClipmapUvNormalMatrix(constants.clipmapViewProj[0]);
    }
}

// ---- Volumetric fog (docs/volumetric_fog_sky_clouds_ssgi_plan.md, part A) ----
namespace
{
// FogGridZParams / FogVolumeNear live in SceneRenderInternal.h (plan A5: every consumer shares them).

// UE's Halton (VolumetricFog.cpp:196-207 uses it with bases 2, 3, 5 over FrameNumber & 1023).
float FogHalton(uint32_t index, uint32_t base)
{
    float result = 0.0f;
    float f = 1.0f;
    while (index > 0u)
    {
        f /= static_cast<float>(base);
        result += f * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}
} // namespace

// Two dispatches under three declared points (see the Main_VolumetricFog builder): the per-cell
// lighting (sun through its shadow map, the sky's irradiance, HG phase; blended with the previous
// slot's volume when the history is valid) into `fogScatter`, then the front-to-back integration
// into `fogIntegrated`, which compose samples by view depth.
//
// NO EARLY RETURN AFTER BeginCL: every gate ran in DecideFrame, which is what registered the pass.
void SceneRenderer::Pass_VolumetricFog(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
                                       const FogPoints& pts)
{
    auto scatterMaterial = resources_.GetFogScatterMaterial();
    auto integrateMaterial = resources_.GetFogIntegrateMaterial();
    const UINT lightingCbSize = resources_.GetLightingCBSizeBytes();
    const UINT scatterCbSize = resources_.GetFogScatterCBSizeBytes();
    const UINT integrateCbSize = resources_.GetFogIntegrateCBSizeBytes();
    const auto& D = renderer->GetDeferredForFrame();
    const auto& P = renderer->GetDeferredForPrevFrame();
    const HeightFogSettings& a = frame_->settings.heightFog;

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassVolumetricFog);
        renderer->EmitPoint(t.cl, pts.scatter);

        // b0: the lighting cbuffer, from the SAME fill the lighting pass uses, so the sun's shadow
        // is sampled from identical constants (clipmap matrices, biases, cascade splits).
        LightingPassConstants lighting{};
        D3D12_CPU_DESCRIPTOR_HANDLE causticsSrv{};
        bool vsmDir = false;
        FillLightingConstants(renderer, camera, lighting, causticsSrv, vsmDir);

        // b1: the fog's own constants.
        FogPassConstants fc{};
        fc.gridZParams = float3(decisions_.fogVolumeZParams.x, decisions_.fogVolumeZParams.y, decisions_.fogVolumeZParams.z);
        // UE: 1 / max(VolumetricFogNearFadeInDistance, tiny); the component's default distance is 0,
        // so the fade is over before the first slice ends (a hard start at the volume's near).
        fc.nearFadeInInv = 1.0f / std::max(a.volumetricNearFadeInDistance, 0.00001f);
        fc.gridSize[0] = D.fogGridWidth;
        fc.gridSize[1] = D.fogGridHeight;
        fc.gridSize[2] = D.fogGridDepth;
        fc.flags = (decisions_.fogHistoryValid ? 1u : 0u) | (decisions_.fogConservativeDepth ? 4u : 0u) | (a.temporal ? 8u : 0u) |
                   (decisions_.fogDepthConstraint ? 32u : 0u);
        if (skyAtmosphere_.DistantActive()) fc.flags |= 16u;
        fc.misc[0] = decisions_.fogHzbMip; // furthest HZB mip whose texel is one cell (base = half res)
        fc.misc[1] = 4u; // UE HistoryMissSupersampleCount
        fc.misc[2] = static_cast<uint32_t>(renderer->GetTotalFrameNumber() & 1023ull);
        fc.misc[3] = static_cast<uint32_t>(std::clamp(a.samplesPerCell, 1, 4)); // every-frame samples per cell
        // A4: the local lights, from the light passes' own buffers (filled in EnsureFrameResources).
        const bool localVsm = render::VsmActive() && frame_->vsm && frame_->vsm->IsAllocated() &&
                              frame_->vsm->PageTableSrv().ptr != 0 && frame_->vsm->PagePoolSrv().ptr != 0;
        const UINT frameIdx = renderer->GetCurrentFrameIndex();
        D3D12_CPU_DESCRIPTOR_HANDLE spotBufferSrv = renderer->VsmDummyBufferSrv();
        D3D12_CPU_DESCRIPTOR_HANDLE pointBufferSrv = renderer->VsmDummyBufferSrv();
        if (decisions_.fogLocalLights && frame_->lightManager)
        {
            LightManager& lm = *frame_->lightManager;
            const size_t spots = lm.GetSpotLightCount();
            const size_t points = lm.PointLights().size();
            const D3D12_CPU_DESCRIPTOR_HANDLE sSrv = spots > 0 ? lm.GetSpotLightSrv(frameIdx) : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const D3D12_CPU_DESCRIPTOR_HANDLE pSrv = points > 0 ? lm.GetPointLightSrv(frameIdx) : D3D12_CPU_DESCRIPTOR_HANDLE{};
            fc.local[0] = (spots > 0 && sSrv.ptr != 0) ? static_cast<uint32_t>(spots) : 0u;
            fc.local[1] = (points > 0 && pSrv.ptr != 0) ? static_cast<uint32_t>(points) : 0u;
            fc.local[2] = localVsm ? 1u : 0u;
            if (fc.local[0]) { spotBufferSrv = sSrv; }
            if (fc.local[1]) { pointBufferSrv = pSrv; }
        }
        fc.localParams = float4(std::max(a.localLightScatter, 0.0f),
                                1.0f / static_cast<float>(std::max(D.spotShadowRes, 1u)),
                                1.0f / static_cast<float>(std::max(D.pointShadowRes, 1u)), vsm::LocalRefDist());
        // The air's sky visibility (FogSkyVisibility): rays per cell sample while the TLAS of this frame is there.
        const D3D12_CPU_DESCRIPTOR_HANDLE fogTlasSrv = decisions_.fogSkyVis ? rtAs_.Manager().TlasSrvCpu(frameIdx)
                                                                            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const bool fogTracesSky = fogTlasSrv.ptr != 0 && rtAs_.Manager().TlasInstanceCount(frameIdx) != 0;
        fc.local[3] = fogTracesSky ? std::min(frame_->settings.skyVisFogRays, 8u) : 0u;
        fc.localParams2 = float4(std::max(a.localSoftFading, 0.0f), std::max(a.localDistanceBias, 0.0f),
                                 std::max(frame_->settings.skyVisMaxDistance, 0.5f), 0.0f);
        fc.depthParams = float4(std::max(frame_->settings.fogDepthOffset, 0.0f), std::max(frame_->settings.fogDepthThreshold, 0.0f),
                                static_cast<float>(frame_->settings.rtMeshOpacity), 0.0f);
        // SDSM's boxes hold the surfaces, not the air before them, and VSM's pages lie under the surfaces: a cell outside
        // every partition, or in no resident page, traces the sun on the TLAS the sky visibility already binds
        // (fog_scatter_cs.hlsl FogSunShadow).
        if ((decisions_.sdsmActive || vsmDir) && fogTracesSky && frame_->settings.fogSunRtFallback) { fc.flags |= 64u; }
        // Row-vector convention (mul(v, M)): clip.z = z * _33 + _43, clip.w = z * _34 + _44.
        const mat4& projNoJitter = camera.GetProjMatrixNoJitter();
        fc.projZ = float4(projNoJitter.m._33, projNoJitter.m._43, projNoJitter.m._34, projNoJitter.m._44);
        fc.invViewProjNoJitter = camera.GetInvProjMatrixNoJitter() * camera.GetInvViewMatrix();
        fc.prevViewProjNoJitter = camera.GetPrevViewProjMatrixNoJitter();
        // UE VolumetricFogTemporalRandom: the cell centre unless jitter AND reprojection are on --
        // a jittered sample with nothing to accumulate into is just noise.
        if (a.temporal && decisions_.fogHistoryValid)
        {
            const uint32_t f = static_cast<uint32_t>(renderer->GetTotalFrameNumber() & 1023ull);
            // The jitter knob only removes the offset; the history weight stays (UE Jitter cvar).
            fc.jitter = a.jitter
                ? float4(FogHalton(f, 2u), FogHalton(f, 3u), FogHalton(f, 5u), std::clamp(a.historyWeight, 0.0f, 0.99f))
                : float4(0.5f, 0.5f, 0.5f, std::clamp(a.historyWeight, 0.0f, 0.99f));
            if (a.jitter) { fc.flags |= 2u; }
        }
        else
        {
            fc.jitter = float4(0.5f, 0.5f, 0.5f, 0.0f);
        }
        const HeightFogPacked packed = PackHeightFog(a, frame_->dirLight != nullptr,
            frame_->dirLight ? frame_->dirLight->GetOuterSpaceLuminance() : 0.0f);
        fc.medium0 = packed.params0; // density, height falloff, reference height, start distance
        fc.medium1 = float4(std::clamp(a.albedo, 0.0f, 1.0f), std::max(a.extinctionScale, 0.0f),
                            std::clamp(a.phaseG, -0.99f, 0.99f), std::max(a.sunScatter, 0.0f));
        fc.medium2 = float4(std::max(a.skyScatter, 0.0f), preExposure_,
                            prevPreExposure_ > 0.0f ? 1.0f / prevPreExposure_ : 1.0f, a.volumetricDistance);

        {
            GPU_SCOPE(t.cl, ProfilerScopes::kFogScatter);
            // Manual bind + dispatch: the scatter runs 4x4x4 groups over a 3D grid, a shape
            // RecordComputeDispatch (8x8x1) cannot express.
            auto h = renderer->GetRenderContextPool()->Acquire();
            RenderContext& rc = h.ref();
            {
                auto cb = renderer->GetFrameResource()->AllocDynamic(lightingCbSize, render::kConstantBufferAlignment);
                resources_.WriteLightingConstants(lighting, static_cast<uint8_t*>(cb.cpu));
                rc.cbv[0] = cb.gpu;
            }
            {
                auto cb = renderer->GetFrameResource()->AllocDynamic(scatterCbSize, render::kConstantBufferAlignment);
                resources_.WriteFogScatterConstants(fc, static_cast<uint8_t*>(cb.cpu));
                rc.cbv[1] = cb.gpu;
            }
            // t0 atlas, t1/t2 VSM table + pool (dummies in Legacy: useVsm = 0 never samples them),
            // t3 sky irradiance (dummy without IBL: skyIrradianceEnabled = 0), t4 the history.
            rc.srvTable[0] = renderer->StageSrvUavTable({
                // t0: moments instead of depth under EVSM -- see Pass_Lighting.
                (decisions_.sdsmEvsm && frame_->sdsm) ? frame_->sdsm->MomentsSrv() : D.shadowSRV,
                vsmDir ? frame_->vsm->PageTableSrv() : renderer->VsmDummyBufferSrv(),
                vsmDir ? frame_->vsm->PagePoolSrv() : renderer->VsmDummyTexSrv(),
                (frame_->skybox && frame_->skybox->HasIbl()) ? frame_->skybox->IrradianceSrv()
                                                             : renderer->VsmDummyTexSrv(),
                P.fogScatterSRV,
                // t5/t6: the furthest pyramids (A3 conservative depth; t5's mip 0 the depth constraint); dummies when off.
                (decisions_.fogConservativeDepth || decisions_.fogDepthConstraint) ? D.hzbSRV : renderer->VsmDummyTexSrv(),
                decisions_.fogConservativeDepth ? P.hzbSRV : renderer->VsmDummyTexSrv(),
                // t7..t10 (A4): the light buffers and the Legacy atlases; dummies keep the VOLATILE
                // range populated when there are none / in VSM mode (never sampled then).
                spotBufferSrv,
                pointBufferSrv,
                (fc.local[0] && !localVsm && D.spotShadowSRV.ptr != 0) ? D.spotShadowSRV : renderer->VsmDummyTexSrv(),
                (fc.local[1] && !localVsm && D.pointShadowSRV.ptr != 0) ? D.pointShadowSRV : renderer->VsmDummyTexSrv(),
                skyAtmosphere_.DistantActive() ? skyAtmosphere_.DistantSrv() : renderer->VsmDummyTexSrv(),
                // t12: plan C3 cloud shadow map (gated by the lighting cbuffer's cloudShadowParams.x).
                volumetricCloud_.ShadowBuilt() ? volumetricCloud_.ShadowSrv() : renderer->VsmDummyTexSrv(),
                // t13: S15 SDSM partitions -- the fog samples the sun through the same helper.
                (frame_->sdsm && frame_->sdsm->PartitionSrv().ptr != 0)
                    ? frame_->sdsm->PartitionSrv()
                    : renderer->VsmDummyBufferSrv(),
                // t14: plan S7, the local shadow cache pool (a light with a negative atlas page reads there).
                (!localVsm && (fc.local[0] || fc.local[1])) ? LocalShadowPoolSrv(renderer->VsmDummyTexSrv())
                                                            : renderer->VsmDummyTexSrv(),
                // t15: the TLAS for the sky visibility; a placeholder (never traced) while fogLocal.w is 0.
                fogTracesSky ? fogTlasSrv : renderer->VsmDummyBufferSrv() }).gpu;
            rc.uavTable[0] = renderer->StageSrvUavTable({ D.fogScatterUAV }).gpu;
            const auto samplerDescs = std::array{ *SamplerManager::PointClamp(),
                                                  *SamplerManager::ComparisonLinearClamp(),
                                                  *SamplerManager::LinearWrap(),
                                                  *SamplerManager::LinearClamp() };
            rc.samplerTable[0] = renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);
            scatterMaterial->Bind(t.cl, rc);
            const UINT gx = (D.fogGridWidth + 3u) / 4u;
            const UINT gy = (D.fogGridHeight + 3u) / 4u;
            const UINT gz = (D.fogGridDepth + 3u) / 4u;
            if (gx > 0u && gy > 0u && gz > 0u)
            {
                t.cl->Dispatch(gx, gy, gz);
            }
        }

        renderer->EmitPoint(t.cl, pts.integrate); // scatter UAV -> NPS, integrated -> UAV
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kFogIntegrate);
            const auto samplerDescs = std::array{ *SamplerManager::PointClamp() };
            RecordComputeDispatch(renderer, t.cl, integrateMaterial.get(), integrateCbSize,
                [&](uint8_t* dest) { resources_.WriteFogIntegrateConstants(fc, dest); },
                { D.fogScatterSRV },
                { D.fogIntegratedUAV },
                renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
                D.fogGridWidth, D.fogGridHeight);
        }
        renderer->EmitPoint(t.cl, pts.restore); // integrated -> NPS for compose
    }
    ctx.EndCL(t);
}

// Plan A7 -- UE's RenderLightShaftBloom / AddLightShaftSetupPass (LightShaftRendering.cpp): the masked
// downsample into A, the temporal blend into the history (UE's TAA of the mask), three radial blurs
// history -> B -> A -> B, the additive apply into scene colour. Six dispatches under the six points the
// Main_LightShafts builder declared; the constants are UE's GetLightShaftParameters (:143-190) with the
// blur pass index rewritten per dispatch.
//
// NO EARLY RETURN AFTER BeginCL: every gate ran in DecideFrame, which is what registered the pass.
void SceneRenderer::Pass_LightShafts(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
                                     const LightShaftPoints& pts)
{
    const auto& D = renderer->GetDeferredForFrame();
    const DirectionalLight& sun = *frame_->skyLight; // the sky's sun, as DecideFrame gated it
    const UINT halfW = std::max(1u, D.lightShaftWidth);
    const UINT halfH = std::max(1u, D.lightShaftHeight);
    const UINT fullW = std::max(1u, renderer->GetRenderWidth());
    const UINT fullH = std::max(1u, renderer->GetRenderHeight());

    LightShaftConstants c{};
    const float aspect = static_cast<float>(fullW) / static_cast<float>(fullH);
    c.origin = float4(decisions_.lightShaftOrigin.x, decisions_.lightShaftOrigin.y, aspect, 1.0f / aspect);
    // N4: from the moon, the moon's own UE bloom properties (TimeOfDaySettings::moonLightShaftBloom*).
    const bool fromMoon = decisions_.lightShaftFromMoon;
    const SkyMoonFrame& moon = frame_->skyMoon;
    c.bloom = float4(1.0f / std::max(sun.GetLightShaftOcclusionDepthRange(), 1e-3f),
                     std::max(fromMoon ? moon.lightShaftBloomScale : sun.GetLightShaftBloomScale(), 0.0f) *
                         decisions_.lightShaftFade, // N3: by the light's height
                     std::max(fromMoon ? moon.lightShaftBloomMaxBrightness : sun.GetLightShaftBloomMaxBrightness(), 0.0f),
                     std::max(fromMoon ? moon.lightShaftBloomThreshold : sun.GetLightShaftBloomThreshold(), 0.0f));
    // N4: from the moon, the moon's own tint (UE's BloomTint on its light; UDS's Moon Light Shaft Bloom Tint).
    const float3 tint = fromMoon ? float3(moon.lightShaftTint[0], moon.lightShaftTint[1], moon.lightShaftTint[2])
                                 : sun.GetLightShaftBloomTint();
    c.tint = float4(std::max(tint.x, 0.0f), std::max(tint.y, 0.0f), std::max(tint.z, 0.0f), 0.1f); // GLightShaftFirstPassDistance
    // The engine's linearisation pair (the GTAO's), device Z -> view depth in metres.
    const float zNear = camera.GetZNear();
    const float zFar = camera.GetZFar();
    // z, w: the sun's Shaft Length (the moon's shafts borrow it, N4) -- z the blur's reach as a fraction of the
    // way to the light (lengths under 1), w the fall-off the apply lifts (lengths over 1).
    const float shaftLength = std::clamp(sun.GetLightShaftLength(), 0.0f, 2.0f);
    c.depth = float4(zNear / (zNear - zFar), (zNear * zFar) / (zFar - zNear),
                     std::min(shaftLength, 1.0f), std::max(shaftLength - 1.0f, 0.0f));
    // The history was stored at last frame's pre-exposure; scale it into this frame's.
    c.temporal = float4(decisions_.lightShaftBlend,
                        prevPreExposure_ > 0.0f ? preExposure_ / prevPreExposure_ : 1.0f,
                        decisions_.lightShaftHistoryValid ? 1.0f : 0.0f, 0.0f);
    auto setSize = [&c](UINT w, UINT h, UINT srcW, UINT srcH, UINT pass)
    {
        c.size[0] = w; c.size[1] = h; c.size[2] = pass; c.size[3] = 0u;
        c.invSize = float4(1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h),
                           0.5f / static_cast<float>(srcW), 0.5f / static_cast<float>(srcH));
    };
    auto dispatch = [&](UINT kernel, std::initializer_list<D3D12_CPU_DESCRIPTOR_HANDLE> srvs,
                        std::initializer_list<D3D12_CPU_DESCRIPTOR_HANDLE> uavs, D3D12_GPU_DESCRIPTOR_HANDLE samplers,
                        ID3D12GraphicsCommandList* cl, UINT w, UINT h)
    {
        RecordComputeDispatch(renderer, cl, resources_.GetLightShaftMaterial(kernel).get(),
            resources_.GetLightShaftCBSizeBytes(kernel),
            [&](uint8_t* dest) { resources_.WriteLightShaftConstants(kernel, c, dest); },
            srvs, uavs, samplers, w, h);
    };

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassLightShafts);
        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() };
        const D3D12_GPU_DESCRIPTOR_HANDLE samplers = renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);
        const D3D12_CPU_DESCRIPTOR_HANDLE dummy = renderer->VsmDummyTexSrv(); // keeps unused slots populated
        const auto& P = renderer->GetDeferredForPrevFrame();

        // 1. Downsample + mask (usf:39-85), half res, from scene colour and depth.
        renderer->EmitPoint(t.cl, pts.downsample);
        setSize(halfW, halfH, fullW, fullH, 0u);
        dispatch(0u, { D.sceneSRV, D.depthSRV, dummy, dummy }, { D.lightShaftAUAV }, samplers, t.cl, halfW, halfH);

        // 2. Temporal: A blended into last frame's reprojected history, written as this frame's.
        renderer->EmitPoint(t.cl, pts.temporal);
        setSize(halfW, halfH, halfW, halfH, 0u);
        dispatch(3u, { D.lightShaftASRV, dummy, P.lightShaftHistorySRV, D.gbSRV[3] }, { D.lightShaftHistoryUAV },
                 samplers, t.cl, halfW, halfH);

        // 3-5. Radial blurs (usf:93-121), history -> B -> A -> B, the distance growing per pass.
        for (UINT pass = 0u; pass < 3u; ++pass)
        {
            renderer->EmitPoint(t.cl, pts.blur[pass]);
            setSize(halfW, halfH, halfW, halfH, pass);
            const D3D12_CPU_DESCRIPTOR_HANDLE src = pass == 0u ? D.lightShaftHistorySRV
                                                  : (pass == 1u ? D.lightShaftBSRV : D.lightShaftASRV);
            const D3D12_CPU_DESCRIPTOR_HANDLE dst = pass == 1u ? D.lightShaftAUAV : D.lightShaftBUAV;
            dispatch(1u, { src, dummy, dummy, dummy }, { dst }, samplers, t.cl, halfW, halfH);
        }

        // 6. Apply (usf:141-149, BF_One/BF_One): scene colour += bilinear B, at render resolution.
        renderer->EmitPoint(t.cl, pts.apply);
        setSize(fullW, fullH, halfW, halfH, 0u);
        dispatch(2u, { D.lightShaftBSRV, dummy, dummy, dummy }, { D.sceneUAV }, samplers, t.cl, fullW, fullH);
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_Lighting(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    // pass-flow S5: no gates here. The AddPass2 builder ran the material / CB-size / SRV
    // readiness check ONCE and declared only on the frames this body records — the early-outs
    // that used to sit here fired AFTER the pass had declared, which under compiled barriers
    // leaves the compile a transition ahead of the GPU for every later reader of these targets.
    auto lighting = resources_.GetLightingMaterial();
    const UINT cbSize = resources_.GetLightingCBSizeBytes();

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassLighting);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        LightingPassConstants constants{};
        D3D12_CPU_DESCRIPTOR_HANDLE causticsSrv{};
        bool vsmDir = false;
        FillLightingConstants(renderer, camera, constants, causticsSrv, vsmDir);

        // The pass's tables by the slot names the shader uses (shaders/shared/lighting_slots.h, architecture plan R5.3):
        // lighting_cs.hlsl's TC_REGISTER(t, LIGHTING_T_...) and the index here are one name.
        std::array<D3D12_SAMPLER_DESC, LIGHTING_SAMPLER_COUNT> samplerDescs{};
        samplerDescs[LIGHTING_S_POINT_CLAMP] = *SamplerManager::PointClamp();
        samplerDescs[LIGHTING_S_COMPARISON_LINEAR] = *SamplerManager::ComparisonLinearClamp();
        samplerDescs[LIGHTING_S_LINEAR_WRAP] = *SamplerManager::LinearWrap();
        // s3: the BRDF LUT and the sky cubes, read exactly as compose reads them -- clamped, not wrapped.
        samplerDescs[LIGHTING_S_LINEAR_CLAMP] = *SamplerManager::LinearClamp();

        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, LIGHTING_SRV_COUNT> srv{};
        srv[LIGHTING_T_GB0] = D.gbSRV[0];
        srv[LIGHTING_T_GB1] = D.gbSRV[1];
        srv[LIGHTING_T_GB2] = D.gbSRV[2];
        srv[LIGHTING_T_GB_VELOCITY] = D.gbSRV[3];
        srv[LIGHTING_T_DEPTH] = D.depthSRV;
        // S16 -- the SAME SLOT holds MOMENTS when EVSM is on. Swapping the resource rather than adding a binding is what
        // keeps this root signature, the fog's and glass's unchanged; csm_sample decides how to read it from the exponents
        // in the partition, and both switches come from decisions_.sdsmEvsm.
        srv[LIGHTING_T_SHADOW_ATLAS] = (decisions_.sdsmEvsm && frame_->sdsm) ? frame_->sdsm->MomentsSrv() : D.shadowSRV;
        srv[LIGHTING_T_VSM_PAGE_TABLE] = vsmDir ? frame_->vsm->PageTableSrv() : renderer->VsmDummyBufferSrv(); // inert in Legacy
        srv[LIGHTING_T_VSM_POOL] = vsmDir ? frame_->vsm->PagePoolSrv() : renderer->VsmDummyTexSrv();            // inert in Legacy
        srv[LIGHTING_T_GB_AUX] = D.gbAuxSRV;
        srv[LIGHTING_T_CAUSTICS] = causticsSrv.ptr != 0 ? causticsSrv : renderer->VsmDummyTexSrv(); // inert without water
        // F8 sky irradiance. The dummy keeps the VOLATILE table fully populated on a level whose sky has no derivatives;
        // `skyIrradianceEnabled` is 0 there, so it is never sampled.
        srv[LIGHTING_T_SKY_IRRADIANCE] = (frame_->skybox && frame_->skybox->HasIbl())
            ? frame_->skybox->IrradianceSrv()
            : renderer->VsmDummyTexSrv();
        // P6B dynamic AO at render resolution. Bound unconditionally to keep the VOLATILE range fully populated;
        // `gtaoEnabled` is 0 when the pass did not run, and the shader does not sample it then -- which matters, because
        // the target holds whatever was last left in it rather than 1.
        srv[LIGHTING_T_GTAO] = D.gtaoUpsampledSRV;
        // The sky specular set, mirroring compose. All three are bound unconditionally to keep the VOLATILE range
        // populated; `enableSkySpecular` and `skySpecMipCount` decide whether any of them is sampled, exactly as in compose.
        srv[LIGHTING_T_SKY_SPECULAR] = (frame_->skybox && frame_->skybox->HasIbl())
            ? frame_->skybox->SpecularSrv()
            : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_BRDF_LUT] = (frame_->skybox && frame_->skybox->HasIbl())
            ? frame_->skybox->GetBrdfLut()->GetSRVCPU()
            : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_SKYBOX] = frame_->skybox ? frame_->skybox->EnvironmentSrv() : renderer->VsmDummyTexSrv();
        // Plan C3 cloud shadow map, gated by `cloudShadowParams.x`; the dummy keeps the VOLATILE range populated on frames
        // without one.
        srv[LIGHTING_T_CLOUD_SHADOW] = volumetricCloud_.ShadowBuilt() ? volumetricCloud_.ShadowSrv() : renderer->VsmDummyTexSrv();
        // S15, this frame's SDSM partitions. Gated by the cbuffer's csmSdsmPartitions; the dummy BUFFER srv (not the
        // texture one) keeps the VOLATILE range populated in Legacy and VSM, where the shader never reads it.
        srv[LIGHTING_T_SDSM_PARTITIONS] = (frame_->sdsm && frame_->sdsm->PartitionSrv().ptr != 0)
            ? frame_->sdsm->PartitionSrv()
            : renderer->VsmDummyBufferSrv();
        // Plan S, the RT sky visibility. Always the real target (it exists on every frame and is declared at its rest);
        // read only when skyVisParams.x says it was written.
        srv[LIGHTING_T_SKY_VIS] = D.skyVisSRV.ptr != 0 ? D.skyVisSRV : renderer->VsmDummyTexSrv();
        // Plan D, the near GI cascade (irradiance, depth moments, probe state), declared at rest whenever it exists; read
        // only when ddgiParams.x says a generation is applied.
        srv[LIGHTING_T_DDGI_IRRADIANCE] = ddgi_[0].Ready() ? ddgi_[0].IrradianceSrv() : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_DDGI_DEPTH] = ddgi_[0].Ready() ? ddgi_[0].DepthSrv() : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_DDGI_PROBE_STATE] = ddgi_[0].Ready() ? ddgi_[0].StateSrv() : renderer->VsmDummyBufferSrv();
        // The far cascade, the same three; read only when ddgiFarParams.x says so.
        srv[LIGHTING_T_DDGI_FAR_IRRADIANCE] = ddgi_[1].Ready() ? ddgi_[1].IrradianceSrv() : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_DDGI_FAR_DEPTH] = ddgi_[1].Ready() ? ddgi_[1].DepthSrv() : renderer->VsmDummyTexSrv();
        srv[LIGHTING_T_DDGI_FAR_PROBE_STATE] = ddgi_[1].Ready() ? ddgi_[1].StateSrv() : renderer->VsmDummyBufferSrv();
        // Every slot has its line above: an empty handle here is a slot the table forgot.
        assert(std::all_of(srv.begin(), srv.end(), [](const D3D12_CPU_DESCRIPTOR_HANDLE& h) { return h.ptr != 0; }));

        RecordComputeDispatch(renderer, t.cl, lighting.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteLightingConstants(constants, dest); },
            srv,
            { D.lightUAV }, // u: LIGHTING_U_LIGHT_TARGET, the only one
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.light.Get());
    }
    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

void SceneRenderer::Pass_SpotLights(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    // pass-flow S6: no gates here. The builder checked the light count, the light buffer, the
    // staged handles and VSM readiness ONCE and declared only on the frames this body records —
    // every one of those early `return`s used to fire AFTER the pass had declared its ten states,
    // which under compiled barriers leaves the compile a transition ahead of the GPU.
    LightManager& lightManager = *frame_->lightManager;
    const size_t spotLightCount = lightManager.GetSpotLightCount();
    const UINT frameIdx = renderer->GetCurrentFrameIndex();
    const D3D12_CPU_DESCRIPTOR_HANDLE spotLightSrvHandle = lightManager.GetSpotLightSrv(frameIdx);

    // Rung 2 / Step 21+24b: the shader's root sig always binds t7 (VSM page table) + t8 (VSM pool).
    // In VSM mode they are resident (the builder refuses the frame otherwise); in Legacy mode the
    // pool is freed, so bind inert dummy SRVs — the shader's useVsm=0 branch never samples them.
    const bool vsmSample = render::VsmActive();
    const bool vsmReady = frame_->vsm && frame_->vsm->IsAllocated() &&
                          frame_->vsm->PageTableSrv().ptr != 0 && frame_->vsm->PagePoolSrv().ptr != 0;

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSpotLights);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        // The spot buffer's CPU fill moved to EnsureFrameResources (async prep): Pass_RTTrace
        // reads it too and must not depend on this pass's record.

        auto spotMaterial = resources_.GetSpotLightMaterial();
        const UINT cbSize = resources_.GetSpotLightCBSizeBytes();
        if (!spotMaterial || cbSize == 0)
        {
            break;
        }

        SpotLightPassConstants constants{};
        constants.invView = camera.GetInvViewMatrix();
        constants.invProj = camera.GetInvProjMatrix();
        constants.camPos = camera.GetPosition();
        const float width = static_cast<float>(std::max(renderer->GetRenderWidth(), 1u));
        const float height = static_cast<float>(std::max(renderer->GetRenderHeight(), 1u));
        constants.screenSize = float2(width, height);
        constants.invScreenSize = float2(width > 0.f ? (1.0f / width) : 0.0f, height > 0.f ? (1.0f / height) : 0.0f);
        const float shadowRes = static_cast<float>(renderer->GetDeferredForFrame().spotShadowRes);
        const float invRes = shadowRes > 0.0f ? 1.0f / shadowRes : 0.0f;
        constants.invShadowSize = float2(invRes, invRes);
        constants.lightCount = static_cast<uint32_t>(spotLightCount);
        constants.useVsm = vsmSample ? 1u : 0u;
        constants.vsmRefDist = vsm::LocalRefDist(); // plan S10e: the dynamic-resolution bias, as the request pass
        constants.localLateralTexels = vsm::g_localLateralTexels;
        constants.localDepthPushTexels = vsm::g_localDepthPushTexels;
        constants.vsmTexelBias = vsm::g_localTexelBias ? 1u : 0u; // plan S10b
        constants.vsmLocalMip = float4(vsm::LocalMipParams(constants.invProj.m, width, height)); // plan S10e: the request's mip
        constants.vsmSmrtCounts = float4(static_cast<float>(vsm::g_localSmrtRayCount), static_cast<float>(vsm::g_localSmrtSamplesPerRay),
                                         static_cast<float>(vsm::g_smrtAdaptiveRayCount), static_cast<float>(frame_->smrtFrameIndex));
        constants.vsmSmrtShape = float4(vsm::LocalSmrtShape());
        constants.vsmSmrtNormalBias = vsm::g_clipmapNormalBias * 0.001f;
        render::contact::FillConstants(constants, camera.GetViewMatrix() * camera.GetProjMatrix(),
                                       camera.GetProjMatrix(), renderer->GetTotalFrameNumber());
        constants.contactShadowLocalMode = render::contact::EffectiveLocalMode();
        constants.lightPreExposure = render::g_preExposure;   // the light target is pre-exposed

        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp(), *SamplerManager::ComparisonLinearClamp() };
        RecordComputeDispatch(renderer, t.cl, spotMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteSpotLightConstants(constants, dest); },
            { D.gbSRV[0], D.gbSRV[1], D.gbSRV[2], D.gbSRV[3], D.depthSRV, D.spotShadowSRV, spotLightSrvHandle,
              vsmReady ? frame_->vsm->PageTableSrv() : renderer->VsmDummyBufferSrv(),  // t7 (inert in Legacy)
              vsmReady ? frame_->vsm->PagePoolSrv()  : renderer->VsmDummyTexSrv(),     // t8 (inert in Legacy)
              D.gbAuxSRV,                                                               // t9
              LocalShadowPoolSrv(D.spotShadowSRV) },                                    // t10: plan S7, the direct read
            { D.lightUAV },
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.light.Get());
    } while (false);

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

void SceneRenderer::Pass_PointLights(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    // pass-flow S6: same as Pass_SpotLights — every readiness check now lives in the builder,
    // which declares only on the frames this body records.
    LightManager& lightManager = *frame_->lightManager;
    auto& pointLights = lightManager.PointLights();
    const UINT frameIdx = renderer->GetCurrentFrameIndex();
    const D3D12_CPU_DESCRIPTOR_HANDLE pointLightSrvHandle = lightManager.GetPointLightSrv(frameIdx);

    // Rung 2 / Step 21+24b: the shader always binds t7 (VSM page table) + t8 (VSM pool). Bind inert
    // dummy SRVs in Legacy mode (freed pool) — useVsm=0 never samples them.
    const bool vsmSample = render::VsmActive();
    const bool vsmReady = frame_->vsm && frame_->vsm->IsAllocated() &&
                          frame_->vsm->PageTableSrv().ptr != 0 && frame_->vsm->PagePoolSrv().ptr != 0;

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassPointLights);

        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        // The point buffer's CPU fill moved to EnsureFrameResources (async prep), next to the
        // spot fill -- Pass_RTTrace reads it too and must not depend on this pass's record.

        auto pointMaterial = resources_.GetPointLightMaterial();
        const UINT cbSize = resources_.GetPointLightCBSizeBytes();
        if (!pointMaterial || cbSize == 0)
        {
            break;
        }

        PointLightPassConstants constants{};
        constants.invView = camera.GetInvViewMatrix();
        constants.invProj = camera.GetInvProjMatrix();
        constants.camPos = camera.GetPosition();
        const float width = static_cast<float>(std::max(renderer->GetRenderWidth(), 1u));
        const float height = static_cast<float>(std::max(renderer->GetRenderHeight(), 1u));
        constants.screenSize = float2(width, height);
        constants.invScreenSize = float2(width > 0.f ? (1.0f / width) : 0.0f, height > 0.f ? (1.0f / height) : 0.0f);
        constants.lightCount = static_cast<uint32_t>(pointLights.size());
        constants.invPointShadowSize = 1.0f / static_cast<float>(std::max(D.pointShadowRes, 1u)); // cube-face texel for PCF
        constants.useVsm = vsmSample ? 1u : 0u;
        constants.vsmRefDist = vsm::LocalRefDist(); // plan S10e: the dynamic-resolution bias, as the request pass
        constants.localLateralTexels = vsm::g_localLateralTexels;
        constants.localDepthPushTexels = vsm::g_localDepthPushTexels;
        constants.vsmTexelBias = vsm::g_localTexelBias ? 1u : 0u; // plan S10b
        constants.vsmLocalMip = float4(vsm::LocalMipParams(constants.invProj.m, width, height)); // plan S10e: the request's mip
        constants.vsmSmrtCounts = float4(static_cast<float>(vsm::g_localSmrtRayCount), static_cast<float>(vsm::g_localSmrtSamplesPerRay),
                                         static_cast<float>(vsm::g_smrtAdaptiveRayCount), static_cast<float>(frame_->smrtFrameIndex));
        constants.vsmSmrtShape = float4(vsm::LocalSmrtShape());
        constants.vsmSmrtNormalBias = vsm::g_clipmapNormalBias * 0.001f;
        render::contact::FillConstants(constants, camera.GetViewMatrix() * camera.GetProjMatrix(),
                                       camera.GetProjMatrix(), renderer->GetTotalFrameNumber());
        constants.contactShadowLocalMode = render::contact::EffectiveLocalMode();
        constants.lightPreExposure = render::g_preExposure;   // the light target is pre-exposed

        // s2 = comparison sampler for the point shadow cube (B3).
        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp(), *SamplerManager::ComparisonLinearClamp() };
        RecordComputeDispatch(renderer, t.cl, pointMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WritePointLightConstants(constants, dest); },
            // t0-t5 as before; t6 = point shadow depth cube; t7/t8 = VSM page table + pool;
            // t9 = GBAux appended for material-model lighting.
            { D.gbSRV[0], D.gbSRV[1], D.gbSRV[2], D.gbSRV[3], D.depthSRV, pointLightSrvHandle, D.pointShadowSRV,
              vsmReady ? frame_->vsm->PageTableSrv() : renderer->VsmDummyBufferSrv(),  // t7 (inert in Legacy)
              vsmReady ? frame_->vsm->PagePoolSrv()  : renderer->VsmDummyTexSrv(),     // t8 (inert in Legacy)
              D.gbAuxSRV,                                                               // t9
              LocalShadowPoolSrv(D.pointShadowSRV) },                                   // t10: plan S7, the direct read
            { D.lightUAV },
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.light.Get());
    } while (false);

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

void SceneRenderer::Pass_Skybox(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    // pass-flow S5: the `frame_->skybox` gate moved into the builder — it used to early-out AFTER
    // the pass had declared light/velocity as RENDER_TARGET and depth as DEPTH_READ.
    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSkybox);

        renderer->EmitPoint(t.cl, point);

        // RTVs = Light + Velocity, DSV = GBuffer Depth (read-only), no clears
        renderer->BindLightTargetWithVelocity(t.cl, Renderer::ClearMode::None, true);

        frame_->skybox->Render(renderer, t.cl, camera, 0); // skybox has no b1; viewCB ignored
    }

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// P6C step 6. The HiZ tracer's half of the SSR constants, in one place because the opaque and the
// glass dispatch both need it and a second copy is a second thing to forget.
//
// `useHzb` is the UE-technique selector. The tracer reads the furthest-depth chain that GTAO already
// builds every frame; the closest chain is not part of this path.
//
// KNOWN APPROXIMATION: the pyramid's mip 0 is ceil(renderWidth/2), so at an ODD render width it
// covers half a texel more than the depth buffer and the screen->pyramid UV mapping is off by
// 1/renderWidth at the far edge. UE carry an explicit factor for this because their HZB covers an
// arbitrary viewport rect; ours always covers the whole target, the error is sub-texel, and it
// moves where a ray samples rather than whether it hits.

// ---- Pass_Compose ----
void SceneRenderer::Pass_Compose(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t apply, std::uint32_t handBack)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassCompose);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, apply);

        const float width = static_cast<float>(renderer->GetRenderWidth());
        const float height = static_cast<float>(renderer->GetRenderHeight());
        if (width <= 0.0f || height <= 0.0f)
        {
            renderer->EmitPoint(t.cl, handBack);
            break;
        }

        auto composeMaterial = resources_.GetComposeMaterial();
        const UINT cbSize = resources_.GetComposeCBSizeBytes();
        Skybox* skybox = frame_->skybox;
        if (!composeMaterial || cbSize == 0 || !skybox || D.gbAuxSRV.ptr == 0)
        {
            renderer->EmitPoint(t.cl, handBack);
            break;
        }

        ComposePassConstants constants{};
        constants.invView = camera.GetInvViewMatrix();
        constants.invProj = camera.GetInvProjMatrix();
        constants.skyboxIntensity = skybox->GetExposure();
        constants.camPos = camera.GetPosition();
        constants.enableSkySpecular =
            frame_->settings.reflectionSource != ReflectionSource::None ? 1u : 0u;
        // F8: non-zero switches compose onto the split-sum path. Zero when this sky has no
        // prefiltered derivatives, which keeps every pre-F7 level rendering exactly as it did.
        constants.skySpecMipCount = skybox->HasIbl() ? skybox->GetSpecMips() : 0u;
        constants.gtaoEnabled = frame_->settings.gtao.enabled ? 1u : 0u;
        constants.gtaoStrength = std::clamp(frame_->settings.gtao.strength, 0.0f, 1.0f);
        constants.screenSize = float2(width, height);
        constants.invScreenSize = float2(1.0f / width, 1.0f / height);
        constants.skyVisParams = SkyVisShaderParams(); // plan S: lighting's own values

        // P7 aerial perspective. Disabled, or with no directional light to colour the scattering,
        // the density goes to zero and compose skips the block entirely -- the whole feature is
        // gated on that one number, so "off" is genuinely the pre-P7 image and not a near-miss.
        {
            const HeightFogPacked fog =
                PackHeightFog(frame_->settings.heightFog, frame_->dirLight != nullptr,
                              frame_->dirLight ? frame_->dirLight->GetOuterSpaceLuminance() : 0.0f);
            constants.fogParams0 = fog.params0;
            constants.fogParams1 = fog.params1;
            constants.fogParams2 = fog.params2;
            constants.fogInscatter = fog.inscatter;
            constants.fogSunDirectional = fog.sunDirectional;
            constants.fogDebugView = g_fogDebugView;
            constants.preExposure = preExposure_;   // P16.1
            // Volumetric fog (plan part A): the froxel volume inside `volumetricDistance`, the
            // analytic model beyond it. x = 0 is the pre-plan compose exactly (the volume is a
            // placeholder then). The grid's (B, O, S) are the SAME numbers the fog pass wrote
            // with, computed by the same function -- a slice looked up by other parameters would
            // read the wrong depth silently.
            constants.fogVolumeParams = decisions_.fogVolumeParams;
            constants.fogVolumeZParams = decisions_.fogVolumeZParams;
            if (frame_->dirLight)
            {
                // GetDirection() is the direction the light TRAVELS; the scattering lobe is keyed
                // on the angle between the view ray and the direction TO the sun, so negate here
                // rather than in the shader where the sign would be one more thing to get wrong.
                const float3 toSun = -frame_->dirLight->GetDirection();
                constants.fogSunDir = float4(toSun, 0.0f);
                constants.fogSunColor = float4(frame_->dirLight->GetEffectiveColor(), 0.0f);
            }
        }

        constants.aerialParams = float4(skyAtmosphere_.AerialBuilt() ? 1.0f : 0.0f,
            std::max(0.0f, frame_->settings.skyAtmosphere.aerialStartDepthMetres),
            1.0f / std::max(preExposure_, 1.e-8f),
            0.0f);
        constants.aerialViewProj = camera.GetViewProjMatrixNoJitter();
        // Plan C2: the resolved clouds, applied under the fog; the debug view replaces the frame.
        constants.cloudParams = float4(decisions_.volumetricCloud ? 1.0f : 0.0f,
            1.0f / std::max(preExposure_, 1.e-8f),
            decisions_.volumetricCloud ? static_cast<float>(frame_->settings.volumetricCloud.debugView) : 0.0f,
            renderer->GetCloudTraceMode() == 0u ? 2.0f : 1.0f); // trace mode 0: half-res clouds, bilateral upsampling
        // The camera's sub-pixel jitter, as the projection carries it (Camera.cpp: _31 / _32, an NDC
        // offset under this w = view z projection), in uv: the clouds are traced and reconstructed
        // UNJITTERED (their history must not chase the jitter), so compose reads them where this
        // jittered pixel actually looks. Read at the pixel's own uv instead, the cloud layer sat
        // still while the sky and the geometry around it jittered, and the upscaler, which un-jitters
        // every input, smeared it by the jitter's span (owner, 2026-10-12: "DLSS smears the clouds").
        {
            const mat4& jittered = camera.GetProjMatrix();
            const mat4& plain = camera.GetProjMatrixNoJitter();
            const float scale = render::g_cloudComposeJitterScale;
            constants.cloudJitter = float4((jittered.m._31 - plain.m._31) * 0.5f * scale,
                                           -(jittered.m._32 - plain.m._32) * 0.5f * scale, 0.0f, 0.0f);
        }
        // B6.2: the sky's own LUT, so the fog's in-scattering colour over a SKY pixel is the value
        // the skybox drew rather than the captured cube's 0.70-degree average of it. The same data
        // the sky pass was handed (Skybox::SetSkyAtmosphere), read back here so there is one source.
        {
            const bool lutReady = frame_->skybox != nullptr && skyAtmosphere_.ViewSrv().ptr != 0;
            const SkyViewFrameData& sv = lutReady ? frame_->skybox->SkyViewFrame() : SkyViewFrameData{};
            constants.skyViewPlanet = float4(sv.SkyPlanet[0], sv.SkyPlanet[1],
                (lutReady && sv.SkyPlanet[3] != 0.0f) ? 1.0f : 0.0f,
                sv.SkyExposure[0] > 0.0f ? 1.0f / sv.SkyExposure[0] : 1.0f);
            // THE SUN'S DISC, drawn here pre-exposed (compose_cs.hlsl SunDiscRaw), from the same frame data
            // the sky pass used to draw it from. UE GetLightDiskLuminance: outer-space illuminance over the
            // disc's solid angle, 2 pi (1 - cos half-apex) -- written 4 pi sin^2(r/2), no cancellation.
            const bool disc = lutReady && sv.SkyPlanet[3] != 0.0f && sv.SkySunDirection[3] > 0.0f &&
                              skyAtmosphere_.TransmittanceSrv().ptr != 0;
            const float halfApex = sv.SkySunDirection[3];
            const float solidAngle = 4.0f * 3.14159265f * std::sin(0.5f * halfApex) * std::sin(0.5f * halfApex);
            const float invSolid = solidAngle > 0.0f ? 1.0f / solidAngle : 0.0f;
            constants.sunDiscDir = float4(sv.SkySunDirection[0], sv.SkySunDirection[1], sv.SkySunDirection[2], disc ? halfApex : 0.0f);
            constants.sunDiscLuminance = float4(sv.SkyIlluminance[0] * invSolid, sv.SkyIlluminance[1] * invSolid,
                                                sv.SkyIlluminance[2] * invSolid, sv.SkyPlanet[2]);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE wetnessSrv = D.depthSRV;
        if (frame_->ocean)
        {
            constants.shoreWetnessWindow = frame_->ocean->GetWetnessComposeWindow();
            constants.shoreWetnessAppearance = frame_->ocean->GetWetnessComposeAppearance();
            constants.shoreWetnessFallback = frame_->ocean->GetWetnessComposeFallback();
            constants.shoreWetnessBreakup = frame_->ocean->GetWetnessComposeBreakup();
            if (frame_->ocean->IsWetnessReady())
            {
                wetnessSrv = frame_->ocean->GetWetnessSrv();
            }
        }

        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() }; // COMPOSE_S_*
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, COMPOSE_SRV_COUNT> srv{};
        srv[COMPOSE_T_LIGHT_TARGET] = D.lightSRV;
        srv[COMPOSE_T_GB2] = D.gbSRV[2];
        srv[COMPOSE_T_GB0] = D.gbSRV[0];
        srv[COMPOSE_T_GB1] = D.gbSRV[1];
        srv[COMPOSE_T_DEPTH] = D.depthSRV;
        srv[COMPOSE_T_SKYBOX] = skybox->EnvironmentSrv();
        srv[COMPOSE_T_REFLECTION] = D.reflectionSRV;
        srv[COMPOSE_T_GB_AUX] = D.gbAuxSRV;
        srv[COMPOSE_T_SHORE_WETNESS] = wetnessSrv;
        // The F8 IBL set. When this sky has none they are filled with the display cube and the depth SRV: the table must
        // be fully populated (a null descriptor in a VOLATILE range is undefined), and the shader never reads them because
        // `skySpecMipCount` is 0.
        srv[COMPOSE_T_SKY_SPECULAR] = skybox->HasIbl() ? skybox->SpecularSrv() : skybox->EnvironmentSrv();
        srv[COMPOSE_T_SKY_IRRADIANCE] = skybox->HasIbl() ? skybox->IrradianceSrv() : skybox->EnvironmentSrv();
        srv[COMPOSE_T_BRDF_LUT] = skybox->HasIbl() ? skybox->GetBrdfLut()->GetSRVCPU() : D.depthSRV;
        srv[COMPOSE_T_GTAO] = D.gtaoUpsampledSRV; // P6B dynamic AO, gated by `gtaoEnabled`
        // The integrated fog volume, gated by `fogVolumeParams.x`; the dummy keeps the VOLATILE range populated on frames
        // without the pass.
        srv[COMPOSE_T_FOG_VOLUME] = decisions_.volumetricFog ? D.fogIntegratedSRV : renderer->VsmDummyTexSrv();
        // B3 aerial perspective volume; never sampled when the pass was skipped.
        srv[COMPOSE_T_SKY_AERIAL] = skyAtmosphere_.AerialBuilt() ? skyAtmosphere_.AerialSrv() : renderer->VsmDummyTexSrv();
        // B6.2 SkyView LUT, gated by `skyViewPlanet.z`; the dummy keeps the VOLATILE range populated in HDRI mode, where
        // the shader never reads it.
        srv[COMPOSE_T_SKY_VIEW_LUT] = skyAtmosphere_.ViewSrv().ptr != 0 ? skyAtmosphere_.ViewSrv() : renderer->VsmDummyTexSrv();
        // Plan C2 resolved clouds + front depth, gated by `cloudParams.x`.
        srv[COMPOSE_T_CLOUD] = decisions_.volumetricCloud ? D.cloudResolvedSRV : renderer->VsmDummyTexSrv();
        srv[COMPOSE_T_CLOUD_DEPTH] = decisions_.volumetricCloud ? D.cloudResolvedDepthSRV : renderer->VsmDummyTexSrv();
        // The furthest HZB, trace mode 0's bilateral upsampling (gated by `cloudParams.w`).
        srv[COMPOSE_T_CLOUD_HZB] = D.hzbSRV.ptr != 0 ? D.hzbSRV : renderer->VsmDummyTexSrv();
        // The sky's transmittance LUT, the sun's disc (gated by `sunDiscDir.w`).
        srv[COMPOSE_T_SUN_TRANSMITTANCE] =
            skyAtmosphere_.TransmittanceSrv().ptr != 0 ? skyAtmosphere_.TransmittanceSrv() : renderer->VsmDummyTexSrv();
        // Plan S, the RT sky visibility (lighting's), gated by `skyVisParams.x`.
        srv[COMPOSE_T_SKY_VIS] = D.skyVisSRV.ptr != 0 ? D.skyVisSRV : renderer->VsmDummyTexSrv();
        // Every slot has its line above: an empty handle here is a slot the table forgot.
        assert(std::all_of(srv.begin(), srv.end(), [](const D3D12_CPU_DESCRIPTOR_HANDLE& h) { return h.ptr != 0; }));
        RecordComputeDispatch(renderer, t.cl, composeMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteComposeConstants(constants, dest); },
            srv,
            { D.sceneUAV }, // u: COMPOSE_U_SCENE_COLOR, the only one
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetRenderWidth(), renderer->GetRenderHeight(),
            D.scene.Get());

        renderer->EmitPoint(t.cl, handBack);
    } while (false);

    ctx.EndCL(t);
}

// Matches the `Probe` cbuffer in rt_debug_cs.hlsl (row-major; 2x mat4 then indices).

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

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

// fog: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideVolumetricFog(Renderer* renderer, const SceneFrameData& frame)
{
    // Volumetric fog (docs/volumetric_fog_sky_clouds_ssgi_plan.md, part A). ONE decision: the
    // pass exists and compose reads the volume, or neither -- a compose that read a volume nobody
    // wrote would be the silent failure this rule exists for. History validity is the GTAO shape:
    // frames written in a row at this grid size under this camera history (a cut voids it).
    {
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        const HeightFogSettings& a = frame.settings.heightFog;
        decisions_.volumetricFog = a.enabled && a.volumetric && a.density > 0.0f && frame.dirLight && frame.camera &&
            resources_.GetFogScatterMaterial() && resources_.GetFogIntegrateMaterial() &&
            resources_.GetFogScatterCBSizeBytes() != 0u && resources_.GetFogIntegrateCBSizeBytes() != 0u &&
            resources_.GetLightingCBSizeBytes() != 0u &&
            D.fogScatter.Get() != nullptr && D.fogIntegrated.Get() != nullptr && P.fogScatter.Get() != nullptr &&
            D.fogScatterUAV.ptr != 0 && D.fogIntegratedUAV.ptr != 0 && D.fogScatterSRV.ptr != 0 &&
            D.fogIntegratedSRV.ptr != 0 && P.fogScatterSRV.ptr != 0 && D.shadowSRV.ptr != 0;
        const UINT w = D.fogGridWidth;
        const UINT h = D.fogGridHeight;
        // A3 conservative depth: the furthest pyramid's base is half the render size, so the mip whose
        // texel covers one 16-pixel cell is log2(16) - 1 = 3; both slots must hold it (the history
        // check reads last frame's).
        {
            UINT hzbMip = 0u;
            for (UINT px = std::max(renderer->GetFogGridPixels(), 2u) / 2u; px > 1u; px >>= 1u) { ++hzbMip; }
            decisions_.fogHzbMip = hzbMip;
            decisions_.fogConservativeDepth = decisions_.volumetricFog && a.conservativeDepth &&
                D.hzb.Get() != nullptr && D.hzbSRV.ptr != 0 && D.hzbMips > hzbMip &&
                P.hzb.Get() != nullptr && P.hzbSRV.ptr != 0 && P.hzbMips > hzbMip;
        }
        // UE's depth constraint on the cells' samples: this frame's furthest pyramid at mip 0.
        decisions_.fogDepthConstraint = decisions_.volumetricFog && frame.settings.fogDepthOffset >= 0.0f &&
                                        D.hzb.Get() != nullptr && D.hzbSRV.ptr != 0 && D.hzbMips > 0u;
        // The air's sky visibility rides plan S: the same switch, the same TLAS (decisions_.skyVis builds it).
        decisions_.fogSkyVis = decisions_.volumetricFog && decisions_.skyVis && frame.settings.skyVisFogRays > 0u &&
                               resources_.FogScatterTracesSky();
        // A4: local lights, when the level has any (their buffers are filled in EnsureFrameResources).
        decisions_.fogLocalLights = decisions_.volumetricFog && a.localLights && a.localLightScatter > 0.0f &&
            frame.lightManager != nullptr &&
            (frame.lightManager->GetSpotLightCount() > 0 || !frame.lightManager->PointLights().empty());
        // The lookup parameters every consumer shares (A5). Off = x 0: the shaders take the identity.
        // zParams.w = the volume's start in view depth: a surface nearer than it takes no volume at all
        // (fog_common.hlsli FogVolumeSampleAt, compose), UE HeightFogCommon.ush:568-570.
        {
            const float volumeNear = frame.camera ? FogVolumeNear(a, *frame.camera) : 0.0f;
            const float3 zp = frame.camera
                ? FogGridZParams(volumeNear, a.volumetricDistance, render::kFogDepthDistributionScale, D.fogGridDepth)
                : float3(1.0f, 0.0f, 1.0f);
            decisions_.fogVolumeZParams = Math::float4(zp.x, zp.y, zp.z, volumeNear);
            decisions_.fogVolumeParams = Math::float4(decisions_.volumetricFog ? 1.0f : 0.0f, a.volumetricDistance,
                                                      preExposure_ > 0.0f ? 1.0f / preExposure_ : 1.0f,
                                                      static_cast<float>(D.fogGridDepth));
            if (frame.ocean)
            {
                frame.ocean->SetFogVolumeParams(decisions_.fogVolumeParams, decisions_.fogVolumeZParams);
            }
        }
        const std::uint64_t rev = frame.camera ? frame.camera->GetHistoryRevision() : 0ull;
        // The slices' depths are part of the history's layout: a cell read at another start or far plane is other air.
        const Math::float4& zp = decisions_.fogVolumeZParams;
        const bool sameSlices = fogHistoryZParams_.x == zp.x && fogHistoryZParams_.y == zp.y && fogHistoryZParams_.w == zp.w;
        const bool sameHistory = fogHistoryWidth_ == w && fogHistoryHeight_ == h && fogHistoryDepth_ == D.fogGridDepth &&
                                 fogHistoryRevision_ == rev && sameSlices;
        decisions_.fogHistoryValid = decisions_.volumetricFog && a.temporal && fogHistoryFrames_ > 0u && sameHistory;
        fogHistoryFrames_ = decisions_.volumetricFog ? (sameHistory ? fogHistoryFrames_ + 1u : 1u) : 0u;
        fogHistoryWidth_ = w;
        fogHistoryHeight_ = h;
        fogHistoryDepth_ = D.fogGridDepth;
        fogHistoryRevision_ = rev;
        fogHistoryZParams_ = zp;
        const int state = decisions_.volumetricFog
            ? (1 + (decisions_.fogHistoryValid ? 1 : 0) + (decisions_.fogConservativeDepth ? 2 : 0) + (decisions_.fogLocalLights ? 4 : 0))
            : 0;
        if (state != fogLogged_)
        {
            LOG_INFO(logging::LogCategory::Render, "volumetric fog: on={} history={} conservative={} local={} grid={}x{}x{} (frame {})",
                     decisions_.volumetricFog ? 1 : 0, decisions_.fogHistoryValid ? 1 : 0, decisions_.fogConservativeDepth ? 1 : 0,
                     decisions_.fogLocalLights ? 1 : 0, w, h, D.fogGridDepth, renderer->GetTotalFrameNumber());
            fogLogged_ = state;
        }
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

// lightShafts: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideLightShafts(Renderer* renderer, const SceneFrameData& frame)
{
    // Plan A7 light shafts (UE LightShaftBloom). Registered only when the sun is in FRONT of the camera
    // (ShouldRenderLightShaftsForLight: the light's screen position has W > 0 -- LightShaftRendering.cpp:107-116)
    // and the bloom would be non-zero; off-screen but in front is fine, the shafts enter from the edge.
    {
        decisions_.lightShafts = false;
        decisions_.lightShaftHistoryValid = false;
        decisions_.lightShaftBlend = 1.0f;
        decisions_.lightShaftFade = 1.0f;
        decisions_.lightShaftFromMoon = false;
        // The SKY's sun (T2): the shafts are seeded by its disc and glow, whoever lights the ground.
        const DirectionalLight* sun = frame.skyLight;
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        const bool ready = sun != nullptr && frame.camera != nullptr && g_fogDebugView == 0u &&
            sun->GetLightShaftsEnabled() && // each light's bloom scale is checked with its fade below
            (sun->GetColor().x > 0.0f || sun->GetColor().y > 0.0f || sun->GetColor().z > 0.0f) &&
            resources_.GetLightShaftMaterial(0u) && resources_.GetLightShaftMaterial(1u) && resources_.GetLightShaftMaterial(2u) &&
            resources_.GetLightShaftCBSizeBytes(0u) != 0u && resources_.GetLightShaftCBSizeBytes(1u) != 0u &&
            resources_.GetLightShaftCBSizeBytes(2u) != 0u &&
            resources_.GetLightShaftMaterial(3u) && resources_.GetLightShaftCBSizeBytes(3u) != 0u &&
            D.lightShaftA.Get() != nullptr && D.lightShaftB.Get() != nullptr &&
            D.lightShaftASRV.ptr != 0 && D.lightShaftAUAV.ptr != 0 && D.lightShaftBSRV.ptr != 0 && D.lightShaftBUAV.ptr != 0 &&
            D.lightShaftHistory.Get() != nullptr && D.lightShaftHistoryUAV.ptr != 0 &&
            P.lightShaftHistory.Get() != nullptr && P.lightShaftHistorySRV.ptr != 0 &&
            D.gbVelocity.Get() != nullptr && D.gbSRV[3].ptr != 0 &&
            D.sceneSRV.ptr != 0 && D.sceneUAV.ptr != 0 && D.depthSRV.ptr != 0;
        if (ready)
        {
            // UE GetLightPositionForLightShafts for a directional light = ViewOrigin - Direction * WORLD_MAX
            // (DirectionalLightComponent.cpp:449-453): the point at infinity towards the sun, i.e. a homogeneous
            // DIRECTION (w = 0) through the unjittered view-projection. Row-vector convention, like the shaders.
            // NOT THE MOON (time-of-day N1, tried and measured 2026-10-13): radiating the shafts from the moon
            // at night turned its disc into a big BLOCKY glow. The shafts are a half-res radial blur of the
            // pixels over the threshold; for the sun those are the disc AND the bright sky around it, so the
            // blur's discrete steps vanish in a wide seed. At night the only seed is a 15-pixel disc on a
            // black sky, and every step of the blur shows as its own copy -- the "pixelated halo" the owner
            // asked about. With the shafts off it was gone and the bloom's own glow remained.
            // ...UNTIL N4 (owner, 2026-10-13: "make the moon's shafts light ones"): once the sun's are gone and
            // the moon lights the ground, the shafts radiate from the moon with the MOON'S OWN bloom properties at
            // Ultra Dynamic Sky's values (TimeOfDaySettings::moonLightShaftBloom*): the cap of 0.15 makes the disc
            // no brighter in the seed than its glow, and the halo smooth -- the copies were a disc seeded at 100.
            float3 toSun = (-sun->GetDirection()).Normalized();
            // BY THE SUN'S HEIGHT (time-of-day N3, ours): crepuscular rays are the shadows of clouds on air the
            // sun still lights directly, and a few degrees down nothing overhead is. UE gate on the screen
            // position alone, so the blur kept seeding on the twilight band -- lifted over the threshold by
            // the auto exposure -- and drew rays out of a sun 10 degrees under the sea (wind_test, 18:40-18:50,
            // 2026-10-13). Full while any of the disc is up, gone by -6 degrees, the end of civil twilight.
            const float elevationDeg = std::asin(std::clamp(toSun.y, -1.0f, 1.0f)) * 57.2957795f;
            const float fadeT = std::clamp((elevationDeg + 6.0f) / (6.0f - 0.27f), 0.0f, 1.0f);
            const float sunFade = fadeT * fadeT * (3.0f - 2.0f * fadeT);
            decisions_.lightShaftFade = sun->GetLightShaftBloomScale() > 0.0f ? sunFade : 0.0f;
            const SkyMoonFrame& moon = frame.skyMoon;
            if (sunFade <= 0.0f && moon.present && moon.lightsGround && moon.lightShaftBloomScale > 0.0f)
            {
                toSun = float3(moon.toward[0], moon.toward[1], moon.toward[2]).Normalized();
                // From the moon's disc on the horizon up to a few degrees, as the sun's from its own.
                const float moonElevationDeg = std::asin(std::clamp(toSun.y, -1.0f, 1.0f)) * 57.2957795f;
                const float moonT = std::clamp((moonElevationDeg + 0.27f) / 3.0f, 0.0f, 1.0f);
                // ...AND IN FROM ZERO after the sun's are out, over the next 3 degrees of the SUN's descent (full
                // at -9, where the twilight takes the sun out of the sky), out the same way before the sun's come
                // back at dawn. One source at a time, cross-faded: the moon's shafts used to start at full the
                // frame the sun's reached 0 -- a moon already 3 degrees up popped the frame +16..32 % on the
                // ground of a moonward view (owner, 2026-10-20: "a flicker on the water near the bodies when
                // dusk turns into night"; measured on wind_test, the pop gone with the moon's shafts off).
                const float inT = std::clamp((-6.0f - elevationDeg) / 3.0f, 0.0f, 1.0f);
                decisions_.lightShaftFade = moonT * moonT * (3.0f - 2.0f * moonT) * inT * inT * (3.0f - 2.0f * inT);
                decisions_.lightShaftFromMoon = true;
            }
            const float4 clip = frame.camera->GetViewProjMatrixNoJitter().Transform(float4(toSun.x, toSun.y, toSun.z, 0.0f));
            if (clip.w > 1e-6f && decisions_.lightShaftFade > 0.0f)
            {
                // LightShaftRendering.cpp:166-176: screen position -> uv -> aspect-corrected (v * H/W), so the blur
                // is the same pixel distance in x and y.
                const float invW = 1.0f / clip.w;
                const float u = 0.5f + 0.5f * clip.x * invW;
                const float v = 0.5f - 0.5f * clip.y * invW;
                const float invAspect = static_cast<float>(renderer->GetRenderHeight()) /
                                        static_cast<float>(std::max(renderer->GetRenderWidth(), 1u));
                decisions_.lightShaftOrigin = Math::float2(u, v * invAspect);
                decisions_.lightShafts = true;
            }
        }
        // The temporal step's history -- last frame's output, the previous slot's copy -- holds only
        // if the pass ran last frame at this size and camera history (the cloud's rule). Its blend
        // weight is a frame-rate-independent exponential of the sun's smoothing time constant, on a
        // delta capped like the exposure's so a pause does not resolve into one jump.
        const std::uint64_t rev = frame.camera ? frame.camera->GetHistoryRevision() : 0ull;
        const bool sameHistory = lightShaftHistoryWidth_ == D.lightShaftWidth &&
            lightShaftHistoryHeight_ == D.lightShaftHeight && lightShaftHistoryRevision_ == rev;
        decisions_.lightShaftHistoryValid = decisions_.lightShafts && lightShaftHistoryFrames_ > 0u && sameHistory;
        lightShaftHistoryFrames_ = decisions_.lightShafts ? (sameHistory ? lightShaftHistoryFrames_ + 1u : 1u) : 0u;
        lightShaftHistoryWidth_ = D.lightShaftWidth;
        lightShaftHistoryHeight_ = D.lightShaftHeight;
        lightShaftHistoryRevision_ = rev;
        const double now = GetTimeSeconds();
        const double dt = lightShaftLastSeconds_ >= 0.0 ? std::clamp(now - lightShaftLastSeconds_, 0.0, 0.1) : 0.0;
        lightShaftLastSeconds_ = now;
        const float smoothing = sun ? sun->GetLightShaftSmoothingSec() : 0.0f;
        decisions_.lightShaftBlend = smoothing > 0.0f
            ? std::max(1.0f - std::exp(-static_cast<float>(dt) / smoothing), 1.0e-3f) : 1.0f;
        const int state = decisions_.lightShafts ? 1 : 0;
        if (state != lightShaftsLogged_)
        {
            LOG_INFO(logging::LogCategory::Render, "light shafts: on={} origin=({:.3f}, {:.3f}) half-res {}x{} (frame {})",
                     state, decisions_.lightShaftOrigin.x, decisions_.lightShaftOrigin.y,
                     D.lightShaftWidth, D.lightShaftHeight, renderer->GetTotalFrameNumber());
            lightShaftsLogged_ = state;
        }
    }
}

// ---- The light grid (docs/light_grid_plan.md, L1) ----
//
// The light grid's place in the frame (docs/light_grid_plan.md, step L1): the feature `lighting`'s hooks and its three
// steps (kFrameSteps, SceneRenderer_Graph.cpp). The grid itself -- buffers, pipelines, counters, the record of the frame
// it was built for -- is rendering/lighting/LightGrid.h; this section decides what it is built from and registers its passes:
//
//   lighting.grid       Main_LightGrid          after the prologue clear: the cells' lists, from the lamps' buffers
//   lighting.counters   Main_LightGridVerify    after the glass reflections (lights.gridVerify): every pixel's lamps
//                       Main_LightGridCounters  ...the counters copied to their frame slot's readback and zeroed
//   lighting.gridDebug  Main_LightGridDebug     after the selection outline: the heat map (lights.gridDebug)
//
// The slices are UE's light grid's (GetLightGridZParams, LightGridInjection.cpp): S = 4.05, the last of `slices` at the
// furthest lamp's reach along the view axis + 10 cm -- every lamp with a reach counted, lit or not (a superset: the
// last slice past it holds nothing). Glass walks its lamps by it (L2: Main_Translucent, the readers' section below);
// with lights.grid 0 no pass exists and the readers get the one-cell grid that walks every lamp.

SceneRenderer::SceneRenderer()
    : lightGrid_(std::make_unique<LightGrid>()), worldLightGrid_(std::make_unique<WorldLightGrid>())
{
}
SceneRenderer::~SceneRenderer() = default;

namespace
{
// The lamps' buffers as this frame's passes bind them (filled in EnsureFrameResources): the count the build walks and
// its SRV, or 0 and a dummy while there is no buffer.
struct LampBuffers
{
    std::uint32_t points = 0u, spots = 0u;
    D3D12_CPU_DESCRIPTOR_HANDLE pointSrv{}, spotSrv{};
};

LampBuffers LampBuffersFor(Renderer* renderer, const LightManager* lm)
{
    LampBuffers b;
    b.pointSrv = renderer->VsmDummyBufferSrv();
    b.spotSrv = b.pointSrv;
    if (!lm) { return b; }
    const UINT frameIdx = renderer->GetCurrentFrameIndex();
    const size_t points = lm->PointLights().size();
    const size_t spots = lm->GetSpotLightCount();
    if (points > 0u && lm->HasPointLightBuffer(points) && lm->GetPointLightSrv(frameIdx).ptr != 0)
    {
        b.points = static_cast<std::uint32_t>(points);
        b.pointSrv = lm->GetPointLightSrv(frameIdx);
    }
    if (spots > 0u && lm->HasSpotLightBuffer(spots) && lm->GetSpotLightSrv(frameIdx).ptr != 0)
    {
        b.spots = static_cast<std::uint32_t>(spots);
        b.spotSrv = lm->GetSpotLightSrv(frameIdx);
    }
    return b;
}

// A world point's depth along the view axis (LH, row vectors: the view matrix's third column).
float ViewDepth(const Math::mat4& view, const Math::float3& p)
{
    return p.x * view.m._13 + p.y * view.m._23 + p.z * view.m._33 + view.m._43;
}

// What the grid needs of the renderer (LightGrid reaches no Renderer.h: its passes are recorded here).
LightGrid::Host LightGridHost(Renderer* renderer)
{
    LightGrid::Host h;
    h.device = renderer->GetDevice();
    h.materials = renderer->GetMaterialManager();
    h.renderer = renderer;
    h.declarations = renderer->Declarations();
    return h;
}
} // namespace

// ------------------------------------------------------------------------------------------------ hooks
void SceneRenderer::ReconcileLightGrid(Renderer* renderer, GpuIdlePoint& /*idle*/, const SceneFrameData& /*frame*/)
{
    // The old buffers go through render::deferred (frames in flight still read them): no GPU idle wanted.
    const LightGrid::Shape shape = LightGrid::ShapeFor(renderer->GetRenderWidth(), renderer->GetRenderHeight(),
                                                       lightgrid::g_pixels, lightgrid::g_slices, lightgrid::g_budget);
    lightGrid_->Reconcile(LightGridHost(renderer), lightgrid::g_enabled, shape);
}

void SceneRenderer::DecideLightGrid(Renderer* renderer, const SceneFrameData& frame)
{
    DecideWorldLightGrid(renderer); // L8, apart from the screen grid
    LightGrid& grid = *lightGrid_;
    // The finished frames' counters (and a dump), before this frame takes a slot.
    grid.Poll([renderer](std::uint64_t f) { return renderer->IsFrameNumberComplete(f); });
    if (!lightgrid::g_enabled || !frame.camera) { return; }
    const LightGrid::Shape shape = LightGrid::ShapeFor(renderer->GetRenderWidth(), renderer->GetRenderHeight(),
                                                       lightgrid::g_pixels, lightgrid::g_slices, lightgrid::g_budget);
    if (!grid.Ready() || grid.GetShape() != shape) { return; } // its buffers failed, or a size the reconcile did not see

    const Camera& camera = *frame.camera;
    const LampBuffers lamps = LampBuffersFor(renderer, frame.lightManager);
    LightGrid::FrameParams p;
    p.view = camera.GetViewMatrix();
    p.invView = camera.GetInvViewMatrix();
    const Math::mat4& proj = camera.GetProjMatrix(); // jittered: the pixels the readers stand on
    p.proj = Math::float4(proj.m._11, proj.m._22, proj.m._31, proj.m._32);
    p.projZ = Math::float4(proj.m._33, proj.m._43, proj.m._34, proj.m._44);

    // The furthest reach along the view axis: every lamp with one (lit or not, occluded or not -- a superset).
    float furthest = 0.0f;
    if (const LightManager* lm = frame.lightManager)
    {
        const auto& points = lm->PointLights();
        for (std::uint32_t i = 0u; i < lamps.points; ++i)
        {
            const PointLightDesc& d = points[i].GetRenderDesc();
            if (d.radius > 0.0f) { furthest = std::max(furthest, ViewDepth(p.view, d.position) + d.radius); }
        }
        const auto& spots = lm->SpotLights();
        for (std::uint32_t j = 0u; j < lamps.spots; ++j)
        {
            const SpotLightDesc& d = spots[j].GetRenderDesc();
            if (d.range > 0.0f) { furthest = std::max(furthest, ViewDepth(p.view, d.position) + d.range); }
        }
    }
    p.farDepth = furthest + LightGrid::kFarPad;
    p.zParams = scene_internal::FogGridZParams(camera.GetZNear(), p.farDepth, LightGrid::kDepthDistributionScale,
                                               shape.slices - 1u);
    p.shape = shape;
    p.points = lamps.points;
    p.spots = lamps.spots;
    p.selfTestArm = lightgrid::g_selfTestArm;
    p.selfTestLamp = lightgrid::g_selfTestLamp;
    p.frame = renderer->GetTotalFrameNumber();
    grid.SetFrame(p);

    decisions_.lightGrid = true;
    decisions_.lightGridVerify = lightgrid::g_verify;
    const auto& D = renderer->GetDeferredForFrame();
    decisions_.lightGridDebug = (D.sceneUAV.ptr != 0 && D.depthSRV.ptr != 0) ? std::min(lightgrid::g_debugView, 2u) : 0u;
    grid.NoteCounters(renderer->GetCurrentFrameIndex(), p.frame, decisions_.lightGridVerify);

    // A dump asked for (the self-test): the lamps as this frame's build reads them, from the ring EnsureFrameResources
    // filled (write-combined memory -- read once, for a dump only).
    if (lightgrid::g_dumpRequest != 0u && lightgrid::g_dumpRequest != lightGridDumpSeen_)
    {
        lightGridDumpSeen_ = lightgrid::g_dumpRequest;
        std::vector<Math::float4> points, spots;
        if (const LightManager* lm = frame.lightManager)
        {
            const UINT frameIdx = renderer->GetCurrentFrameIndex();
            if (const auto* gpu = lamps.points ? lm->GetPointLightBufferCPU(frameIdx) : nullptr)
            {
                points.reserve(lamps.points);
                for (std::uint32_t i = 0u; i < lamps.points; ++i) { points.emplace_back(gpu[i].position, gpu[i].radius); }
            }
            if (const auto* gpu = lamps.spots ? lm->GetSpotLightBufferCPU(frameIdx) : nullptr)
            {
                spots.reserve(lamps.spots);
                for (std::uint32_t j = 0u; j < lamps.spots; ++j) { spots.push_back(gpu[j].positionRange); }
            }
        }
        decisions_.lightGridDump = grid.NoteDump(renderer->GetDevice(), lightgrid::g_dumpRequest, p.frame, std::move(points),
                                                 std::move(spots), decisions_.lightGridVerify);
    }
}

// ------------------------------------------------------------------------------------------------ readers (L2)
// The direct draws' grid: this frame's when DecideLightGrid registered its build, else the one-cell grid, whose walk
// covers every lamp the LightManager holds -- the counts the glass's old loops walked (GlassView's lightCounts). With it
// the lamps' buffers for the water (L7): the counts GlassView's walk takes (WriteLightGridReader) are the manager's, so a
// buffer short of them is no buffer -- null, and the water leaves its lamps out. Glass gathers its own (GatherGlassPassSrvs).
void SceneRenderer::PublishLightGridInputs(Renderer* r)
{
    // Each field written once, its final value (PublishDirectInputs: a reader never sees a cleared handle in between).
    D3D12_CPU_DESCRIPTOR_HANDLE pointLights{};
    D3D12_CPU_DESCRIPTOR_HANDLE spotLights{};
    if (const LightManager* lm = frame_ ? frame_->lightManager : nullptr)
    {
        const UINT frameIdx = r->GetCurrentFrameIndex();
        const size_t points = lm->PointLights().size();
        const size_t spots = lm->GetSpotLightCount();
        if (lm->HasPointLightBuffer(std::max<size_t>(points, 1u)) && lm->HasSpotLightBuffer(std::max<size_t>(spots, 1u)))
        {
            pointLights = lm->GetPointLightSrv(frameIdx);
            spotLights = lm->GetSpotLightSrv(frameIdx);
        }
    }
    render::DirectPassInputs& in = r->DirectInputsToPublish();
    in.lightGridHeaders = lightGrid_->ReaderHeadersSrv(decisions_.lightGrid);
    in.lightGridList = lightGrid_->ReaderListSrv(decisions_.lightGrid);
    in.pointLights = pointLights;
    in.spotLights = spotLights;
}

void SceneRenderer::WriteLightGridReader(std::uint8_t* dest) const
{
    static_assert(scene_internal::kGlassViewLightGridBytes == LightGrid::kReaderConstantsBytes,
                  "GlassView's tail is LIGHT_GRID_FIELDS");
    const LightManager* lm = frame_ ? frame_->lightManager : nullptr;
    const std::uint32_t points = lm ? static_cast<std::uint32_t>(lm->PointLights().size()) : 0u;
    const std::uint32_t spots = lm ? static_cast<std::uint32_t>(lm->GetSpotLightCount()) : 0u;
    lightGrid_->WriteReaderConstants(dest, decisions_.lightGrid, points, spots);
}

void SceneRenderer::DeclareLightGridRead(RenderGraphPassContext& p) const
{
    if (!decisions_.lightGrid) { return; }
    p.Use(lightGrid_->Headers(), LightGrid::kListRest);
    p.Use(lightGrid_->List(), LightGrid::kListRest);
}

void SceneRenderer::DeclareLocalShadowAtlasRead(RenderGraphPassContext& p) const
{
    const auto& D = p.renderer->GetDeferredForFrame();
    if (D.spotShadow) { p.Use(D.spotShadow, kSrvAll); }
    if (D.pointShadow) { p.Use(D.pointShadow, kSrvAll); }
}

// ------------------------------------------------------------------------------------------------ the world grid (L8)
// The ray hits' grid (rendering/lighting/WorldLightGrid.h): built on the CPU in EnsureFrameResources beside the lamps'
// buffers, bound into the RT bindless table's scene slots once a frame here, read by the RT reflection trace and the
// glass reflections (rt_reflect_common.hlsli), the GI probe trace (ddgi_trace_cs.hlsl) and the RT debug view through
// the tail of their cbuffers (WORLD_LIGHT_GRID_FIELDS). No pass of its own: nothing waits between the queues for it.
namespace
{
// Its scene slots (BindlessTable::kScenePerFrame): the headers and the list, shared by every consumer of the frame;
// a verifying consumer's counters.
constexpr UINT kWorldGridSlotHeaders = 56;
constexpr UINT kWorldGridSlotList = 57;
constexpr UINT kWorldGridSlotCounters[WorldLightGrid::kConsumerCount] = { 58, 59, 60 };
static_assert(rt::BindlessTable::kScenePerFrame > 60, "the world grid's scene slots 56-60");

WorldLightGrid::Host WorldGridHost(Renderer* renderer)
{
    WorldLightGrid::Host h;
    h.device = renderer->GetDevice();
    h.declarations = renderer->Declarations();
    return h;
}
} // namespace

void SceneRenderer::UpdateWorldLightGrid(Renderer* renderer)
{
    const bool wanted = lightgrid::g_worldEnabled;
    if (!wanted)
    {
        worldLightGrid_->Update(WorldGridHost(renderer), false, 0u, worldGridPoints_, worldGridSpots_, {});
        return;
    }
    CPU_SCOPE(ProfilerScopes::kLightGridWorld); // the key, a rebuild when it moved, the slot's region when it lags
    if (!frame_->lightManager)
    {
        worldGridPoints_.clear();
        worldGridSpots_.clear();
    }
    const WorldLightGrid::Params params = WorldLightGrid::ParamsFor(lightgrid::g_worldMinCell, lightgrid::g_worldRes,
                                                                    lightgrid::g_worldMaxEntries, lightgrid::g_worldDropLamp);
    worldLightGrid_->Update(WorldGridHost(renderer), true, renderer->GetCurrentFrameIndex(), worldGridPoints_,
                            worldGridSpots_, params);
}

void SceneRenderer::DecideWorldLightGrid(Renderer* renderer)
{
    WorldLightGrid& wg = *worldLightGrid_;
    // The finished frames' verify counters, before this frame takes a slot.
    wg.Poll([renderer](std::uint64_t f) { return renderer->IsFrameNumberComplete(f); });
    // The table exists only while something traces (DecideRayTracing ran before, kFeatures' order).
    if (!wg.Ready() || !decisions_.rtBuildAS || !rtAs_.Bindless().Ready()) { return; }
    const UINT frameIndex = renderer->GetCurrentFrameIndex();
    rt::BindlessTable& bindless = rtAs_.Bindless();
    bindless.WriteSceneDescriptor(frameIndex, kWorldGridSlotHeaders, wg.HeadersSrv(frameIndex));
    bindless.WriteSceneDescriptor(frameIndex, kWorldGridSlotList, wg.ListSrv(frameIndex));
    decisions_.worldGrid = true;
    decisions_.worldGridDebug = decisions_.rtDebugView ? std::min(lightgrid::g_worldDebug, 2u) : 0u;
    if (!lightgrid::g_verify || !wg.EnsureCounters(WorldGridHost(renderer))) { return; }
    // The consumers this frame runs (their passes register from the same decisions): each adds into its own counters,
    // Main_LightGridCounters copies them after the last of them.
    std::uint32_t verified = 0u;
    if (decisions_.rtReflect) { verified |= 1u << WorldLightGrid::kConsumerRt; }
    if (decisions_.rtReflect && decisions_.glassRefl) { verified |= 1u << WorldLightGrid::kConsumerGlass; }
    if (decisions_.gi) { verified |= 1u << WorldLightGrid::kConsumerGi; }
    for (std::uint32_t c = 0u; c < WorldLightGrid::kConsumerCount; ++c)
    {
        if ((verified & (1u << c)) != 0u)
        {
            bindless.WriteSceneDescriptor(frameIndex, kWorldGridSlotCounters[c],
                                          wg.CountersUav(static_cast<WorldLightGrid::Consumer>(c)));
        }
    }
    decisions_.worldGridVerified = verified;
    if (verified != 0u) { wg.NoteCounters(frameIndex, renderer->GetTotalFrameNumber(), verified); }
}

bool SceneRenderer::WriteWorldLightGrid(std::uint8_t* dest, std::uint32_t consumer, std::uint32_t frameIndex,
                                        std::uint32_t points, std::uint32_t spots, std::uint32_t debugMode) const
{
    WorldLightGrid::Binding b;
    b.grid = decisions_.worldGrid;
    if (b.grid)
    {
        const rt::BindlessTable& t = rtAs_.Bindless();
        b.headersIndex = t.SceneIndex(frameIndex, kWorldGridSlotHeaders);
        b.listIndex = t.SceneIndex(frameIndex, kWorldGridSlotList);
        if (consumer < WorldLightGrid::kConsumerCount && (decisions_.worldGridVerified & (1u << consumer)) != 0u)
        {
            b.countersIndex = t.SceneIndex(frameIndex, kWorldGridSlotCounters[consumer]);
        }
    }
    b.debugMode = debugMode;
    worldLightGrid_->WriteConstants(dest, b, points, spots);
    // WriteConstants' own choice: the grid, not every lamp (wlgGrid.z 0).
    return b.grid && worldLightGrid_->ServesCounts(points, spots);
}

void SceneRenderer::DeclareWorldLightGridCounters(RenderGraphPassContext& p, std::uint32_t consumer) const
{
    if (consumer >= WorldLightGrid::kConsumerCount || (decisions_.worldGridVerified & (1u << consumer)) == 0u) { return; }
    p.Use(worldLightGrid_->Counters(static_cast<WorldLightGrid::Consumer>(consumer)), WorldLightGrid::kCountersRest);
}

// ------------------------------------------------------------------------------------------------ steps
// lighting.grid: the cells' lists, one thread a cell, from the lamps' buffers.
void SceneRenderer::BuildLightGrid(Renderer* renderer, GraphBuild& gb)
{
    if (!decisions_.lightGrid) { return; }
    gb.pLightGrid = gb.rg.AddPass2(RenderPass::Main_LightGrid, { gb.pClear },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const LightGrid& grid = *lightGrid_;
            const LampBuffers lamps = LampBuffersFor(renderer, frame_->lightManager);
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(grid.Headers(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(grid.List(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.Use(grid.Counters(), LightGrid::kCountersRest);
            ctx.NextPoint();
            const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(grid.Headers(), LightGrid::kListRest);
            ctx.Use(grid.List(), LightGrid::kListRest);
            const D3D12_CPU_DESCRIPTOR_HANDLE pointSrv = lamps.pointSrv;
            const D3D12_CPU_DESCRIPTOR_HANDLE spotSrv = lamps.spotSrv;
            return [this, renderer, point, pointRest, pointSrv, spotSrv](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassLightGrid);
                auto t = c.BeginCL();
                SetCommandListName(t.cl, c.pass);
                {
                    GPU_SCOPE(t.cl, ProfilerScopes::kPassLightGrid);
                    renderer->EmitPoint(t.cl, point);
                    renderer->BindDescriptorHeaps(t.cl);
                    const LightGrid& g = *lightGrid_;
                    const LightGrid::Shape& s = g.Frame().shape;
                    RecordComputeDispatch(renderer, t.cl, g.BuildMaterial(), LightGrid::kConstantsBytes,
                                          [&g](std::uint8_t* dest) { g.WriteConstants(dest, 0u, 1.0f); },
                                          { pointSrv, spotSrv }, { g.HeadersUav(), g.ListUav(), g.CountersUav() }, {},
                                          s.CellsX() * s.CellsY(), s.slices);
                    renderer->EmitPoint(t.cl, pointRest);
                }
                c.EndCL(t);
            };
        });
}

// lighting.counters: the verify pass (lights.gridVerify), then the counters' copy -- after every pass that adds into
// them this frame: the screen grid's build and verify pass; the world grid's consumers (L8) -- the glass reflections,
// the GI trace, and the RT trace through Main_RTResolve, which already waits for it (the trace runs on the async queue;
// no new wait between the queues).
void SceneRenderer::BuildLightGridCounters(Renderer* renderer, GraphBuild& gb)
{
    const bool screen = decisions_.lightGrid && gb.pLightGrid != GraphBuild::kNone;
    const bool world = decisions_.worldGridVerified != 0u;
    if (!screen && !world) { return; }
    auto& rg = gb.rg;
    const auto& D = gb.D;
    size_t pLast = screen ? gb.pLightGrid : GraphBuild::kNone;
    if (screen && decisions_.lightGridVerify && D.depthSRV.ptr != 0)
    {
        RenderGraph<kMainRenderGraphPassCount>::DependencyList deps;
        RenderGraph<kMainRenderGraphPassCount>::PushDependency(deps, gb.pLightGrid);
        if (gb.pGlassReflect != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(deps, gb.pGlassReflect); }
        pLast = rg.AddPass2(RenderPass::Main_LightGridVerify, deps, /*mtDeps=*/{}, {},
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const LightGrid& grid = *lightGrid_;
                const auto& DS = renderer->GetDeferredForFrame();
                const LampBuffers lamps = LampBuffersFor(renderer, frame_->lightManager);
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DS.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(grid.Headers(), LightGrid::kListRest);
                ctx.Use(grid.List(), LightGrid::kListRest);
                ctx.Use(grid.Counters(), LightGrid::kCountersRest);
                const D3D12_CPU_DESCRIPTOR_HANDLE depthSrv = DS.depthSRV;
                const D3D12_CPU_DESCRIPTOR_HANDLE pointSrv = lamps.pointSrv;
                const D3D12_CPU_DESCRIPTOR_HANDLE spotSrv = lamps.spotSrv;
                return [this, renderer, point, depthSrv, pointSrv, spotSrv](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassLightGridVerify);
                    auto t = c.BeginCL();
                    SetCommandListName(t.cl, c.pass);
                    {
                        GPU_SCOPE(t.cl, ProfilerScopes::kPassLightGridVerify);
                        renderer->EmitPoint(t.cl, point);
                        renderer->BindDescriptorHeaps(t.cl);
                        const LightGrid& g = *lightGrid_;
                        const LightGrid::Shape& s = g.Frame().shape;
                        RecordComputeDispatch(renderer, t.cl, g.VerifyMaterial(), LightGrid::kConstantsBytes,
                                              [&g](std::uint8_t* dest) { g.WriteConstants(dest, 0u, 1.0f); },
                                              { depthSrv, pointSrv, spotSrv, g.HeadersSrv(), g.ListSrv() },
                                              { g.CountersUav() }, {}, s.width, s.height);
                    }
                    c.EndCL(t);
                };
            });
    }

    RenderGraph<kMainRenderGraphPassCount>::DependencyList deps;
    const auto after = [&deps](size_t p) {
        if (p != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(deps, p); }
    };
    after(pLast);
    after(gb.pGlassReflect);
    if (world)
    {
        after(gb.pGiTrace);
        after(gb.pRtResolve);
    }
    const bool dump = screen && decisions_.lightGridDump;
    rg.AddPass2(RenderPass::Main_LightGridCounters, deps, /*mtDeps=*/{}, {},
        [this, renderer, dump, screen, world](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const LightGrid& grid = *lightGrid_;
            const WorldLightGrid& wg = *worldLightGrid_;
            const auto useWorld = [&](D3D12_RESOURCE_STATES state) {
                if (!world) { return; }
                for (std::uint32_t k = 0u; k < WorldLightGrid::kConsumerCount; ++k)
                {
                    ctx.Use(wg.Counters(static_cast<WorldLightGrid::Consumer>(k)), state);
                }
            };
            const std::uint32_t pointCopy = ctx.usePoint ? *ctx.usePoint : 0u;
            if (screen) { ctx.Use(grid.Counters(), D3D12_RESOURCE_STATE_COPY_SOURCE); }
            useWorld(D3D12_RESOURCE_STATE_COPY_SOURCE);
            if (dump)
            {
                ctx.Use(grid.Headers(), D3D12_RESOURCE_STATE_COPY_SOURCE);
                ctx.Use(grid.List(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
            ctx.NextPoint();
            const std::uint32_t pointZero = ctx.usePoint ? *ctx.usePoint : 0u;
            if (screen) { ctx.Use(grid.Counters(), D3D12_RESOURCE_STATE_COPY_DEST); }
            useWorld(D3D12_RESOURCE_STATE_COPY_DEST);
            if (dump)
            {
                ctx.Use(grid.Headers(), LightGrid::kListRest);
                ctx.Use(grid.List(), LightGrid::kListRest);
            }
            ctx.NextPoint();
            const std::uint32_t pointRest = ctx.usePoint ? *ctx.usePoint : 0u;
            if (screen) { ctx.Use(grid.Counters(), LightGrid::kCountersRest); }
            useWorld(WorldLightGrid::kCountersRest);
            const std::uint32_t slot = renderer->GetCurrentFrameIndex();
            return [this, renderer, dump, screen, world, slot, pointCopy, pointZero, pointRest](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassLightGridCounters);
                auto t = c.BeginCL();
                SetCommandListName(t.cl, c.pass);
                {
                    GPU_SCOPE(t.cl, ProfilerScopes::kPassLightGridCounters);
                    renderer->EmitPoint(t.cl, pointCopy); // the counters (and the dump's cells and list) -> COPY_SOURCE
                    if (screen) { lightGrid_->RecordCountersCopy(t.cl, slot, dump); }
                    if (world) { worldLightGrid_->RecordCountersCopy(t.cl, slot); }
                    renderer->EmitPoint(t.cl, pointZero); // the counters -> COPY_DEST (the cells and the list at rest)
                    if (screen) { lightGrid_->RecordCountersZero(t.cl); }
                    if (world) { worldLightGrid_->RecordCountersZero(t.cl); }
                    renderer->EmitPoint(t.cl, pointRest); // the counters back at rest for the next frame's adds
                }
                c.EndCL(t);
            };
        });
}

// lighting.gridDebug: the heat map over the lit frame (UE r.Forward.LightGridDebug), before the metering and DLSS.
void SceneRenderer::BuildLightGridDebug(Renderer* renderer, GraphBuild& gb)
{
    if (!decisions_.lightGrid || decisions_.lightGridDebug == 0u || gb.pLightGrid == GraphBuild::kNone) { return; }
    const auto& D = gb.D;
    const std::uint32_t mode = decisions_.lightGridDebug;
    // Display-referred, written before the tone curve: scaled by what the tonemap still applies (the selection
    // outline's rule, Pass_SelectionOutline) -- 1 when pre-exposed, 1 / the exposure multiplier when not.
    float colourScale = 1.0f;
    if (!render::g_preExposureEnabled && frame_->cameraExposure.enabled)
    {
        const ExposureMetering& metering = renderer->Exposure();
        if (metering.IsReady())
        {
            const float ev = metering.LatestReadback().adaptedEv100;
            const float m = std::isfinite(ev) ? render::ExposureMultiplierFromEv100(ev) : 0.0f;
            if (std::isfinite(m) && m > 0.0f) { colourScale = 1.0f / std::max(m, 1.0e-8f); }
        }
    }
    gb.pSelectionOutline = gb.rg.AddPass2(RenderPass::Main_LightGridDebug, { gb.pSelectionOutline, gb.pLightGrid },
        /*mtDeps=*/{},
        { { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
        [this, renderer, mode, colourScale](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const LightGrid& grid = *lightGrid_;
            const auto& DS = renderer->GetDeferredForFrame();
            ctx.UseDeclared();
            ctx.Use(grid.Headers(), LightGrid::kListRest);
            const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            const D3D12_CPU_DESCRIPTOR_HANDLE depthSrv = DS.depthSRV;
            const D3D12_CPU_DESCRIPTOR_HANDLE sceneUav = DS.sceneUAV;
            ID3D12Resource* scene = DS.scene.Get();
            return [this, renderer, point, mode, colourScale, depthSrv, sceneUav, scene](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassLightGridDebug);
                auto t = c.BeginCL();
                SetCommandListName(t.cl, c.pass);
                {
                    GPU_SCOPE(t.cl, ProfilerScopes::kPassLightGridDebug);
                    renderer->EmitPoint(t.cl, point);
                    renderer->BindDescriptorHeaps(t.cl);
                    const LightGrid& g = *lightGrid_;
                    const LightGrid::Shape& s = g.Frame().shape;
                    // `scene`: the UAV barrier after it (the selection outline's).
                    RecordComputeDispatch(renderer, t.cl, g.HeatMaterial(), LightGrid::kConstantsBytes,
                                          [&g, mode, colourScale](std::uint8_t* dest) { g.WriteConstants(dest, mode, colourScale); },
                                          { depthSrv, g.HeadersSrv() }, { sceneUav }, {}, s.width, s.height, scene);
                }
                c.EndCL(t);
            };
        });
}
