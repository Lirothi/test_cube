// R2 (docs/scene_renderer_refactor_plan.md): after the scene is lit: metering, the upscale, the tone curve and the debug blits.
//
// Moved out of SceneRenderer.cpp VERBATIM — same class, same methods, one subject per
// file. The include block is the one the original file carries; trimming it per TU is
// deliberately NOT part of this step, because an unused include is not a defect and a
// trimmed one is a second thing to review.

#include "rendering/scene/SceneRenderer.h"
#include "rendering/core/RenderStats.h"
#include "core/logging/Log.h"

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
#include "ui/ImGuiRenderer.h" // R4.3: renderer.ImGui()
#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <string>
#include <string_view>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <initializer_list>
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include <optional>
using namespace scene_internal;

// ---- Pass_DebugPreview ----
void SceneRenderer::Pass_DebugPreview(Renderer* renderer, RenderGraphPassContext ctx, uint32_t point,
                                      bool sourceInGraph)
{
    const auto& D = renderer->GetDeferredForFrame();
    const Renderer::DebugPreviewRequest& req = renderer->DebugPreviewRequestRef();

    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassDebug);
        renderer->EmitPoint(t.cl, point); // the preview -> UAV; a source the graph models -> readable

        // A source the graph does not model is borrowed: canonical -> readable, and put back below.
        const D3D12_RESOURCE_STATES srcCanonical = renderer->GetCanonicalState(req.resource);
        if (!sourceInGraph)
        {
            Renderer::TransitionExplicit(t.cl, req.resource, srcCanonical,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        // A one-off SRV for exactly the view the inspector asked for (mip + channel swizzle).
        const D3D12_CPU_DESCRIPTOR_HANDLE srcSrv =
            renderer->MakeDebugPreviewSourceSrv(req.resource, req.srv);

        DebugPreviewConstants c{};
        c.previewSize = uint2{ kDebugPreviewSize, kDebugPreviewSize };
        c.gain = req.gain;
        c.stretch = req.stretch ? 1u : 0u;
        c.showAlpha = req.showAlpha ? 1u : 0u;

        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp() };
        RecordComputeDispatch(renderer, t.cl, resources_.GetDebugPreviewMaterial().get(),
            resources_.GetDebugPreviewCBSizeBytes(),
            [&](uint8_t* dest) { resources_.WriteDebugPreviewConstants(c, dest); },
            { srcSrv },
            { D.debugPreviewUAV },
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            kDebugPreviewSize, kDebugPreviewSize,
            D.debugPreview.Get());

        if (!sourceInGraph)
        {
            Renderer::TransitionExplicit(t.cl, req.resource,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcCanonical);
        }

        // ...and the preview itself back to shader-readable for ImGui (a modelled source to its canonical).
        renderer->EmitPoint(t.cl, point + 1u);
    }
    ctx.EndCL(t);
}

// P6C. Builds the whole mip chain in one command list: one dispatch per level, each reading the
// previous level through its UAV and separated by a UAV barrier. One dispatch per mip rather than
// UE's four-mips-per-dispatch groupshared reduction -- the levels are tiny and the barriers are
// cheap, and this version can be checked against a CPU reduction line for line. If the build ever
// measures as significant, the batched form is a drop-in replacement for this loop.

// ---- Pass_ExposureMetering ----
void SceneRenderer::Pass_ExposureMetering(Renderer* renderer, RenderGraphPassContext ctx,
    const ExposurePoints& pts)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassExposureMetering);
        // UNCONDITIONAL, and it has to be: this hands `scene` to the metering read on every
        // frame, including the ones where the camera is dormant and nothing else happens here.
        renderer->EmitPoint(t.cl, pts.apply);

        // Dormant camera (or metering not ready): no dispatches at all. The pass still exists in
        // the graph so its shape (and the barrier compile's cache key) does not change frame to
        // frame; what it costs then is one empty command list, not GPU work. The decision itself
        // is the builder's — see ExposurePoints.
        if (!pts.meter)
        {
            break;
        }

        ExposureMetering& metering = renderer->Exposure();
        auto clearMat = resources_.GetExposureClearMaterial();
        auto buildMat = resources_.GetExposureBuildMaterial();
        auto solveMat = resources_.GetExposureSolveMaterial();

        // P16.1 INSTRUMENT. The peak luminance actually written to scene colour, read from the
        // histogram the metering already builds -- nothing extra is computed. This is the number
        // pre-exposure has to move: raw radiance today, near 1 afterwards, and the FP16 target it
        // is written to tops out at 65504 either way.
        //
        // Printed to the nearest STOP so a settled scene emits one line: DiagLogOnce dedupes by the
        // exact string, and an unrounded value changes every frame.
        {
            static float bins[ExposureMetering::kHistogramBins] = {};
            UINT total = 0;
            if (metering.LatestHistogram(bins, ExposureMetering::kHistogramBins, &total) && total > 0)
            {
                int top = -1;
                for (int i = static_cast<int>(ExposureMetering::kHistogramBins) - 1; i >= 0; --i)
                {
                    if (bins[i] > 0.0f) { top = i; break; }
                }
                if (top >= 0)
                {
                    const float minLog = ExposureMeteringConstants::kHistogramMinLogLum;
                    const float maxLog = ExposureMeteringConstants::kHistogramMaxLogLum;
                    const float f = (static_cast<float>(top) + 0.5f) /
                                    static_cast<float>(ExposureMetering::kHistogramBins - 1u);
                    const float logLum = minLog + f * (maxLog - minLog);
                    // The histogram is built from scene colour with the pre-exposure DIVIDED BACK
                    // OUT (it has to be, or the metering feeds itself), so what it reports is the
                    // scene's own radiance either way -- it cannot see the gate. The number the
                    // gate actually moves is the one STORED in the FP16 target, which is that peak
                    // times the factor, so both are printed along with the factor itself. Without
                    // the factor on the line there is no evidence in the log that the gate was
                    // even live, and a transparent A/B would be indistinguishable from a vacuous
                    // one.
                    const float preExpLog = std::log2(std::max(preExposure_, 1.0e-8f));
                    // P16.2: the METERED EV100 next to it, because that is the number the unit
                    // claim is falsifiable against -- physical light units mean a sunlit scene must
                    // meter near a real photographic EV (sunny-16 territory, 14-15), not the 4 this
                    // engine has been sitting at. Quantised to half a stop so a settled frame emits
                    // one line through DiagLogOnce instead of one per adaptation step.
                    const float ev = metering.LatestReadback().adaptedEv100;
                    char msg[260];
                    std::snprintf(msg, sizeof(msg),
                                  "[p16] scene peak luminance ~2^%.0f = %.0f raw"
                                  "   metered EV100 %.1f   preExposure ~2^%.0f   stored ~2^%.0f"
                                  "   (FP16 ceiling 65504)\n",
                                  std::floor(logLum), std::exp2(std::floor(logLum)),
                                  std::isfinite(ev) ? std::round(ev * 2.0f) * 0.5f : 0.0f,
                                  std::floor(preExpLog), std::floor(logLum + preExpLog));
                    // One record per DISTINCT quantised state (logging plan L6; this used to
                    // dedupe through the barrier-diagnostics sink). The peak flips between two
                    // stops on an unsettled scene, so "on change" would print every frame.
                    LOG_INFO_ONCE_PER_MESSAGE(logging::LogCategory::Render, "{}", msg);
                }
            }
        }

        const auto& D = renderer->GetDeferredForFrame();
        renderer->BindDescriptorHeaps(t.cl);
        const auto samplers = std::array{ *SamplerManager::LinearClamp() };
        const D3D12_GPU_DESCRIPTOR_HANDLE samplerTable =
            renderer->GetSamplerManager()->GetTable(renderer, samplers);

        // 1) Zero the bins. A dedicated dispatch rather than ClearUnorderedAccessViewUint, which
        // needs a shader-visible descriptor for the UAV and rejects some buffer layouts outright.
        // One 8x8 group covering 256 bins is not worth optimising further.
        // The clear never reads t0, but CSClear shares CSBuild's root signature, which DECLARES the
        // SRV table -- and a declared table left unbound is what Material::Bind reports as
        // "UNBOUND SRV table at root index 1" (and what GBV calls an uninitialised root argument).
        // Binding the same scene SRV the build binds costs one staged descriptor and keeps the two
        // dispatches binding identically, as the shader's own header promises.
        // t1: the traced sky visibility for the open-sky share; untraced, the scene stands in (the
        // table is positional and declared whole) and the build is told not to read it.
        const bool skyVisValid = SkyVisApplied() && D.skyVisSRV.ptr != 0; // traced, or its fallback from above
        const D3D12_CPU_DESCRIPTOR_HANDLE openSkySrv = skyVisValid ? D.skyVisSRV : D.sceneSRV;
        RecordComputeDispatch(renderer, t.cl, clearMat.get(),
            { D.sceneSRV, openSkySrv }, { metering.HistogramUav() }, samplerTable,
            kComputeDispatchGroupSize, kComputeDispatchGroupSize,
            metering.HistogramResource());

        // The histogram build and the solve read one shared block, so it is filled before either
        // dispatch -- the metering mask belongs to the build, the percentiles to the solve.
        ExposureMeteringConstants constants{};
        const render::CameraExposureSettings& settings = frame_->cameraExposure;
        constants.maskStrength = settings.meterMaskStrength;
        constants.maskInnerRadius = settings.meterMaskInnerRadius;
        constants.maskOuterRadius = settings.meterMaskOuterRadius;
        constants.maskSkyBias = settings.meterMaskSkyBias;
        constants.skyVisValid = skyVisValid ? 1u : 0u;

        // 2) Accumulate. The source is the scene-referred HDR image BEFORE the tone curve and
        // before any exposure has been applied to it.
        const UINT histogramCb = resources_.GetExposureHistogramCBSizeBytes();
        RecordComputeDispatch(renderer, t.cl, buildMat.get(), histogramCb,
            [this, &constants](uint8_t* dest) {
                resources_.WriteExposureHistogramConstants(constants, dest);
            },
            { D.sceneSRV, openSkySrv }, { metering.HistogramUav() }, samplerTable,
            ExposureMeteringConstants::kSampleGridX, ExposureMeteringConstants::kSampleGridY,
            metering.HistogramResource());

        // 2b) P3B base log-luminance for local exposure. Written here rather than in a pass of
        // its own because it reads exactly the source the histogram just read, so it costs no
        // extra command list, barrier or scheduling node.
        if (auto baseLumMat = pts.baseLum ? resources_.GetExposureBaseLumMaterial() : nullptr)
        {
            // Its UAV state was declared at `apply` and emitted with it, so there is nothing to
            // ask for here. UE's blurred log luminance in three dispatches (exposure_baselum_cs):
            // log2 of the linear mean, then their Gaussian along x into the intermediate and along
            // y back. The radius is their GetBlurRadius in this grid's texels:
            // width * LocalExposureBlurredLuminanceKernelSizePercent / 100 * 0.5.
            const float blurRadius = static_cast<float>(ExposureMetering::kBaseLumWidth) *
                std::clamp(settings.localBlurredKernelPercent, 0.0f, 100.0f) * 0.01f * 0.5f;
            const auto baseLumStage = [&](uint32_t stage, ID3D12Resource* written) {
                RecordComputeDispatch(renderer, t.cl, baseLumMat.get(),
                    resources_.GetExposureBaseLumCBSizeBytes(),
                    [this, stage, blurRadius](uint8_t* dest) {
                        resources_.WriteExposureBaseLumConstants(dest, stage, blurRadius);
                    },
                    { D.sceneSRV }, { metering.BaseLumUav(), metering.BaseLumBlurUav() }, samplerTable,
                    ExposureMetering::kBaseLumWidth, ExposureMetering::kBaseLumHeight,
                    written);
            };
            baseLumStage(0u, metering.BaseLumResource());
            baseLumStage(1u, metering.BaseLumBlurResource());
            baseLumStage(2u, metering.BaseLumResource());
            // 2c) P3B bilateral grid, UE's LocalExposure texture: one 8x8 group per 64x64 tile of
            // the fixed virtual input, so the dispatch is (tiles x 8) wide -- RecordComputeDispatch
            // divides by 8 and lands on exactly one group per tile.
            if (auto bilateralMat = pts.bilateral ? resources_.GetExposureBilateralMaterial() : nullptr)
            {
                RecordComputeDispatch(renderer, t.cl, bilateralMat.get(),
                    resources_.GetExposureBilateralCBSizeBytes(),
                    [this](uint8_t* dest) { resources_.WriteExposureBilateralConstants(dest); },
                    { D.sceneSRV }, { metering.BilateralGridUav() }, samplerTable,
                    ExposureMetering::kBilateralTilesX * kComputeDispatchGroupSize,
                    ExposureMetering::kBilateralTilesY * kComputeDispatchGroupSize,
                    metering.BilateralGridResource());
            }
            // Straight back to its resting READ state, so the tonemap samples it with no barrier.
            // The grid rides the same point.
            renderer->EmitPoint(t.cl, pts.baseLumRead);
        }

        // 3) Solve + adapt.
        // The player's brightness (render::g_playerExposureEv) on top of the level's, in both modes.
        constants.compensationEv = settings.compensationEv + render::g_playerExposureEv;
        constants.manualCompensationEv = settings.manualCompensationEv + render::g_playerExposureEv; // P16.13
        constants.minEv100 = settings.minEv100;
        constants.maxEv100 = settings.maxEv100;
        constants.lowPercentile = settings.lowPercentile;
        constants.highPercentile = settings.highPercentile;
        constants.speedUp = settings.speedUp;
        constants.speedDown = settings.speedDown;
        // P16.6: derived from the camera, never authored. The shader is unchanged -- it still
        // receives one EV -- so the three settings agree with it by construction.
        constants.manualEv100 = render::Ev100FromCamera(
            settings.apertureFStop, settings.shutterSpeedSec, settings.isoSensitivity);
        constants.autoExposure = settings.autoExposure ? 1u : 0u;
        constants.blackBucketInfluence = settings.blackBucketInfluence;
        // Time-of-day E1: the compensation curve, points 0-3 in the A quarters, 4-7 in the B, 8-11 in the C.
        constants.curvePoints = std::min(settings.exposureCurvePoints, render::CameraExposureSettings::kExposureCurveMaxPoints);
        for (std::uint32_t i = 0; i < constants.curvePoints; ++i)
        {
            float* const ev[3] = { constants.curveEvA, constants.curveEvB, constants.curveEvC };
            float* const comp[3] = { constants.curveCompA, constants.curveCompB, constants.curveCompC };
            ev[i / 4u][i & 3u] = settings.exposureCurveEv[i];
            comp[i / 4u][i & 3u] = settings.exposureCurveComp[i];
        }
        constants.nightSteady[0] = settings.nightSteadyEv100;
        constants.nightSteady[1] = settings.nightSteadyFollow;
        constants.nightSteady[2] = settings.nightSteadyWeight;
        constants.nightSteady[3] = settings.nightExposureEv;
        // The open-sky share's smoothing, so a few frames of a wall do not move it; how fast the camera
        // then follows it is the adaptation's speeds (exposure_solve_cs.hlsl).
        constexpr float kOpenSkySmoothingSeconds = 0.5f;
        constants.nightOpenSky[0] = settings.nightOpenSkyFrom;
        constants.nightOpenSky[1] = settings.nightOpenSkyFull;
        constants.nightOpenSky[2] = kOpenSkySmoothingSeconds;
        constants.nightOpenSky[3] = settings.nightIndoorLift;
        constants.startDistance = settings.adaptationStartDistance;
        // Slope-match factors for the hybrid adaptation, derived exactly as UE derives them: make
        // the exponential's slope equal the linear's at the switch point so the two halves join
        // without a visible change of rate. Evaluated at a small fixed dt rather than taking the
        // limit, which is what UE does and is accurate enough at any real frame rate.
        {
            constexpr float kFrameTimeEps = 1.0f / 60.0f;
            const auto slopeMatch = [](float speed, float startDistance)
            {
                const float safeSpeed = std::max(speed, 0.001f);
                const float startTime = startDistance / safeSpeed;
                const float denom = (1.0f - std::exp2(-kFrameTimeEps * safeSpeed)) * startTime;
                return (denom > 1e-8f) ? (kFrameTimeEps / denom) : 1.0f;
            };
            constants.exponentialUpM = slopeMatch(settings.speedUp, constants.startDistance);
            constants.exponentialDownM = slopeMatch(settings.speedDown, constants.startDistance);
        }

        // Plan section 6.2: cap the adaptation delta so a debugger pause or a long level load does
        // not resolve into one instantaneous jump the moment rendering resumes.
        constexpr double kMaxAdaptationDeltaSeconds = 0.1;
        const double now = GetTimeSeconds();
        const double rawDelta = lastExposureTimeSeconds_ >= 0.0 ? (now - lastExposureTimeSeconds_) : 0.0;
        lastExposureTimeSeconds_ = now;
        constants.deltaTime = static_cast<float>(
            std::clamp(rawDelta, 0.0, kMaxAdaptationDeltaSeconds));

        // Consume rather than peek: the reset is a one-shot edge (level load, resize, teleport,
        // first frame), and leaving it latched would pin the camera to the metered target forever.
        constants.resetHistory = metering.ConsumeResetRequest() ? 1u : 0u;

        const UINT solveCb = resources_.GetExposureSolveCBSizeBytes();
        RecordComputeDispatch(renderer, t.cl, solveMat.get(), solveCb,
            [this, &constants](uint8_t* dest) { resources_.WriteExposureSolveConstants(constants, dest); },
            { metering.HistogramSrv() }, { metering.ExposureUav() }, samplerTable,
            kComputeDispatchGroupSize, kComputeDispatchGroupSize,
            metering.ExposureResource());

        // 4) Round-trip the exposure record and the histogram bins to a readback ring, so the dev
        // window can show the adapted EV and PLOT the histogram. Without it the metering knobs are
        // being tuned blind -- the percentile sliders in particular are meaningless if you cannot
        // see the distribution they are clipping.
        // Its own point, AFTER the solve — see ExposurePoints for what sharing one with the
        // base-luminance restore actually did.
        renderer->EmitPoint(t.cl, pts.copySrc);
        metering.RecordReadbackCopy(t.cl);
        renderer->EmitPoint(t.cl, pts.restore);
    } while (false);
    ctx.EndCL(t);
}

// P8 -- the bloom pyramid, recorded into the tonemap pass's own command list.
//
// Three stages, one shader, one PSO (bloom_cs.hlsl selects on `stage`):
//   setup      the exposed HDR image, thresholded, into down[0]
//   downsample down[i-1] -> down[i], the 13-tap filter, Karis-averaged on the first level only
//   upsample   up[i+1] tented + down[i] -> up[i], walking back to mip 0
//
// The levels talk to each other through their own UAVs and are separated by UAV BARRIERS, not
// transitions -- identical to Pass_Hzb, and for the identical reason. The two chain transitions
// (in and out of UNORDERED_ACCESS) are the pair declared in the tonemap Prepare.
//
// NO EARLY RETURN: every gate was evaluated into `bloomActive_` before the graph was built, and the
// Prepare declared from that same flag. Stopping half way here would leave a declared barrier point
// unemitted.
// The thresholded DOWN chain, shared by both bloom methods.
//
// It lived inside Bloom_Build until the convolution's ghosts needed it. Those are gathered copies
// of the frame, and while they read the frame DIRECTLY they came out sharp -- a copy of a sharp
// image is sharp, and it reads as a picture pasted over the scene rather than as an optical
// artefact. A real ghost is defocused by the aperture, and a mip chain IS that defocus,
// prefiltered. UE source their flares from this same chain, for the same reason.

// ---- Pass_Dlss + Pass_Tonemap ----
void SceneRenderer::Pass_Dlss(Renderer* renderer, RenderGraphPassContext ctx, const DlssPoints& pts)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassDlss);
        // The three inputs to their read states and the output to UAV — the states DlssHandler
        // then hands to Streamline through its COMMON bracket.
        renderer->EmitPoint(t.cl, pts.apply);
        renderer->EvaluateDLSS(t.cl);
        // ...and the upscaled image shader-readable for the tonemap, which is being recorded on
        // another thread right now and was promised exactly this.
        renderer->EmitPoint(t.cl, pts.output);
    }
    ctx.EndCL(t);
}

void SceneRenderer::Pass_Tonemap(Renderer* renderer, RenderGraphPassContext ctx,
    const TonemapPoints& pts)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassTonemap);
        const auto& D = renderer->GetDeferredForFrame();
        // pass-flow S8: the body names no resource and no state. Every gate below is a value the
        // builder decided and declared from — including `ranDlss`, which since the DLSS split is a
        // PREDICTION Main_DLSS was built from rather than a result read out of the evaluate.
        renderer->EmitPoint(t.cl, pts.apply);
        // With DLSS on, the upscale pass hands depth + velocity back as a side effect of consuming
        // them and this point is empty; with it off nothing else would, and the frame would end
        // with the forward targets still bound. The marker is emitted either way — an empty point
        // is a pure advance.
        renderer->EmitPoint(t.cl, pts.source);

        renderer->BindDescriptorHeaps(t.cl);

        auto tonemapMaterial = resources_.GetTonemapMaterial();
        if (!tonemapMaterial)
        {
            break;
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE tonemapSrc = pts.ranDlss ? D.dlssOutputSRV : D.sceneSRV;
        const auto tonemapSamplers = std::array{ *SamplerManager::LinearClamp() };
        // The sun probe: the sun disc metered once into the metering record for the glare (inside
        // the bloom below) and the corona (the tone curve) to read -- before both, bloom or not.
        // It writes the exposure buffer, which this pass already declares at UNORDERED_ACCESS. It reads
        // the scene before the upscaler (the graph declares that read); the upscaled frame is the A/B.
        const bool probeAfterDlss = pts.ranDlss && frame_->settings.sunProbeAfterDlss;
        bloom_.RecordSunProbe(renderer, t.cl, probeAfterDlss ? tonemapSrc : D.sceneSRV, /*jittered*/ !probeAfterDlss);
        // The debug pixel probe (MCP get_readouts) writes the same record; off unless asked for.
        bloom_.RecordPixelProbe(renderer, t.cl, tonemapSrc, /*afterBloom*/ false);
        // P8: build the bloom pyramid off whatever the tonemap is about to read — the upscaled
        // image when DLSS runs, which the submission order guarantees is finished on the GPU
        // before this list executes.
        // pass-flow S8: `pts.bloom` and `pts.convolution` ARE the settings, read once by the
        // builder — the body no longer asks `bloomActive_` or the method a second time.
        if (pts.bloom)
        {
            // The CPU cost of RECORDING the bloom, which is the wide unnamed block after
            // DLSS::Evaluate on the CPU timeline -- the GPU side already has its own scope.
            // R3: which method runs is the subsystem's own decision, the one its points were
            // declared from — this body no longer chooses.
            CPU_SCOPE(ProfilerScopes::kTonemapBloomRecord);
            bloom_.SetLocalExposureGrid(pts.bilateral);
            // The convolution reads the scene before DLSS when asked (BloomSettings::convBeforeUpscale);
            // the graph declares that read (BuildTonemap below, the tonemap's source).
            bloom_.SetConvolutionInput((pts.ranDlss && frame_->settings.bloom.convBeforeUpscale)
                                           ? D.sceneSRV : tonemapSrc);
            bloom_.Record(renderer, t.cl, tonemapSrc, pts.bloom_);
            // Probe source 2: the bloom target the tone curve is about to add (shader-readable here).
            bloom_.RecordPixelProbe(renderer, t.cl, D.bloomUpSRV, /*afterBloom*/ true);
        }
        const D3D12_GPU_DESCRIPTOR_HANDLE samplerTable = renderer->GetSamplerManager()->GetTable(renderer, tonemapSamplers);
        // P2: exposure is applied here — after the DLSS resolve above, before the tone curve.
        // The buffer is bound even while dormant so the descriptor table shape is constant; the
        // shader multiplies by a literal 1.0 when the flag is 0.
        ExposureMetering& metering = renderer->Exposure();
        const bool applyExposure = frame_->cameraExposure.enabled && metering.IsReady();
        const UINT tonemapCb = resources_.GetTonemapCBSizeBytes();
        {
        CPU_SCOPE(ProfilerScopes::kTonemapCurveRecord);
        GPU_SCOPE(t.cl, ProfilerScopes::kTonemapCurve);
        RecordComputeDispatch(renderer, t.cl, tonemapMaterial.get(), tonemapCb,
            [this, applyExposure, bloomRan = pts.bloom, bilateralRan = pts.bilateral](uint8_t* dest) {
                // Taken from the GATE, not from the setting: if the chain did not run this frame
                // the target holds the previous frame's image (or nothing at all), and a non-zero
                // scatter here would composite it.
                const BloomApplyConstants apply =
                    bloomRan ? bloom_.ApplyConstants() : BloomApplyConstants{};
                // Same rule for the grid: not built this frame -> a pure-blur blend, never sliced.
                resources_.WriteTonemapConstants(applyExposure, frame_->colorPipeline,
                                                 frame_->cameraExposure, apply, bilateralRan,
                                                 bloom_.SunRays(), dest);
            },
            { tonemapSrc, metering.BaseLumSrv(), D.bloomUpSRV, metering.BilateralGridSrv(),
              bloom_.CoronaSrv(D.bloomUpSRV) },
            { D.tonemapUAV, metering.ExposureUav() }, samplerTable,
            renderer->GetWidth(), renderer->GetHeight(),
            D.tonemap.Get());
        }

        CPU_SCOPE(ProfilerScopes::kTonemapTailRecord);
        // pass-flow S8: `pts.fxaa` is the SAME conjunction the builder declared from (material, CB
        // size, a non-zero output size and the setting). It used to be evaluated here and again in
        // the Prepare, and the two agreeing was the only thing keeping the resolve source's
        // barriers matched to the resolve source the body actually picked.
        auto fxaaMaterial = resources_.GetFxaaMaterial();
        const UINT fxaaCbSize = resources_.GetFxaaCBSizeBytes();
        if (pts.fxaa)
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kTonemapFxaa);
            renderer->EmitPoint(t.cl, pts.fxaaRead);

            const float width = static_cast<float>(renderer->GetWidth());
            const float height = static_cast<float>(renderer->GetHeight());
            const float2 invResolution = float2(width > 0.0f ? 1.0f / width : 0.0f, height > 0.0f ? 1.0f / height : 0.0f);
            // FXAA 3.11 tuning parameters. These map 1:1 with the reference shader controls:
            //   * subpix: linear blend between the original color and FXAA output. 1.0 reproduces the
            //             stock look; lower values bias towards the unfiltered image for extra
            //             sharpness.
            //   * edgeThreshold: relative luminance contrast required to trigger FXAA (default 1/8).
            //   * edgeThresholdMin: absolute minimum contrast to treat as an edge (default 1/24).
            const float subpix = 1.0f;
            const float edgeThreshold = 0.125f;
            const float edgeThresholdMin = 0.0416667f;

            FxaaPassConstants fxaaConstants{};
            fxaaConstants.invResolution = invResolution;
            fxaaConstants.subpix = subpix;
            fxaaConstants.edgeThreshold = edgeThreshold;
            fxaaConstants.edgeThresholdMin = edgeThresholdMin;

            RecordComputeDispatch(renderer, t.cl, fxaaMaterial.get(), fxaaCbSize,
                [&](uint8_t* dest) { resources_.WriteFxaaConstants(fxaaConstants, dest); },
                { D.tonemapSRV }, { D.fxaaUAV }, samplerTable,
                renderer->GetWidth(), renderer->GetHeight(),
                D.fxaa.Get());
        }

        ID3D12Resource* const backbuffer = renderer->GetCurrentBackbuffer();
        ID3D12Resource* const resolveSource = pts.fxaa ? D.fxaa.Get() : D.tonemap.Get();
        if (pts.resolve)
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kTonemapResolve);
            renderer->EmitPoint(t.cl, pts.resolveCopy);
            // The backbuffer's state cycle is owned OUTSIDE the graph and is fully determined:
            // RecordBindAndClear takes it PRESENT -> RENDER_TARGET at the top of the frame and the
            // present epilogue takes it back, both with hand-rolled barriers. So the resolve knows
            // its own before-states and needs no state tracking -- this pair was the LAST client of
            // ResourceStateTracker, and converting it is what let the tracker be deleted.
            Renderer::TransitionExplicit(t.cl, backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                         D3D12_RESOURCE_STATE_COPY_DEST);
            t.cl->CopyResource(backbuffer, resolveSource);
            // The resolve source back to UAV — and `tonemap` with it when FXAA ran, which is the
            // one that used to be asked for by a trailing named Transition with no point behind
            // it: on the FXAA path the pass ended with `tonemap` left shader-readable instead of
            // at its canonical UAV, because the restore point only ever named the resolve source.
            renderer->EmitPoint(t.cl, pts.resolveBack);
            Renderer::TransitionExplicit(t.cl, backbuffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    } while (false);

    ctx.EndCL(t);
}

// Which resource + SRV the fullscreen debug blit shows, from SceneRenderSettings::debugTexTarget.
// One function so the pass body and its declaration list cannot disagree about the answer.

// ---- PickDebugTexTarget + Pass_Debug ----
SceneRenderer::DebugTexPick SceneRenderer::PickDebugTexTarget(
    const render::DeferredTargets& D, int index)
{
    switch (index)
    {
    case 1: return { D.gtao.Get(), D.gtaoSRV };
    case 2: return { D.gtaoFiltered.Get(), D.gtaoFilteredSRV };
    case 3: return { D.gtaoHistory.Get(), D.gtaoHistorySRV };
    case 4: return { D.gtaoUpsampled.Get(), D.gtaoUpsampledSRV };
    case 5: return { D.hzb.Get(), D.hzbSRV };     // P6C, mip chosen by debugTexMip
    case 6: return { D.depth.Get(), D.depthSRV }; // the pyramid's source, for checking it against
    // CLOSEST is retained as a debug/P9 resource; the current UE SSR path reads FURTHEST instead.
    case 7: return { D.hzbClosest.Get(), D.hzbClosestSRV };
    // The reflection buffer itself, shown as ALPHA = the ray's visibility. This is the only view
    // that answers "did the ray find anything" WITHOUT the answer being filtered through shading,
    // the glossy blur and compose -- which is what a tracer A/B actually needs to compare.
    case 8: return { D.reflection.Get(), D.reflectionSRV };
    // The G-buffer as the frame ENDS, i.e. with the water's layer on top (plan S1): the normal as
    // colour, the shading model (GBAux.b x5: water white), and GBAux ALPHA = the water's reflection weight.
    case 9: return { D.gb1.Get(), D.gbSRV[1] };
    case 10: return { D.gbAux.Get(), D.gbAuxSRV };
    case 11: return { D.gbAux.Get(), D.gbAuxSRV };
    // Plan S3: the water's raw screen-space trace, ALPHA = did the ray hit (reflection resolution), and
    // GB0 ALPHA = the packed roughness the water traced with (metal 0, so it reads as ~roughness).
    case 12: return { D.oceanReflection.Get(), D.oceanReflectionSRV };
    case 13: return { D.gb0.Get(), D.gbSRV[0] };
    default: return { D.shadow, D.shadowSRV }; // S3.5: non-owning alias, already a raw pointer
    }
}

// `on`, `pick` and `canonical` are decided in Render(), where the declarations are made from the
// same values — the body must not re-derive them, or the two could disagree and the pass would emit
// barriers for a resource it never touches.
void SceneRenderer::Pass_Debug(Renderer* renderer, RenderGraphPassContext ctx,
    const DebugTexPick& pick, const DebugBlitPoints& pts)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassDebug);
        // The blit reads in a PIXEL shader while these targets rest NON_PIXEL readable, so the
        // state has to be declared. It did not used to be: the pass read the shadow atlas with no
        // declaration at all and got away with it.
        renderer->EmitPoint(t.cl, pts.read);
        renderer->RecordBindDefaultsNoClear(t.cl);

        auto h = renderer->GetRenderContextPool()->Acquire();
        auto& rc = h.ref();

        // Mip selection + the depth stretch. Reversed-Z device depth would otherwise blit as a
        // black rectangle, and an unreadable debug view is not a debug view.
        struct DebugTexCB
        {
            std::uint32_t mipLevel;
            std::uint32_t depthStretch;
            std::uint32_t channel; // 0 R, 1 G, 2 B, 3 A, 4 RGB (debug_texture.hlsl)
            float gain;
        } cb{};
        const int target = frame_->settings.debugTexTarget;
        // The depth-like targets: both pyramids and the depth buffer they come from. Keep this ONE
        // predicate -- when the closest pyramid was added as target 7 and only this list was
        // missed, its capture came out with a value range of 0..2/255 and read as a broken
        // reduction rather than as an unstretched one.
        const bool depthLike = (target == 5 || target == 6 || target == 7);
        cb.mipLevel = static_cast<std::uint32_t>(std::max(0, frame_->settings.debugTexMip));
        cb.depthStretch = depthLike ? 1u : 0u;
        // Reflection hit mask / water reflection weight are ALPHA, the normal is colour, and GBAux.b is
        // the shading model x5 (water = white). Everything else shows red.
        cb.channel = (target == 8 || target == 11 || target == 12 || target == 13) ? 3u
                   : (target == 9) ? 4u : (target == 10) ? 2u : 0u;
        cb.gain = (target == 10) ? 5.0f : 1.0f;
        {
            auto cbAlloc = renderer->GetFrameResource()->AllocDynamic(
                sizeof(DebugTexCB), render::kConstantBufferAlignment);
            std::memcpy(cbAlloc.cpu, &cb, sizeof(cb));
            rc.cbv[0] = cbAlloc.gpu;
        }

        rc.srvTable[0] = renderer->StageSrvUavTable({ pick.srv }).gpu; // t0
        // POINT for the depth-like targets: they are inspected texel by texel (and verified against
        // a CPU reduction), and a linear stretch would blend neighbouring texels into every sample,
        // which is exactly what makes such a check impossible. Linear stays for the smooth targets.
        const auto debugSamplers = depthLike
            ? std::array{ *SamplerManager::PointClamp() }
            : std::array{ *SamplerManager::LinearClamp() };
        rc.samplerTable[0] = renderer->GetSamplerManager()->GetTable(renderer, debugSamplers);

        auto debugMaterial = resources_.GetDebugMaterial();
        if (!debugMaterial)
        {
            break;
        }

        debugMaterial->Bind(t.cl, rc);
        t.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        t.cl->DrawInstanced(3, 1, 0, 0);
        render::g_renderStats.AddDraw(3u, 1u);
    } while (false);

    // OUTSIDE the do-block on purpose: the `break` above (no debug material) must not skip the
    // restore. Once the declarations are made, every declared point has to be emitted, or the next
    // frame's barriers are compiled against a state the resource never reached.
    renderer->EmitPoint(t.cl, pts.restore);

    ctx.EndCL(t);
}

// ---- Pass_Overlay ----
void SceneRenderer::Pass_Overlay(Renderer* renderer, RenderGraphPassContext ctx, TaskSystem::TaskHandle& overlayPrepTask)
{
    if (overlayPrepTask)
    {
        CPU_SCOPE(ProfilerScopes::kOverlayAsyncWait);
        TaskSystem::Get().Wait(overlayPrepTask);
        TaskSystem::Get().Release(overlayPrepTask);
    }

    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassOverlay);
        renderer->RecordBindDefaultsNoClear(t.cl);

        // Engine text UNDER ImGui. ImGui is the interactive layer -- a dev window you dragged over
        // the HUD has to occlude it, not be written through by the FPS line or the LOD debug
        // labels. This was the other way round, which is why the LOD debug view painted over
        // whichever panel you had open while reading it.
        if (auto* tm = renderer->GetTextManager())
        {
            tm->Draw(renderer, t.cl);
        }

        renderer->ImGui().Render(t.cl);
        renderer->RestoreGraphicsStateAfterExternalDraw(t.cl);
    }

    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// exposure: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideExposure(Renderer* renderer, const SceneFrameData& frame)
{
    // P16.1 -- PRE-EXPOSURE, decided here, once, for the same reason the bloom's method is:
    // several passes have to agree on it and a disagreement is a uniform brightness error that
    // reads as a tuning problem. It is the multiplier the tonemap applies just before the tone
    // curve, taken from the PREVIOUS frame's adapted exposure -- this frame's value is derived
    // FROM scene colour, and scene colour is what is about to be scaled by it.
    {
        prevPreExposure_ = preExposure_; // what last frame's scene colour was stored with
        preExposure_ = 1.0f;
        ExposureMetering& metering = renderer->Exposure();
        if (render::g_preExposureEnabled && frame.cameraExposure.enabled && metering.IsReady())
        {
            const float ev = metering.LatestReadback().adaptedEv100;
            if (std::isfinite(ev))
            {
                const float m = render::ExposureMultiplierFromEv100(ev);
                if (std::isfinite(m) && m > 0.0f) { preExposure_ = m; }
            }
        }
        render::g_preExposure = preExposure_;
    }
}

// bloom: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideBloom(Renderer* renderer, const SceneFrameData& frame)
{
    // P8 bloom. Gated on everything the body needs, not just the setting: the material and its CB
    // have to exist, the pyramid has to have been created, and a zero intensity is the plan's
    // "schedules no unnecessary active work" -- with it off nothing is dispatched and the tonemap
    // reads a literal 0 for the term.
    // R3: the whole bloom decision — the kernel asset, the bokeh bake and the three flags —
    // belongs to the subsystem that reads it. It is still taken HERE, once, before the graph
    // is built, for the reason it always was: the tonemap builder declares a different set of
    // resources per method, and a body that disagreed would emit a barrier the compile never
    // registered.
    bloom_.Decide(renderer, frame);
}

// bloom's Reconcile (R8.2): the convolution grids (3 x 32 MB at 1440p, 3 x 64 MB at 4K) while the pyramid bloom runs or none
// give their memory back (docs/scalability_plan.md §4.3).
void SceneRenderer::ReconcileBloom(Renderer* renderer, GpuIdlePoint&, const SceneFrameData& frame)
{
    renderer->SetBloomFftResidency(frame.settings.bloom.enabled && frame.settings.bloom.method == 1u);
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
    // sample it. The request was stated during UI building and handed over before Scene::Render.
    const size_t pDebugPreview = rg.AddPass2(RenderPass::Main_DebugPreview, { pTone },
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DD = renderer->GetDeferredForFrame();
            const Renderer::DebugPreviewRequest& req = renderer->DebugPreviewRequestRef();
            if (req.resource == nullptr || !resources_.GetDebugPreviewMaterial() ||
                resources_.GetDebugPreviewCBSizeBytes() == 0u || DD.debugPreviewUAV.ptr == 0)
            {
                return {};
            }
            renderer->NoteDebugPreviewRecorded(renderer->GetTotalFrameNumber()); // MCP get_readouts inspectorPreview
            ctx.NextPoint();
            const uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
            // The SOURCE is whatever the user picked. One the graph models is declared like any other
            // read: shader-readable at the entry point, back to its canonical at the exit point, the
            // barriers from where the graph HAS it here. It used to be borrowed from its canonical
            // instead, which is where a target rests at the frame's end, not necessarily here: the RT
            // debug view's frame without a TLAS left Reflection in UAV, and the preview read it as an
            // SRV (GBV id=1358, a hung GPU in a Release editor; 2026-12-05). A source the graph does
            // not model (unmanaged, never declared) is still borrowed explicitly in the body.
            const bool sourceInGraph = renderer->IsResourceCompileManaged(req.resource);
            if (sourceInGraph) { ctx.Use(req.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
            ctx.Use(DD.debugPreview.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.NextPoint();
            if (sourceInGraph) { ctx.Use(req.resource, renderer->GetCanonicalState(req.resource)); }
            ctx.Use(DD.debugPreview.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            return [this, renderer, point, sourceInGraph](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassDebug);
                Pass_DebugPreview(renderer, c, point, sourceInGraph);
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

// dlss: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideDlss(Renderer* renderer, const SceneFrameData& frame)
{
    // DLSS-split: the PREDICTION, not the outcome. The evaluate itself can still decline in the
    // record (and tells the handler so, which backs the prediction off for the next frames); what
    // this decides is which image the tonemap is built to read.
    decisions_.willDlss = renderer->WillEvaluateDlss();
}
