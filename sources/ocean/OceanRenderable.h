#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "core/math/Math.h"
#include "rendering/renderables/RenderableObject.h"
#include "materials/Texture2D.h"
#include "ocean/OceanReadback.h"
#include "ocean/OceanSimulation.h"
#include "ocean/OceanSurfSim.h" // surf sim injection (docs/ocean_surf_sim_plan.md)
#include "ocean/OceanWake.h"
#include "ocean/OceanWetness.h"
#include "ocean/WaterMask.h"
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

class Camera;
class SamplerManager;

namespace ocean
{
// "--ocean-shore-sink": cut the run-up sheet on dry land by SINKING it under the terrain in the
// vertex shader and letting the ordinary depth test draw the waterline, instead of `clip()`-ing it
// in the pixel shader.
//
// It has to be a SHADER VARIANT, not a runtime branch: a `clip` behind an `if` is still a discard
// in the compiled shader, so the hardware still disables early-Z for the whole draw and the branch
// buys nothing. Measured cost of that discard: 38 us, ~14% of the ocean pass.
//
// Boot-only for the same reason — flipping it rebuilds the material. Compare two runs.
inline bool g_shoreSinkCut = true;
inline bool g_shoreSinkCut_game = true;
inline const bool g_shoreSinkCut_knob = ::knob::Register(g_shoreSinkCut_game, g_shoreSinkCut, "ocean::g_shoreSinkCut");

// OCEAN_SHORE_RUNUP variant switch. false (the default) = the SURF-SIM surface,
// ocean_surface_surf_sim.hlsli -- classic depth-map damping, the surf sim's injected height and
// foam fields, the contact foam; the surface in use. true = the RUN-UP shore stack,
// ocean_surface_runup.hlsli -- run-up sheet with a travelling front, anchored swash, contact foam
// with the torn dither edge, SDF, sink. Toggle at boot with "--ocean-runup-shore" /
// "--ocean-surf-sim-shore" (the latter also answers to its old name "--ocean-classic-shore";
// variant = material rebuild, so boot-only). Renamed from "legacy"/"classic" on 2026-09-12: the
// surf-sim surface stopped being a byte-faithful baseline long ago and is the main surface.
inline bool g_shoreRunup = false;
inline bool g_shoreRunup_game = false;
inline const bool g_shoreRunup_knob = ::knob::Register(g_shoreRunup_game, g_shoreRunup, "ocean::g_shoreRunup");

// The sun's shadow from geometry on the water (OceanSunShadow; `--set ocean.sunShadow`, transient): 0 = none (the A/B).
// `ocean.sunShadowRays`: the VSM clipmap's SMRT rays on the water, at most the frame's (vsm.smrtRayCount); 0 = its
// single tap. Legacy / SDSM read their cascades either way.
inline bool g_sunShadow = true;
inline bool g_sunShadow_game = true;
inline const bool g_sunShadow_knob = ::knob::Register(g_sunShadow_game, g_sunShadow, "ocean::g_sunShadow");
inline int g_sunShadowRays = 1;
inline int g_sunShadowRays_game = 1;
inline const bool g_sunShadowRays_knob = ::knob::Register(g_sunShadowRays_game, g_sunShadowRays, "ocean::g_sunShadowRays");
// `ocean.sunShadowBody` (transient, 0..1): how much of the geometric sun shadow the water's BODY takes (the light it
// scatters back); 1 = all of it, as the glint and the foam do. The surface point's shadow, sharp.
inline float g_sunShadowBody = 0.5f;
inline float g_sunShadowBody_game = 0.5f;
inline const bool g_sunShadowBody_knob = ::knob::Register(g_sunShadowBody_game, g_sunShadowBody, "ocean::g_sunShadowBody");
// `ocean.lamps` (transient): the lamps light the water -- their glint, their light into the body and on the foam, walked by
// the light grid (shaders/ocean_lamps.hlsli; docs/light_grid_plan.md L7). 0 = the water before L7, the A/B. The surf-sim
// surface only.
inline bool g_lamps = true;
inline bool g_lamps_game = true;
inline const bool g_lamps_knob = ::knob::Register(g_lamps_game, g_lamps, "ocean::g_lamps");
// `ocean.lampShadows` (transient): a lamp with a shadow slot shades the water by it (glass's read,
// shaders/local_light_shadow.hlsli; in VSM its pages are marked on the water's plane too). 0 = unshadowed, the A/B.
inline bool g_lampShadows = true;
inline bool g_lampShadows_game = true;
inline const bool g_lampShadows_knob = ::knob::Register(g_lampShadows_game, g_lampShadows, "ocean::g_lampShadows");

// "--ocean-foam-debug": compile the contact-foam diagnostic views into the ocean surface shader.
// Boot-only and a VARIANT for the same reason as above — the views need per-pixel intermediates
// (sweep position, feather, tear noise) kept alive, and a runtime `if` would make every water pixel
// pay for them. With the variant compiled in, the VIEW itself is a plain uniform, so switching
// views in the ocean window is free and needs no rebuild.
inline bool g_foamDebug = false;
inline bool g_foamDebug_game = false;
inline const bool g_foamDebug_knob = ::knob::Register(g_foamDebug_game, g_foamDebug, "ocean::g_foamDebug");

// Which diagnostic view the shader renders (0 = normal shading). Deliberately NOT part of
// OceanRenderConfig: it is a debugging knob, and putting it there would serialize it into the
// user's ocean settings. Rides shoreFoamBreakupParams.w.
inline int g_foamDebugView = 0;
inline int g_foamDebugView_game = 0;
inline const bool g_foamDebugView_knob = ::knob::Register(g_foamDebugView_game, g_foamDebugView, "ocean::g_foamDebugView");

// surf sim injection: which surf-sim channel the LEGACY surface tints with (0 = off, 1 = sim
// height, 2 = sim foam, 3 = shore SDF isolines, 4 = shore depth). A plain runtime uniform, not
// a variant, and not serialized — same reasoning as g_foamDebugView. Rides surfSimParams.w.
inline int g_surfSimDebugView = 0;
inline int g_surfSimDebugView_game = 0;
inline const bool g_surfSimDebugView_knob = ::knob::Register(g_surfSimDebugView_game, g_surfSimDebugView, "ocean::g_surfSimDebugView");

// "--ocean-surf-sim": force-enable the surf sim regardless of the level's surfSimEnabled, so a
// headless capture can exercise it without editing authored level JSON. Runtime OR with the
// config flag, not a variant.
inline bool g_surfSimForce = false;
inline bool g_surfSimForce_game = false;
inline const bool g_surfSimForce_knob = ::knob::Register(g_surfSimForce_game, g_surfSimForce, "ocean::g_surfSimForce");

// `ocean.surfDisplacement` (transient, 0..2): the surf waves' height on the surface, and under what floats on it
// (OceanReadback); 0 = the sim runs, the water does not rise by it. An A/B, not a level's knob.
inline float g_surfDisplacement = 1.0f;
inline float g_surfDisplacement_game = 1.0f;
inline const bool g_surfDisplacement_knob = ::knob::Register(g_surfDisplacement_game, g_surfDisplacement, "ocean::g_surfDisplacement");

// `--set ocean.wakeDebug:1`: the water tinted by the boat wake's height (red up, blue down, opaque), to read the wave
// pattern and not the glints. Not serialized; rides wakeParams2.z.
inline int g_wakeDebugView = 0;
inline int g_wakeDebugView_game = 0;
inline const bool g_wakeDebugView_knob = ::knob::Register(g_wakeDebugView_game, g_wakeDebugView, "ocean::g_wakeDebugView");
// `--set ocean.wakeShore:0`: the wake ignores the coast -- deep water everywhere, the island no barrier (the A/B of
// 2026-11-07's depths and land). Transient.
inline int g_wakeShore = 1;
inline int g_wakeShore_game = 1;
inline const bool g_wakeShore_knob = ::knob::Register(g_wakeShore_game, g_wakeShore, "ocean::g_wakeShore");
// How often the boats' wake field steps (OceanWake::BuildPass, 2026-11-10, owner: "limit it to 30 Hz"): at most this many
// times a second, each step's dt the time since the last (eWave's step turns every mode exactly at any dt; the foam's
// diffusion stays stable to the 1/20 s cap). Between steps the surface carries the height on by the field's vertical
// velocity, h + v tau (wakeParams3.y = tau), so its waves still move at the frame rate. 0 = a step every frame.
// --set=ocean.wakeHz, the Ocean window.
inline float g_wakeStepHz = 30.0f;
inline float g_wakeStepHz_game = 30.0f;
inline const bool g_wakeStepHz_knob = ::knob::Register(g_wakeStepHz_game, g_wakeStepHz, "ocean::g_wakeStepHz");
// --set=ocean.wakeBowBreaks:0 = a bow wave's arm runs on across a jump (OceanWake::Tuning::bowBreaks; the A/B, transient).
inline bool g_wakeBowBreaks = true;
inline bool g_wakeBowBreaks_game = true;
inline const bool g_wakeBowBreaks_knob = ::knob::Register(g_wakeBowBreaks_game, g_wakeBowBreaks, "ocean::g_wakeBowBreaks");
// The A/B of that carrying on: 0 = the surface shows each step as it stands until the next (--set=ocean.wakeExtrapolate).
inline bool g_wakeExtrapolate = true;
inline bool g_wakeExtrapolate_game = true;
inline const bool g_wakeExtrapolate_knob = ::knob::Register(g_wakeExtrapolate_game, g_wakeExtrapolate, "ocean::g_wakeExtrapolate");


// "--ocean-vs-depth-probe": A/B experiment, OFF. Replaces the world-space shore SDF with a
// screen-space probe of the depth buffer, taken in the VERTEX shader, as the thing that decides
// where the wave's vertical motion gets damped. Boot-only and a variant, because it changes which
// texture the vertex shader reads; everything else is identical, so a pair of runs isolates exactly
// that choice.
//
// COMPARED SIDE BY SIDE AND THE SDF WON, decisively — it stays the default. The probe's weaknesses
// are structural, not tuning: a vertex off-screen gets no answer at all so the damping pops as the
// camera turns, the along-ray depth gap degenerates at a grazing angle (tiny over genuinely deep
// water, so it damps the open sea), and the buffer holds palms and props as well as terrain. It is
// also the more expensive of the two in the ways that matter: the SDF is one texture read shared
// with the sink and is built once per level, while the probe makes the vertex shader depend on a
// buffer another pass writes in the same frame. Kept compilable because re-running the comparison
// is easier than re-arguing it.
inline bool g_vsDepthProbe = false;
inline bool g_vsDepthProbe_game = false;
inline const bool g_vsDepthProbe_knob = ::knob::Register(g_vsDepthProbe_game, g_vsDepthProbe, "ocean::g_vsDepthProbe");
}

struct SceneFrameData;

class GpuIdlePoint; // rendering/core/GpuIdlePoint.h (R8.1)
class OceanRenderable : public RenderableObject
{
public:
    // `frame`: the render half's frame (Scene::FrameDataAddress) -- the sun, the camera, the sky and the glint the surface
    // records with (architecture plan R6.4c: the ocean knows no Scene). `camera`: the game camera, the depth fallback.
    OceanRenderable(Camera* camera, const SceneFrameData* frame, OceanSimulation* simulation);
    ~OceanRenderable() override = default;

    void Init(Renderer* renderer,
        ID3D12GraphicsCommandList* uploadCmdList,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive) override;

    void Tick(float deltaTime) override;
    // Game thread plan G4d: the render half's view of the ocean at the hand-over -- its clock, and what follows the
    // viewer (the surf sim and wetness windows, the clip levels) -- after the transform's own (RenderableObject).
    void SyncSceneState(SceneObjectSyncReason reason) override;

    void RecordCompute(Renderer* renderer, ID3D12GraphicsCommandList* cl) override;
    bool PrepareCompute(RenderGraphPassContext& ctx) override;
    // surf sim injection (pass-flow S3): the surf sim's own pass, authored with AddPass2 —
    // SceneRenderer calls this as the pass builder. Empty return = the sim is off this frame.
    std::function<void(RenderGraphPassContext)> BuildSurfSimPass(RenderGraphPassContext& ctx);
    std::function<void(RenderGraphPassContext)> BuildWetnessPass(RenderGraphPassContext& ctx);
    // A boat's wake (ocean/OceanWake): Main_OceanWake's builder, and the hulls Scene::Sync hands over (render half parked).
    std::function<void(RenderGraphPassContext)> BuildWakePass(RenderGraphPassContext& ctx);
    void SetWakeHulls(std::vector<ocean::WakeHull> hulls);
    // Readouts of the wake's bow wave fronts (get_readouts `wake`): fronts alive, points on them, fronts handed to the GPU.
    void GetWakeFrontReadout(std::uint32_t& fronts, std::uint32_t& points, std::uint32_t& drawn) const;
    // The breaks made in the arms (a bow that left the water or came back), and the last step's longest piece of an arm
    // drawn whole, m.
    void GetWakeFrontBreaks(std::uint32_t& breaks, float& longestLit) const;
    // The hulls the surface is not drawn inside (ocean/WaterMask.h), as Scene::Sync collects them (render half parked).
    void SetWaterMasks(std::vector<ocean::WaterMaskInstance> masks) { waterMasks_ = std::move(masks); }
    // Main_WaterMask's builder: this frame's hulls' lids (their caps and curtains) into the two nearest crossings of every
    // pixel, which the surface reads (t30) -- before Main_Transparent. Empty return = no lid this frame (no water kept out).
    std::function<void(RenderGraphPassContext)> BuildWaterMaskPass(RenderGraphPassContext& ctx, const Camera& camera);
    // Main_Transparent's: the crossings pixel-readable for the surface, on a frame that drew them.
    void DeclareWaterMaskRead(RenderGraphPassContext& ctx) const;
    // Main_OceanReadback's builder: the surface to the CPU, only on a frame someone asked for it.
    std::function<void(RenderGraphPassContext)> BuildReadbackPass(RenderGraphPassContext& ctx)
    {
        return readback_.BuildPass(ctx, *this);
    }
    // The CPU copy of the surface (buoyancy). See ocean/OceanReadback.h.
    OceanReadback& GetReadback() { return readback_; }
    const OceanReadback& GetReadback() const { return readback_; }
    // Which ocean this is, never reused: a level switch frees the old one and the next is often made at its address, so a
    // pointer told OceanBuoyancy "the same ocean" with the last level's floaters (a 9 MB readback ring for a level that
    // floats nothing, scene-stress 2026-12-14).
    std::uint64_t Serial() const { return serial_; }
    void PrepareRender(RenderGraphPassContext& ctx) override;
    bool RecordGraphics(Renderer* renderer, ID3D12GraphicsCommandList* cl, RenderContext& ctx, const Camera& camera, uint8_t* cbData) override;
    // Only to give the surface draw a GPU scope — see the note on the definition.
    void Render(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& camera,
        D3D12_GPU_VIRTUAL_ADDRESS viewCB) override;

    bool IsTransparent() const override { return true; }
    // The water surface writes depth and does not blend (see BuildGraphicsDesc: DepthWriteMask ALL,
    // RT0 blending left off), so it is UE's SingleLayerWater: it draws before the screen-space fog
    // and is fogged BY it, rather than carrying fog in its own shader.
    bool IsDepthWritingTransparent() const override { return true; }
    bool IsSimpleRender() const override { return false; }
    bool CastsShadow() const override { return false; }
    bool CastsShadowGame() const override { return false; }
    // Rung 1 (Step 10): the surface is compute-simulated every frame — dynamic (moot while it
    // isn't a shadow caster, but correct if that ever changes).
    bool IsDynamicCaster() const override { return true; }

    // Runs before the render graph — see OceanSimulation::EnsureFrameResources.
    // `idle`: the frame's GPU-idle point (R8.2d) -- a new caustics atlas replaces the old one through it.
    void EnsureSimulationResources(Renderer* renderer, GpuIdlePoint& idle);
    void OnMaterialHotReload(Renderer* renderer) override;
    TC_RENDERABLE_CAPABILITY(OceanRenderable); // R7.3: As<OceanRenderable>()
    void* QueryCapability(const void* tag) override
    {
        return tag == &kCapabilityTag ? static_cast<void*>(this) : RenderableObject::QueryCapability(tag);
    }

    OceanSimulation* GetSimulation() { return simulation_; }
    const OceanSimulation* GetSimulation() const { return simulation_; }

    // W1: the ocean's simulation clock (seconds), accumulated in Tick and fed to the FFT sim. The
    // wind system reads this as its shared clock so waves and foliage sway stay phase-coherent.
    float GetElapsedTime() const { return elapsedTime_; } // the GAME's clock (the wind, buoyancy)
    float GetRenderElapsedTime() const { return renderElapsedTime_; } // as the hand-over took it

    // Caustics: the flipbook lives with the ocean because it IS a water effect, but it is consumed
    // by the deferred lighting pass (see SceneRenderer::Pass_Lighting), which needs the CPU-side
    // SRV handle to stage into its own descriptor table. Null until Initialize has run.
    D3D12_CPU_DESCRIPTOR_HANDLE GetCausticsSrvCPU() const;
    Math::float4 GetCausticsAtlasLayout() const; // columns, rows, used frames, maximum safe mip
    Math::float4 GetCausticsFrameSize() const;   // width, height, 1/width, 1/height
    // World-space Y of the still water plane. Everything below it receives caustics.
    float GetWaterLevel() const { return GetPosition().y; }
    float GetRenderWaterLevel() const { return GetRenderPosition().y; } // the render half's (G4)

    bool IsWetnessReady() const { return wetness_ && wetness_->IsReady(); }
    ID3D12Resource* GetWetnessResource() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetWetnessSrv() const;
    Math::float4 GetWetnessComposeWindow() const;
    Math::float4 GetWetnessComposeAppearance() const;
    Math::float4 GetWetnessComposeFallback() const;
    Math::float4 GetWetnessComposeBreakup() const;

    void SetGridVertexDensity(uint32_t density);

    // P7. Pushed per frame from SceneRenderer rather than read from the scene, because aerial
    // perspective is an APP-layer render setting and the ocean layer should not learn about
    // SceneRenderSettings to get at it. Pre-packed by PackHeightFog so the water and the opaque
    // compose pass cannot disagree about the medium they are both sitting in.
    void SetFogParams(const Math::float4& params0, const Math::float4& params1,
                             const Math::float4& params2)
    {
        fogParams0_ = params0;
        fogParams1_ = params1;
        fogParams2_ = params2;
    }
    Math::float4 GetFogParams0() const { return fogParams0_; }
    Math::float4 GetFogParams1() const { return fogParams1_; }
    Math::float4 GetFogParams2() const { return fogParams2_; }
    // P7 item 8. A debug view, so it rides the global rather than the level-saved settings.
    // Volumetric fog (plan A5): the volume's lookup parameters, decided by SceneRenderer with
    // compose's; x = 0 means "no volume this frame" and the shader takes the identity.
    void SetFogVolumeParams(const Math::float4& params, const Math::float4& zParams)
    {
        fogVolumeParams_ = params;
        fogVolumeZParams_ = zParams;
    }
    Math::float4 GetFogVolumeParams() const { return fogVolumeParams_; }
    Math::float4 GetFogVolumeZParams() const { return fogVolumeZParams_; }
    // Plan C3: the cloud shadow map on the water -- the projection, (on, far depth km, 0, 0) and the
    // SRV, set by SceneRenderer's Main_Transparent builder from the frame's VolumetricCloud (a null
    // SRV means "no map this frame": the table gets the fallback and the shader's gate is 0).
    // The preset's roughnessDistance (the surface's specularParams.z), for the water reflection composite's
    // UV break-up, which fades with distance on the same scale (ocean G-buffer plan S4).
    float GetRoughnessDistance() const;
    void SetCloudShadow(const Math::mat4& viewProj, const Math::float4& params, D3D12_CPU_DESCRIPTOR_HANDLE srv)
    {
        cloudShadowViewProj_ = viewProj;
        cloudShadowParams_ = params;
        cloudShadowSrv_ = srv;
    }
    const Math::mat4& GetCloudShadowViewProj() const { return cloudShadowViewProj_; }
    Math::float4 GetCloudShadowParams() const { return cloudShadowParams_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetCloudShadowSrv() const { return cloudShadowSrv_; }
    void SetFogDebugView(std::uint32_t v) { fogDebugView_ = v; }
    std::uint32_t GetFogDebugView() const { return fogDebugView_; }
    // FFT cascades in the reflection normal GB1 (SceneRenderSettings::waterReflectionNormalCascades), a
    // reflection setting handed over every frame like the fog; normalSamplingParams.z for the shader.
    void SetReflectionNormalCascades(std::uint32_t n) { reflectionNormalCascades_ = n; }
    // Mips coarser for the reflection's direction (SceneRenderSettings::waterReflectionNormalFilter), handed over every
    // frame the same way; normalSamplingParams.w for the shader.
    void SetReflectionNormalFilter(float mips) { reflectionNormalFilter_ = mips; }

private:
    struct ClipLevel
    {
        float halfExtent = 1.0f;
        Math::float2 offset = Math::float2(0.0f, 0.0f);
        float step = 1.0f;
    };

    class OceanUniformBinder;

    void BuildMesh(Renderer* renderer,
        ID3D12GraphicsCommandList* uploadCmdList,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive);
    void UpdateClipLevels();

    void ConfigureGraphicsPipeline(Renderer* renderer, Material::GraphicsDesc& desc) const override;

    Math::float4 GetSimulationParams() const;
    Math::float4 GetViewerParams() const;
    Math::float4 GetCascadeLengthScales() const;
    Math::float4 GetCascadeInvLengthScales() const;
    Math::float4 GetClipMapParams() const;
    Math::float4 GetClipMapViewer() const;
    Math::float4 GetPrevClipMapParams() const;
    Math::float4 GetPrevClipMapViewer() const;
    Math::float4 GetFoamParams0() const;
    Math::float4 GetFoamParams1() const;
    Math::float4 GetFoamCascadeWeights() const;
    Math::float4 GetSpecularParams() const;
    Math::float4 GetRefractionParams() const;
    Math::float4 GetSubsurfaceParams() const;
    Math::float4 GetHeightFogParams() const;
    Math::float4 GetNormalSamplingParams(const Renderer* renderer) const;
    Math::float4 GetShoreBehaviorParams0() const;
    Math::float4 GetShoreBehaviorParams1() const;
    Math::float4 GetShoreNormalMinWeights() const;
    Math::float4 GetShoreFoamGeometryParams() const;
    Math::float4 GetShoreFoamPatternParams() const;
    Math::float4 GetShoreFoamBreakupParams() const;
    Math::float4 GetShoreFoamWindParams() const;
    Math::float4 GetShoreFoamAlbedoParams() const;
    Math::float4 GetShoreSlopeParams() const;
    Math::float4 GetShoreLegacyDampParams() const;
    Math::float4 GetShoreLegacyFoamParams() const;
    Math::float4 GetShoreLegacyFoamParams2() const;
    Math::float4 GetShoreLegacyDissipationParams() const;
    Math::float4 GetSurfSimParams() const;  // surf sim injection
    Math::float4 GetSurfSimParams2() const; // x = the foam's amount, w = the wave height's scale
    Math::float4 GetShoreWetnessParams() const;
    Math::float4 GetShoreWetnessParams2() const;
    bool SurfSimActive() const;            // surf sim injection: config flag OR the boot force
    bool WakeEnabled() const;
    Math::float4 GetWakeParams() const;  // xy: window centre, z: 1 / half extent (0 = no field), w: displacement scale
    Math::float4 GetWakeParams2() const; // x: texel world size, y: normal strength, z: debug view, w: foam
    Math::float4 GetWakeParams3() const; // x: the white water's relief (wakeChurn), y: seconds since the field's step,
                                         // z: the foam texture's tile (m, wakeFoamTile), w: the relief's (m, wakeChurnSize)
    Math::float4 GetWakeParams4() const; // the wake foam's look: x stretch, y edge softness, z boil m/s, w aeration
    // The wake's free height for OceanReadback when frame `frame` stepped it (and the surface reads it), else null.
    ID3D12Resource* GetWakeFreeHeightResource(std::uint64_t frame) const;
    // The surf sim's height for OceanReadback when frame `frame` handed it over and the surface displaces by it, else null.
    ID3D12Resource* GetSurfSimWaveResource(std::uint64_t frame) const;
    Math::float4 GetShoreSwashParams() const;
    Math::float4 GetShoreSamplingParams() const;
    Math::float4 GetSunDirAmbient() const;
    Math::float4 GetSunColorExposure() const;
    Math::float4 GetSunShapeParams() const; // x: the light's angular radius (OceanSunSpecular)
    // P4: the level's sky intensity, so the water scales its skybox samples by the same number
    // compose does. x = intensity, yzw reserved.
    Math::float4 GetSkyParams() const;
    Math::float4 GetDeepScatterColor() const;
    Math::float4 GetSssColor() const;
    Math::float4 GetDiffuseColor() const;
    Math::float4 GetAbsorptionGradientParams() const;
    Math::float4 GetAbsorptionColor(uint32_t index) const;
    uint32_t GetAbsorptionColorCount() const;
    mat4 GetWorldToWindMatrix() const;
    Math::float4 GetWindParams0() const;
    Math::float4 GetWindParams1() const;
    Math::float4 GetFoamTrailParams0() const;
    Math::float4 GetFoamTrailParams1() const;
    Math::float4 GetFoamParams2() const;
    Math::float4 GetFoamTint() const;
    Math::float4 GetDepthTextureSize(const Renderer* renderer) const;
    Math::float2 GetDepthParams() const;
    Math::float4 GetShoreViewParams() const;
    // Shore SDF placement: xy centre, z inverse extent, w texel world size.
    Math::float4 GetShoreSdfParams() const;
    Math::float4 GetShoreDepthParams() const;
    const OceanRenderConfig& GetRenderConfig() const;
    void UpdateFoamTrailState();

private:
    // The CPU copy of the surface reads the SAME private CB getters the vertex shader's constants
    // come from, so the two cannot drift apart.
    friend class OceanReadback;

    Camera* camera_ = nullptr;
    const SceneFrameData* frame_ = nullptr; // R6.4c: read only while recording (FrameSun / FrameCamera / FrameSky)
    OceanSimulation* simulation_ = nullptr;
    std::unique_ptr<OceanSurfSim> surfSim_; // surf sim injection
    std::unique_ptr<OceanWake> wake_;
    bool wakeHasHulls_ = false; // the last hand-over had a boat: the field's resources are made only then
    std::vector<ocean::WaterMaskInstance> waterMasks_; // this frame's, from Scene::Sync
    // The masks' columns on the GPU (t28, the plan): an upload buffer of ocean::kWaterMaskMaxCells float4, each field written
    // once, when first met, into room no draw has read yet; made with the first mask. And this frame's hulls packed into
    // ocean::g_waterMaskFrame. Every frame, before the render graph (EnsureSimulationResources); the lids with them.
    void EnsureWaterMaskColumns(Renderer* renderer);
    // The lids: their vertices and indices in two upload buffers (each field written once, as the columns), the crossings
    // (two slices of R32_UINT at the render size, made with the first lid and remade when that size changes), the PSO, and
    // what this frame's Main_WaterMask draws.
    void EnsureWaterMaskLids(Renderer* renderer);
    struct WaterMaskLidRange
    {
        std::uint32_t firstVertex = 0;
        std::uint32_t firstIndex = 0;
        std::uint32_t indexCount = 0;
    };
    struct WaterMaskLidDraw
    {
        Math::mat4 modelViewProj;
        Math::float4 modelViewZ;
        WaterMaskLidRange range;
    };
    Microsoft::WRL::ComPtr<ID3D12Resource> waterMaskLidVb_;
    Microsoft::WRL::ComPtr<ID3D12Resource> waterMaskLidIb_;
    Math::float3* waterMaskLidVbMapped_ = nullptr;
    std::uint32_t* waterMaskLidIbMapped_ = nullptr;
    std::uint32_t waterMaskLidVertexCount_ = 0;
    std::uint32_t waterMaskLidIndexCount_ = 0;
    std::unordered_map<const ocean::WaterMaskField*, WaterMaskLidRange> waterMaskLidFirst_;
    GpuResource waterMaskCrossings_;
    std::uint32_t waterMaskCrossingsWidth_ = 0;
    std::uint32_t waterMaskCrossingsHeight_ = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> waterMaskCrossingsHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE waterMaskCrossingsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE waterMaskCrossingsSrv_{};
    std::shared_ptr<Material> waterMaskLidMaterial_;
    bool waterMaskLidFailed_ = false;
    std::array<WaterMaskLidDraw, 16> waterMaskLidDraws_{}; // the lids drawn a frame (every visible hull's, up to 16)
    std::uint32_t waterMaskLidDrawCount_ = 0;
    std::uint32_t waterMaskLidPoint_ = 0;
    std::uint32_t waterMaskLidFlags_ = 0; // the surface's WaterMaskCB w: bit 1 the lids were drawn, bit 0 the camera is inside a basin
    Microsoft::WRL::ComPtr<ID3D12Resource> waterMaskColumns_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> waterMaskHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE waterMaskSrv_{};
    Math::float4* waterMaskMapped_ = nullptr;
    std::uint32_t waterMaskUsed_ = 0;                                            // cells written
    std::unordered_map<const ocean::WaterMaskField*, std::uint32_t> waterMaskFirst_; // a field's first cell
    std::vector<std::shared_ptr<const ocean::WaterMaskField>> waterMaskKeep_;   // the keys are pointers: never freed and reused
    std::unique_ptr<OceanWetness> wetness_;
    OceanReadback readback_;

    Math::float4 fogParams0_{}; // density 0 = disabled, which is the default
    Math::float4 fogParams1_{};
    Math::float4 fogParams2_{};
    std::uint32_t fogDebugView_ = 0u;
    std::uint32_t reflectionNormalCascades_ = 4u;
    float reflectionNormalFilter_ = 0.0f;
    Math::float4 fogVolumeParams_{};    // x = 0: no volume (default)
    Math::float4 fogVolumeZParams_{};
    Math::mat4 cloudShadowViewProj_{};  // plan C3
    Math::float4 cloudShadowParams_{};  // x = 0: no map (default)
    D3D12_CPU_DESCRIPTOR_HANDLE cloudShadowSrv_{};
    // L7: this draw bound the lamps' buffers and the light grid (t31-t34) and ocean.lamps is on -- RecordGraphics decides it
    // before the binder writes lampParams.x from it.
    bool lampsBound_ = false;
    // ...and their shadows (t35-t37) with ocean.lampShadows on -- lampParams.y.
    bool lampShadowsBound_ = false;
    float elapsedTime_ = 0.0f;
    float renderElapsedTime_ = 0.0f; // G4d: elapsedTime_ at the hand-over
    Math::float2 viewerXZ_ = Math::float2(0.0f, 0.0f);
    float viewerHeight_ = 0.0f;

    static constexpr UINT kClipLevels = 7;
    std::array<ClipLevel, kClipLevels> clipLevels_{};
    Math::float4 lengthScales_ = Math::float4(0.0f, 0.0f, 0.0f, 0.0f);
    Math::float4 invLengthScales_ = Math::float4(0.0f, 0.0f, 0.0f, 0.0f);

    uint32_t meshVertexDensity_ = 25u;
    float clipMapScale_ = 1.0f;
    float clipMapLevelHalfSize_ = 0.0f;
    Math::float3 clipMapViewer_ = Math::float3(0.0f, 0.0f, 0.0f);
    float prevClipMapScale_ = 1.0f;
    float prevClipMapLevelHalfSize_ = 0.0f;
    Math::float3 prevClipMapViewer_ = Math::float3(0.0f, 0.0f, 0.0f);
    float prevCascadesFadeScale_ = 20.0f;
    bool clipMapHasHistory_ = false;
    float cascadesFadeScale_ = 20.0f;

    // Feeds BOTH ocean_surface.hlsl's DistantRoughnessMap (t5) and FoamDetailMap (t6): the two
    // slots are authored from the same asset, so one texture is bound twice instead of the file
    // being loaded into two identical GPU resources.
    Texture2D gustNoiseTexture_;
    Texture2D foamAlbedoTexture_;
    Texture2D foamUnderwaterTexture_;
    Texture2D foamTrailTexture_;
    Texture2D shoreFoamBreakupMaskTexture_;
    Texture2D shoreFoamAlbedoTexture_;
    Texture2D surfFoamDetailTexture_; // the surf's foam (tools/gen_surf_foam.py): R lace, G height, BA its slope
    Texture2D wakeFoamDetailTexture_; // the boat wake's foam (tools/gen_wake_foam.py): R lace, G churn height, BA its slope
    std::unique_ptr<Texture2D> causticsTexture_;
    std::string causticsLoadedPath_;
    bool causticsTextureReady_ = false;

    Math::float2 foamTrailTextureSize0_ = Math::float2(100.0f, 50.0f);
    Math::float2 foamTrailTextureSize1_ = Math::float2(100.0f, 50.0f);
    Math::float2 foamTrailDirection0_ = Math::float2(1.0f, 0.0f);
    Math::float2 foamTrailDirection1_ = Math::float2(1.0f, 0.0f);
    float foamTrailBlendValue_ = 0.0f;
    float foamTrailBlendStartTime_ = 0.0f;
    float foamTrailBlendDuration_ = 0.0f;
    bool foamTrailBlendActive_ = false;
    bool foamTrailHasHistory_ = false;

    std::uint64_t serial_ = 0; // Serial(): this ocean among every one made in the process, from 1
};

