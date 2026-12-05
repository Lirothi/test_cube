#include "core/diagnostics/ArtifactWriter.h"
#include "rendering/core/EditorChannels.h" // R11: render::kSelectionOutline
#include "core/diagnostics/BootProfile.h" // game thread plan G10d: the level load's phases
#include <cstdio>
#include <utility>
#include "rendering/scene/SceneResourceBootstrapper.h"
#include "core/logging/Log.h" // volumetric fog PSO failures go to the session log
#include "rendering/core/RenderConstants.h" // P16.1 g_preExposure

#include "rendering/core/Renderer.h"
#include "rendering/debug/DebugDraw.h"
#include "rendering/lighting/Skybox.h"
#include "rendering/renderables/RenderableObject.h"

namespace
{
    constexpr UINT kEditorSelectionStencilBit = 0x80u; // the selection outline's stencil (render::kSelectionOutline)
}

void SceneLightingCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    sunDir = material->ComputeCB0FieldHandle("sunDirWS");
    ambient = material->ComputeCB0FieldHandle("ambientIntensity");
    lightRgb = material->ComputeCB0FieldHandle("lightRgb");
    ambientRgb = material->ComputeCB0FieldHandle("ambientRgb");
    skyIrradianceEnabled = material->ComputeCB0FieldHandle("skyIrradianceEnabled");
    skyIrradianceScale = material->ComputeCB0FieldHandle("skyIrradianceScale");
    gtaoEnabled = material->ComputeCB0FieldHandle("gtaoEnabled");
    gtaoStrength = material->ComputeCB0FieldHandle("gtaoStrength");
    groundAlbedoRgb = material->ComputeCB0FieldHandle("groundAlbedoRgb");
    foliageBackSky = material->ComputeCB0FieldHandle("foliageBackSky");
    foliageTransmissionUe = material->ComputeCB0FieldHandle("foliageTransmissionUe");
    roughDiffuse = material->ComputeCB0FieldHandle("roughDiffuse");
    bumpShadowing = material->ComputeCB0FieldHandle("bumpShadowing");
    exposure = material->ComputeCB0FieldHandle("exposure");
    camPos = material->ComputeCB0FieldHandle("camPosWS");
    camDir = material->ComputeCB0FieldHandle("camDirWS");
    invView = material->ComputeCB0FieldHandle("invView");
    invProj = material->ComputeCB0FieldHandle("invProj");
    lightViewProj = material->ComputeCB0FieldHandle("lightViewProj");
    cascadeScaleBias = material->ComputeCB0FieldHandle("cascadeScaleBias");
    cascadeSplits = material->ComputeCB0FieldHandle("cascadeSplitsVS");
    shadowAtlasSize = material->ComputeCB0FieldHandle("shadowAtlasSize");
    shadowBiasNDC = material->ComputeCB0FieldHandle("shadowBiasNDC");
    cascadeTexelWS = material->ComputeCB0FieldHandle("cascadeTexelWS");
    screenSize = material->ComputeCB0FieldHandle("screenSize");
    invScreenSize = material->ComputeCB0FieldHandle("invScreenSize");
    sunMetalSpec = material->ComputeCB0FieldHandle("sunMetalSpec");
    sunAngularSize = material->ComputeCB0FieldHandle("sunAngularSize");
    sunSoftRadius = material->ComputeCB0FieldHandle("sunSoftRadius");
    sunTerminator = material->ComputeCB0FieldHandle("sunTerminator");
    terminatorOffset = material->ComputeCB0FieldHandle("terminatorOffset");
    lightPreExposure = material->ComputeCB0FieldHandle("lightPreExposure");
    useVsm = material->ComputeCB0FieldHandle("useVsm");
    vsmDepthBias = material->ComputeCB0FieldHandle("vsmDepthBias");
    clipmapNormalBias = material->ComputeCB0FieldHandle("clipmapNormalBias");
    clipmapDepthBiasDecay = material->ComputeCB0FieldHandle("clipmapDepthBiasDecay");
    clipmapDepthBiasFloorNdc = material->ComputeCB0FieldHandle("clipmapDepthBiasFloorNdc");
    clipmapFirstLevel = material->ComputeCB0FieldHandle("clipmapFirstLevel");
    smrtRayCount = material->ComputeCB0FieldHandle("smrtRayCount");
    smrtSamplesPerRay = material->ComputeCB0FieldHandle("smrtSamplesPerRay");
    smrtRayLengthScale = material->ComputeCB0FieldHandle("smrtRayLengthScale");
    smrtExtrapolateMaxSlope = material->ComputeCB0FieldHandle("smrtExtrapolateMaxSlope");
    smrtSourceRadius = material->ComputeCB0FieldHandle("smrtSourceRadius");
    smrtTexelDitherScale = material->ComputeCB0FieldHandle("smrtTexelDitherScale");
    smrtClipResBias = material->ComputeCB0FieldHandle("smrtClipResBias");
    smrtFrameIndex = material->ComputeCB0FieldHandle("smrtFrameIndex");
    smrtAdaptiveRayCount = material->ComputeCB0FieldHandle("smrtAdaptiveRayCount");
    smrtScreenRayLength = material->ComputeCB0FieldHandle("smrtScreenRayLength");
    smrtScreenRaySamples = material->ComputeCB0FieldHandle("smrtScreenRaySamples");
    viewProj = material->ComputeCB0FieldHandle("viewProj");
    projMatrix = material->ComputeCB0FieldHandle("projMatrix");
    contactShadowLength = material->ComputeCB0FieldHandle("contactShadowLength");
    contactShadowIntensity = material->ComputeCB0FieldHandle("contactShadowIntensity");
    contactShadowSteps = material->ComputeCB0FieldHandle("contactShadowSteps");
    contactShadowLengthInWS = material->ComputeCB0FieldHandle("contactShadowLengthInWS");
    contactShadowNormalOffset = material->ComputeCB0FieldHandle("contactShadowNormalOffset");
    contactShadowGrazingFade = material->ComputeCB0FieldHandle("contactShadowGrazingFade");
    contactShadowMinDist = material->ComputeCB0FieldHandle("contactShadowMinDist");
    contactShadowMaxDist = material->ComputeCB0FieldHandle("contactShadowMaxDist");
    contactShadowFadeBand = material->ComputeCB0FieldHandle("contactShadowFadeBand");
    contactShadowThickness = material->ComputeCB0FieldHandle("contactShadowThickness");
    contactShadowFrameId = material->ComputeCB0FieldHandle("contactShadowFrameId");
    clipmapViewProj = material->ComputeCB0FieldHandle("clipmapViewProj");
    clipmapUvNormal = material->ComputeCB0FieldHandle("clipmapUvNormal");
    causticsTint = material->ComputeCB0FieldHandle("causticsTint");
    causticsParams0 = material->ComputeCB0FieldHandle("causticsParams0");
    causticsParams1 = material->ComputeCB0FieldHandle("causticsParams1");
    causticsParams2 = material->ComputeCB0FieldHandle("causticsParams2");
    causticsAtlasLayout = material->ComputeCB0FieldHandle("causticsAtlasLayout");
    causticsFrameSize = material->ComputeCB0FieldHandle("causticsFrameSize");
    csmDebugMode = material->ComputeCB0FieldHandle("csmDebugMode");
    csmFilterMode = material->ComputeCB0FieldHandle("csmFilterMode");
    csmFilterParams = material->ComputeCB0FieldHandle("csmFilterParams");
    csmFadeParams = material->ComputeCB0FieldHandle("csmFadeParams");
    enableSkySpecular = material->ComputeCB0FieldHandle("enableSkySpecular");
    skySpecMipCount = material->ComputeCB0FieldHandle("skySpecMipCount");
    skyboxIntensity = material->ComputeCB0FieldHandle("skyboxIntensity");
    cloudShadowViewProj = material->ComputeCB0FieldHandle("cloudShadowViewProj");
    cloudShadowParams = material->ComputeCB0FieldHandle("cloudShadowParams");
    csmSdsmPartitions = material->ComputeCB0FieldHandle("csmSdsmPartitions");
    skyVisParams = material->ComputeCB0FieldHandle("skyVisParams");
    ddgiBase = material->ComputeCB0FieldHandle("ddgiBase");
    ddgiParams = material->ComputeCB0FieldHandle("ddgiParams");
    ddgiFarBase = material->ComputeCB0FieldHandle("ddgiFarBase");
    ddgiFarParams = material->ComputeCB0FieldHandle("ddgiFarParams");

    // A name that does not resolve leaves `field` null, UpdateCBField writes NOTHING, and the
    // shader then reads whatever was in that constant-buffer memory. That is normally a cosmetic
    // wrong number -- but a field used as a LOOP BOUND turns it into a device hang, with no bad
    // pointer and nothing for the debug layer to report. It happens without anyone editing a
    // handle: a stale entry in shader_cache/ carries the OLD reflection, so the field genuinely is
    // not there. Silence is what makes that expensive, so it says so once, by name.
    const std::pair<const char*, const Material::CBFieldHandle*> kRequired[] = {
        { "smrtRayCount", &smrtRayCount },
        { "smrtSamplesPerRay", &smrtSamplesPerRay },
        { "smrtRayLengthScale", &smrtRayLengthScale },
        { "smrtExtrapolateMaxSlope", &smrtExtrapolateMaxSlope },
        { "smrtSourceRadius", &smrtSourceRadius },
        { "smrtTexelDitherScale", &smrtTexelDitherScale },
        { "smrtClipResBias", &smrtClipResBias },
        { "smrtFrameIndex", &smrtFrameIndex },
        { "smrtAdaptiveRayCount", &smrtAdaptiveRayCount },
        { "smrtScreenRayLength", &smrtScreenRayLength },
        { "viewProj", &viewProj },
        { "projMatrix", &projMatrix },
        { "contactShadowLength", &contactShadowLength },
    };
    for (const auto& [name, handle] : kRequired)
    {
        if (handle->field != nullptr) { continue; }
        diag::WriteArtifactf("cb_field_missing.log", diag::ArtifactMode::Append,
                             "lighting_cs.hlsl cbuffer has no field '%s' -- it will read UNINITIALIZED\n"
                             "  memory. If the shader is stale, delete shader_cache/ and re-run.\n",
                             name);
    }
}

void ScenePointLightCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    invView = material->ComputeCB0FieldHandle("invView");
    invProj = material->ComputeCB0FieldHandle("invProj");
    camPos = material->ComputeCB0FieldHandle("camPosWS");
    lightCount = material->ComputeCB0FieldHandle("lightCount");
    screenSize = material->ComputeCB0FieldHandle("screenSize");
    invScreenSize = material->ComputeCB0FieldHandle("invScreenSize");
    invPointShadowSize = material->ComputeCB0FieldHandle("invPointShadowSize");
    useVsm = material->ComputeCB0FieldHandle("useVsm");
    vsmRefDist = material->ComputeCB0FieldHandle("vsmRefDist");
    localLateralTexels = material->ComputeCB0FieldHandle("localLateralTexels");
    localDepthPushTexels = material->ComputeCB0FieldHandle("localDepthPushTexels");
    vsmTexelBias = material->ComputeCB0FieldHandle("vsmTexelBias");
    vsmLocalMip = material->ComputeCB0FieldHandle("vsmLocalMip");
    vsmSmrtCounts = material->ComputeCB0FieldHandle("vsmSmrtCounts");
    vsmSmrtShape = material->ComputeCB0FieldHandle("vsmSmrtShape");
    vsmSmrtNormalBias = material->ComputeCB0FieldHandle("vsmSmrtNormalBias");
    viewProj = material->ComputeCB0FieldHandle("viewProj");
    projMatrix = material->ComputeCB0FieldHandle("projMatrix");
    contactShadowLength = material->ComputeCB0FieldHandle("contactShadowLength");
    contactShadowIntensity = material->ComputeCB0FieldHandle("contactShadowIntensity");
    contactShadowSteps = material->ComputeCB0FieldHandle("contactShadowSteps");
    contactShadowLengthInWS = material->ComputeCB0FieldHandle("contactShadowLengthInWS");
    contactShadowNormalOffset = material->ComputeCB0FieldHandle("contactShadowNormalOffset");
    contactShadowGrazingFade = material->ComputeCB0FieldHandle("contactShadowGrazingFade");
    contactShadowMinDist = material->ComputeCB0FieldHandle("contactShadowMinDist");
    contactShadowMaxDist = material->ComputeCB0FieldHandle("contactShadowMaxDist");
    contactShadowFadeBand = material->ComputeCB0FieldHandle("contactShadowFadeBand");
    contactShadowThickness = material->ComputeCB0FieldHandle("contactShadowThickness");
    contactShadowFrameId = material->ComputeCB0FieldHandle("contactShadowFrameId");
    contactShadowLocalMode = material->ComputeCB0FieldHandle("contactShadowLocalMode");
    lightPreExposure = material->ComputeCB0FieldHandle("lightPreExposure");
}

void SceneSpotLightCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    invView = material->ComputeCB0FieldHandle("invView");
    invProj = material->ComputeCB0FieldHandle("invProj");
    camPos = material->ComputeCB0FieldHandle("camPosWS");
    lightCount = material->ComputeCB0FieldHandle("lightCount");
    screenSize = material->ComputeCB0FieldHandle("screenSize");
    invScreenSize = material->ComputeCB0FieldHandle("invScreenSize");
    invShadowSize = material->ComputeCB0FieldHandle("invShadowSize");
    useVsm = material->ComputeCB0FieldHandle("useVsm");
    vsmRefDist = material->ComputeCB0FieldHandle("vsmRefDist");
    localLateralTexels = material->ComputeCB0FieldHandle("localLateralTexels");
    localDepthPushTexels = material->ComputeCB0FieldHandle("localDepthPushTexels");
    vsmTexelBias = material->ComputeCB0FieldHandle("vsmTexelBias");
    vsmLocalMip = material->ComputeCB0FieldHandle("vsmLocalMip");
    vsmSmrtCounts = material->ComputeCB0FieldHandle("vsmSmrtCounts");
    vsmSmrtShape = material->ComputeCB0FieldHandle("vsmSmrtShape");
    vsmSmrtNormalBias = material->ComputeCB0FieldHandle("vsmSmrtNormalBias");
    viewProj = material->ComputeCB0FieldHandle("viewProj");
    projMatrix = material->ComputeCB0FieldHandle("projMatrix");
    contactShadowLength = material->ComputeCB0FieldHandle("contactShadowLength");
    contactShadowIntensity = material->ComputeCB0FieldHandle("contactShadowIntensity");
    contactShadowSteps = material->ComputeCB0FieldHandle("contactShadowSteps");
    contactShadowLengthInWS = material->ComputeCB0FieldHandle("contactShadowLengthInWS");
    contactShadowNormalOffset = material->ComputeCB0FieldHandle("contactShadowNormalOffset");
    contactShadowGrazingFade = material->ComputeCB0FieldHandle("contactShadowGrazingFade");
    contactShadowMinDist = material->ComputeCB0FieldHandle("contactShadowMinDist");
    contactShadowMaxDist = material->ComputeCB0FieldHandle("contactShadowMaxDist");
    contactShadowFadeBand = material->ComputeCB0FieldHandle("contactShadowFadeBand");
    contactShadowThickness = material->ComputeCB0FieldHandle("contactShadowThickness");
    contactShadowFrameId = material->ComputeCB0FieldHandle("contactShadowFrameId");
    contactShadowLocalMode = material->ComputeCB0FieldHandle("contactShadowLocalMode");
    lightPreExposure = material->ComputeCB0FieldHandle("lightPreExposure");
}

void SceneSsrCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    view = material->ComputeCB0FieldHandle("view");
    proj = material->ComputeCB0FieldHandle("proj");
    invView = material->ComputeCB0FieldHandle("invView");
    invProj = material->ComputeCB0FieldHandle("invProj");
    clipToPrevClip = material->ComputeCB0FieldHandle("clipToPrevClip");
    depthA = material->ComputeCB0FieldHandle("depthA");
    depthB = material->ComputeCB0FieldHandle("depthB");
    zNear = material->ComputeCB0FieldHandle("zNear");
    zFar = material->ComputeCB0FieldHandle("zFar");
    screenSize = material->ComputeCB0FieldHandle("screenSize");
    invScreenSize = material->ComputeCB0FieldHandle("invScreenSize");
    technique = material->ComputeCB0FieldHandle("tech");
    useHzb = material->ComputeCB0FieldHandle("useHzb");
    hzbMipCount = material->ComputeCB0FieldHandle("hzbMipCount");
    frameIndexMod8 = material->ComputeCB0FieldHandle("frameIndexMod8");
    hzbSize = material->ComputeCB0FieldHandle("hzbSize");
    hzbInvSize = material->ComputeCB0FieldHandle("hzbInvSize");
    sceneColorHistoryValid = material->ComputeCB0FieldHandle("sceneColorHistoryValid");
    ueNumSteps = material->ComputeCB0FieldHandle("ueNumSteps");
    ueNumRays = material->ComputeCB0FieldHandle("ueNumRays");
    ueGlossyRays = material->ComputeCB0FieldHandle("ueGlossyRays");
    ueIntensity = material->ComputeCB0FieldHandle("ueIntensity");
    ueRoughnessMaskScale = material->ComputeCB0FieldHandle("ueRoughnessMaskScale");
    ueUseRoughnessTexture = material->ComputeCB0FieldHandle("ueUseRoughnessTexture");
    ueRoughnessOverride = material->ComputeCB0FieldHandle("ueRoughnessOverride");
    invPrevPreExposure = material->ComputeCB0FieldHandle("invPrevPreExposure");
    preExposure = material->ComputeCB0FieldHandle("preExposure");
    originMask = material->ComputeCB0FieldHandle("originMask");
    flatNormal = material->ComputeCB0FieldHandle("flatNormal");
}

void SceneBlurCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    dir = material->ComputeCB0FieldHandle("dir");
    radius = material->ComputeCB0FieldHandle("radius");
    glossyScale = material->ComputeCB0FieldHandle("glossyScale");
}

void SceneComposeCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    invView = material->ComputeCB0FieldHandle("invView");
    invProj = material->ComputeCB0FieldHandle("invProj");
    skyboxIntensity = material->ComputeCB0FieldHandle("skyboxIntensity");
    camPos = material->ComputeCB0FieldHandle("camPosWS");
    enableSkySpecular = material->ComputeCB0FieldHandle("enableSkySpecular");
    skySpecMipCount = material->ComputeCB0FieldHandle("skySpecMipCount");
    gtaoEnabled = material->ComputeCB0FieldHandle("gtaoEnabled");
    gtaoStrength = material->ComputeCB0FieldHandle("gtaoStrength");
    screenSize = material->ComputeCB0FieldHandle("screenSize");
    invScreenSize = material->ComputeCB0FieldHandle("invScreenSize");
    shoreWetnessWindow = material->ComputeCB0FieldHandle("shoreWetnessWindow");
    shoreWetnessAppearance = material->ComputeCB0FieldHandle("shoreWetnessAppearance");
    shoreWetnessFallback = material->ComputeCB0FieldHandle("shoreWetnessFallback");
    shoreWetnessBreakup = material->ComputeCB0FieldHandle("shoreWetnessBreakup");
    fogParams0 = material->ComputeCB0FieldHandle("fogParams0");
    fogParams1 = material->ComputeCB0FieldHandle("fogParams1");
    fogParams2 = material->ComputeCB0FieldHandle("fogParams2");
    fogSunDir = material->ComputeCB0FieldHandle("fogSunDir");
    fogSunColor = material->ComputeCB0FieldHandle("fogSunColor");
    fogInscatter = material->ComputeCB0FieldHandle("fogInscatter");
    fogSunDirectional = material->ComputeCB0FieldHandle("fogSunDirectional");
    fogDebugView = material->ComputeCB0FieldHandle("fogDebugView");
    preExposure = material->ComputeCB0FieldHandle("preExposure");
    fogVolumeParams = material->ComputeCB0FieldHandle("fogVolumeParams");
    fogVolumeZParams = material->ComputeCB0FieldHandle("fogVolumeZParams");
    skyViewPlanet = material->ComputeCB0FieldHandle("skyViewPlanet");
    aerialParams = material->ComputeCB0FieldHandle("aerialParams");
    aerialViewProj = material->ComputeCB0FieldHandle("aerialViewProj");
    cloudParams = material->ComputeCB0FieldHandle("cloudParams");
    cloudJitter = material->ComputeCB0FieldHandle("cloudJitter");
    sunDiscDir = material->ComputeCB0FieldHandle("sunDiscDir");
    sunDiscLuminance = material->ComputeCB0FieldHandle("sunDiscLuminance");
    skyVisParams = material->ComputeCB0FieldHandle("skyVisParams");
}

void SceneFxaaCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    invResolution = material->ComputeCB0FieldHandle("invResolution");
    subpix = material->ComputeCB0FieldHandle("subpix");
    edgeThreshold = material->ComputeCB0FieldHandle("edgeThreshold");
    edgeThresholdMin = material->ComputeCB0FieldHandle("edgeThresholdMin");
}

void SceneTonemapCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }
    exposureEnabled = material->ComputeCB0FieldHandle("exposureEnabled");
    preExposure = material->ComputeCB0FieldHandle("preExposure");
    preExposureActive = material->ComputeCB0FieldHandle("preExposureActive");
    toneCurve = material->ComputeCB0FieldHandle("toneCurve");
    ueColorPipeline = material->ComputeCB0FieldHandle("ueColorPipeline");
    expandGamut = material->ComputeCB0FieldHandle("expandGamut");
    blueCorrection = material->ComputeCB0FieldHandle("blueCorrection");
    vignetteIntensity = material->ComputeCB0FieldHandle("vignetteIntensity");
    agxSlope = material->ComputeCB0FieldHandle("agxSlope");
    agxPower = material->ComputeCB0FieldHandle("agxPower");
    agxSaturation = material->ComputeCB0FieldHandle("agxSaturation");
    gradeSaturation = material->ComputeCB0FieldHandle("gradeSaturation");
    gradeContrast = material->ComputeCB0FieldHandle("gradeContrast");
    gradeGamma = material->ComputeCB0FieldHandle("gradeGamma");
    gradeGain = material->ComputeCB0FieldHandle("gradeGain");
    gradeOffset = material->ComputeCB0FieldHandle("gradeOffset");
    filmSlope = material->ComputeCB0FieldHandle("filmSlope");
    filmToe = material->ComputeCB0FieldHandle("filmToe");
    filmShoulder = material->ComputeCB0FieldHandle("filmShoulder");
    filmBlackClip = material->ComputeCB0FieldHandle("filmBlackClip");
    filmWhiteClip = material->ComputeCB0FieldHandle("filmWhiteClip");
    localHighlightContrast = material->ComputeCB0FieldHandle("localHighlightContrast");
    localShadowContrast = material->ComputeCB0FieldHandle("localShadowContrast");
    localDetailStrength = material->ComputeCB0FieldHandle("localDetailStrength");
    localHighlightThreshold = material->ComputeCB0FieldHandle("localHighlightThreshold");
    localShadowThreshold = material->ComputeCB0FieldHandle("localShadowThreshold");
    localBlurredBlend = material->ComputeCB0FieldHandle("localBlurredBlend");
    bilateralMinLogLum = material->ComputeCB0FieldHandle("bilateralMinLogLum");
    bilateralInvLogLumRange = material->ComputeCB0FieldHandle("bilateralInvLogLumRange");
    nightVision = material->ComputeCB0FieldHandle("nightVision");
    nightTint = material->ComputeCB0FieldHandle("nightTint");
    bloomSceneApply = material->ComputeCB0FieldHandle("bloomSceneApply");
    bloomScatterApply = material->ComputeCB0FieldHandle("bloomScatterApply");
    sunRaysDir = material->ComputeCB0FieldHandle("sunRaysDir");
    sunRaysProj = material->ComputeCB0FieldHandle("sunRaysProj");
    sunRaysShape = material->ComputeCB0FieldHandle("sunRaysShape");
    sunRaysLook = material->ComputeCB0FieldHandle("sunRaysLook");
    sunRaysExtra = material->ComputeCB0FieldHandle("sunRaysExtra");
    sunRaysWidth = material->ComputeCB0FieldHandle("sunRaysWidth");
}

void SceneExposureHistogramCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }
    sampleGridX = material->ComputeCB0FieldHandle("sampleGridX");
    sampleGridY = material->ComputeCB0FieldHandle("sampleGridY");
    minLogLum = material->ComputeCB0FieldHandle("minLogLum");
    invPreExposure = material->ComputeCB0FieldHandle("invPreExposure");
    invLogLumRange = material->ComputeCB0FieldHandle("invLogLumRange");
    maskStrength = material->ComputeCB0FieldHandle("maskStrength");
    maskInnerRadius = material->ComputeCB0FieldHandle("maskInnerRadius");
    maskOuterRadius = material->ComputeCB0FieldHandle("maskOuterRadius");
    maskSkyBias = material->ComputeCB0FieldHandle("maskSkyBias");
    skyVisValid = material->ComputeCB0FieldHandle("skyVisValid");
}

void SceneExposureBaseLumCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }
    baseWidth = material->ComputeCB0FieldHandle("baseWidth");
    invPreExposure = material->ComputeCB0FieldHandle("invPreExposure");
    baseHeight = material->ComputeCB0FieldHandle("baseHeight");
    baseStage = material->ComputeCB0FieldHandle("baseStage");
    blurRadius = material->ComputeCB0FieldHandle("blurRadius");
}

void SceneExposureBilateralCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }
    invPreExposure = material->ComputeCB0FieldHandle("invPreExposure");
    minLogLum = material->ComputeCB0FieldHandle("minLogLum");
    invLogLumRange = material->ComputeCB0FieldHandle("invLogLumRange");
    inputWidth = material->ComputeCB0FieldHandle("inputWidth");
    inputHeight = material->ComputeCB0FieldHandle("inputHeight");
    tilesX = material->ComputeCB0FieldHandle("tilesX");
    tilesY = material->ComputeCB0FieldHandle("tilesY");
}

void SceneExposureSolveCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }
    minLogLum = material->ComputeCB0FieldHandle("minLogLum");
    invPreExposure = material->ComputeCB0FieldHandle("invPreExposure");
    logLumRange = material->ComputeCB0FieldHandle("logLumRange");
    lowPercentile = material->ComputeCB0FieldHandle("lowPercentile");
    highPercentile = material->ComputeCB0FieldHandle("highPercentile");
    compensationEv = material->ComputeCB0FieldHandle("compensationEv");
    manualCompensationEv = material->ComputeCB0FieldHandle("manualCompensationEv");
    minEv100 = material->ComputeCB0FieldHandle("minEv100");
    maxEv100 = material->ComputeCB0FieldHandle("maxEv100");
    deltaTime = material->ComputeCB0FieldHandle("deltaTime");
    speedUp = material->ComputeCB0FieldHandle("speedUp");
    speedDown = material->ComputeCB0FieldHandle("speedDown");
    manualEv100 = material->ComputeCB0FieldHandle("manualEv100");
    autoExposure = material->ComputeCB0FieldHandle("autoExposure");
    resetHistory = material->ComputeCB0FieldHandle("resetHistory");
    startDistance = material->ComputeCB0FieldHandle("startDistance");
    exponentialUpM = material->ComputeCB0FieldHandle("exponentialUpM");
    exponentialDownM = material->ComputeCB0FieldHandle("exponentialDownM");
    blackBucketInfluence = material->ComputeCB0FieldHandle("blackBucketInfluence");
    curvePoints = material->ComputeCB0FieldHandle("curvePoints");
    curveEvA = material->ComputeCB0FieldHandle("curveEvA");
    curveEvB = material->ComputeCB0FieldHandle("curveEvB");
    curveEvC = material->ComputeCB0FieldHandle("curveEvC");
    curveCompA = material->ComputeCB0FieldHandle("curveCompA");
    curveCompB = material->ComputeCB0FieldHandle("curveCompB");
    curveCompC = material->ComputeCB0FieldHandle("curveCompC");
    nightSteady = material->ComputeCB0FieldHandle("nightSteady");
    nightOpenSky = material->ComputeCB0FieldHandle("nightOpenSky");
}

// The selection outline's constants (render::kSelectionOutline; architecture plan R11: compiled in every build).
void SceneSelectionOutlineCBHandles::Populate(Material* material)
{
    *this = {};
    if (!material)
    {
        return;
    }

    screenSize = material->ComputeCB0FieldHandle("screenSize");
    selectedBit = material->ComputeCB0FieldHandle("selectedBit");
    outlineRadius = material->ComputeCB0FieldHandle("outlineRadius");
    outlineColor = material->ComputeCB0FieldHandle("outlineColor");
}

void SceneResourceBootstrapper::Initialize(Renderer* renderer, ID3D12GraphicsCommandList* uploadCmdList, UploadList* uploadKeepAlive)
{
    if (!renderer)
    {
        return;
    }

    EnsureMaterials(renderer);
    RefreshHandles();
}

void SceneResourceBootstrapper::Finalize(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    ID3D12GraphicsCommandList* uploadCmdList,
    UploadList* uploadKeepAlive,
    Skybox* skybox)
{
    {
        BOOT_SCOPE("Objects Init");
        for (const auto& obj : objects)
        {
            if (obj)
            {
                obj->Init(renderer, uploadCmdList, uploadKeepAlive);
            }
        }
    }

    RefreshHandles();
    BOOT_SCOPE("RefreshObjectMaterials");
    RefreshObjectMaterials(renderer, objects, skybox);
}

void SceneResourceBootstrapper::RefreshMaterialHandles(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    Skybox* skybox)
{
    EnsureMaterials(renderer);
    RefreshHandles();
    RefreshObjectMaterials(renderer, objects, skybox);
}

void SceneResourceBootstrapper::EnsureMaterials(Renderer* renderer)
{
    if (!renderer)
    {
        return;
    }

    auto* mm = renderer->GetMaterialManager();
    if (!matLighting_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/lighting_cs.hlsl";
        cd.csEntry = "CSMain";
        matLighting_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matPointLightCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/pointlight_cs.hlsl";
        cd.csEntry = "CSMain";
        matPointLightCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matSpotLightCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/spotlight_cs.hlsl";
        cd.csEntry = "CSMain";
        matSpotLightCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matComposeCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/compose_cs.hlsl";
        cd.csEntry = "CSMain";
        matComposeCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matTonemapCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/tonemap_cs.hlsl";
        cd.csEntry = "CSMain";
        matTonemapCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matFxaaCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/fxaa_cs.hlsl";
        cd.csEntry = "CSMain";
        matFxaaCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // P2: two entry points out of one histogram shader, plus the solve. Materials are keyed by
    // (file, entry), so the clear and the build are separate Material objects over the same file.
    if (!matExposureClearCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/exposure_histogram_cs.hlsl";
        cd.csEntry = "CSClear";
        matExposureClearCS_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matExposureBuildCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/exposure_histogram_cs.hlsl";
        cd.csEntry = "CSBuild";
        matExposureBuildCS_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matExposureBaseLumCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/exposure_baselum_cs.hlsl";
        cd.csEntry = "CSMain";
        matExposureBaseLumCS_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matExposureBilateralCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/exposure_bilateral_cs.hlsl";
        cd.csEntry = "CSMain";
        matExposureBilateralCS_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matExposureSolveCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/exposure_solve_cs.hlsl";
        cd.csEntry = "CSMain";
        matExposureSolveCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matGtaoCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gtao_cs.hlsl";
        cd.csEntry = "CSMain";
        matGtaoCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matGtaoFilterCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gtao_filter_cs.hlsl";
        cd.csEntry = "CSMain";
        matGtaoFilterCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matGtaoTemporalCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gtao_temporal_cs.hlsl";
        cd.csEntry = "CSMain";
        matGtaoTemporalCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matSsrTemporalCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/ssr_temporal_cs.hlsl";
        cd.csEntry = "CSMain";
        matSsrTemporalCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matGtaoUpsampleCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/gtao_upsample_cs.hlsl";
        cd.csEntry = "CSMain";
        matGtaoUpsampleCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matHzbCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/hzb_build_cs.hlsl";
        cd.csEntry = "CSMain";
        matHzbCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // Volumetric fog (plan part A). Optional like the rest: a failed PSO leaves the pass
    // unregistered (DecideFrame gates on both) and the analytic fog alone, as before the plan.
    if (!matFogScatterCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/fog_scatter_cs.hlsl";
        cd.csEntry = "CSMain";
        // The sky's visibility in the air traces the TLAS (inline RayQuery): compiled in only where RT exists.
        fogScatterTracesSky_ = renderer->IsRaytracingSupported();
        if (fogScatterTracesSky_) { cd.defines.emplace_back("FOG_SKY_OCCLUSION", "1"); }
        matFogScatterCS_ = mm->GetOrCreateCompute(renderer, cd);
        if (!matFogScatterCS_ || !matFogScatterCS_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::Render, "fog_scatter_cs.hlsl did not build a PSO; volumetric fog off");
            matFogScatterCS_.reset();
        }
    }
    if (!matFogIntegrateCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/fog_integrate_cs.hlsl";
        cd.csEntry = "CSMain";
        matFogIntegrateCS_ = mm->GetOrCreateCompute(renderer, cd);
        if (!matFogIntegrateCS_ || !matFogIntegrateCS_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::Render, "fog_integrate_cs.hlsl did not build a PSO; volumetric fog off");
            matFogIntegrateCS_.reset();
        }
    }
    // Plan A7 light shafts (UE LightShaftBloom): four entry points of one file. Optional like the fog:
    // a failed PSO leaves the pass unregistered (DecideFrame gates on all four).
    {
        static const char* const kLightShaftEntries[kLightShaftKernels] = { "CSDownsample", "CSBlur", "CSApply", "CSTemporal" };
        for (UINT k = 0u; k < kLightShaftKernels; ++k)
        {
            if (matLightShaftCS_[k]) { continue; }
            Material::ComputeDesc cd{};
            cd.shaderFile = L"shaders/light_shafts_cs.hlsl";
            cd.csEntry = kLightShaftEntries[k];
            matLightShaftCS_[k] = mm->GetOrCreateCompute(renderer, cd);
            if (!matLightShaftCS_[k] || !matLightShaftCS_[k]->GetPipelineState())
            {
                LOG_ERROR(logging::LogCategory::Render, "light_shafts_cs.hlsl:{} did not build a PSO; light shafts off", kLightShaftEntries[k]);
                matLightShaftCS_[k].reset();
            }
        }
    }

    if (!matBloomCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/bloom_cs.hlsl";
        cd.csEntry = "CSMain";
        matBloomCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matBloomFftCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/bloom_fft_cs.hlsl";
        cd.csEntry = "CSMain";
        matBloomFftCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matBloomConvCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/bloom_conv_cs.hlsl";
        cd.csEntry = "CSMain";
        matBloomConvCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // P8C-2 step 5a: the bokeh scatter. One quad per tile of the thresholded scene, additive into
    // the flare accumulation target; the VS collapses dark tiles to zero-size quads. No vertex
    // buffer -- SV_VertexID/SV_InstanceID only, like the debug blit.
    // B6.1: the screen-space fog for the depth-writing transparents. Blend ONE / SRC_ALPHA so the
    // shader can output (in-scattered light, transmittance) and the hardware computes
    // dst * T + inscatter -- UE's own fog blend state (RenderViewFog). No depth: the pass reads the
    // depth buffer as an SRV, so nothing may be bound as a DSV while it draws.
    if (!matFogApply_)
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/fog_apply.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = "";
        gd.numRT = 1;
        gd.rtvFormats[0] = render::kSceneColorFormat;
        gd.dsvFormat = DXGI_FORMAT_UNKNOWN;
        gd.depth.DepthEnable = FALSE;
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        auto& rt = gd.blend.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_SRC_ALPHA;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ZERO;
        rt.DestBlendAlpha = D3D12_BLEND_ONE;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        matFogApply_ = mm->GetOrCreateGraphics(renderer, gd);
    }

    if (!matLensFlare_)
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/lens_flare.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = "";
        gd.numRT = 1;
        gd.rtvFormats[0] = render::kBloomFormat;
        gd.dsvFormat = DXGI_FORMAT_UNKNOWN;
        gd.depth.DepthEnable = FALSE;
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        auto& rt = gd.blend.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ONE;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ONE;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        matLensFlare_ = mm->GetOrCreateGraphics(renderer, gd);
        // bloom.ghostMeshShader: the same scatter as a mesh shader (lens_flare.hlsl MSMain), only the bright tiles' quads.
        if (renderer->RhiDevice().SupportsMeshShaders())
        {
            gd.msEntry = "MSMain";
            matLensFlareMs_ = mm->GetOrCreateGraphics(renderer, gd);
            if (!matLensFlareMs_ || !matLensFlareMs_->GetPipelineState())
            {
                LOG_WARNING(logging::LogCategory::Render, "lens flare: the mesh shader scatter's PSO failed; the vertex shader's draws every tile");
                matLensFlareMs_.reset();
            }
        }
    }

    if (!matDebugPreviewCS_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/debug_preview_cs.hlsl";
        cd.csEntry = "CSMain";
        matDebugPreviewCS_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matSSR_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/ssr_cs.hlsl";
        cd.csEntry = "CSMain";
        // Independent opt-ins: optimized keeps the legacy fallback; Batch4 only reschedules coarse reads.
        cd.defines.emplace_back("SSR_LOGMARCH_OPTIMIZED", "1");
        cd.defines.emplace_back("SSR_LOGMARCH_BATCH4", "1");
        // The tracer's two budgets, stated here so the P14 ablation is reproducible without
        // editing a shader. Compile-time on purpose: a constant-buffer bound cost ~4%.
        cd.defines.emplace_back("SSR_LOGMARCH_COARSE_STEPS", "128");
        cd.defines.emplace_back("SSR_LOGMARCH_REFINE_STEPS", "8");
        matSSR_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matWaterComposite_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/water_composite_cs.hlsl";
        cd.csEntry = "CSMain";
        matWaterComposite_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matBlur_)
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/reflection_blur_cs.hlsl";
        cd.csEntry = "CSMain";
        matBlur_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // The selection outline's materials: only with the editor (render::kSelectionOutline), never loaded without it.
    if constexpr (render::kSelectionOutline)
    {
        if (!matSelectionOutlineCS_)
        {
            Material::ComputeDesc cd{};
            cd.shaderFile = L"shaders/selection_outline_cs.hlsl";
            cd.csEntry = "CSMain";
            matSelectionOutlineCS_ = mm->GetOrCreateCompute(renderer, cd);
        }

        if (!matSelectionStencil_)
        {
            Material::GraphicsDesc gd{};
            gd.shaderFile = L"shaders/selection_stencil.hlsl";
            gd.vsEntry = "VSMain";
            gd.psEntry = "PSMain";
            gd.inputLayoutKey = "PosNormTanUV";
            gd.numRT = 0;
            gd.dsvFormat = renderer->GetDsvFormat();
            // Selection uses an x-ray silhouette: stencil the selected mesh even
            // where scene geometry is closer, then outline that projected contour.
            gd.depth.DepthEnable = FALSE;
            gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            gd.depth.StencilEnable = TRUE;
            gd.depth.StencilReadMask = 0xff;
            gd.depth.StencilWriteMask = kEditorSelectionStencilBit;
            gd.depth.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
            gd.depth.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
            gd.depth.FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
            gd.depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            gd.depth.BackFace = gd.depth.FrontFace;
            gd.raster.CullMode = D3D12_CULL_MODE_NONE;
            matSelectionStencil_ = mm->GetOrCreateGraphics(renderer, gd);
        }
    }

    // S6 RT debug viz: a cs_6_5 RayQuery shader. Only built on RT-capable
    // hardware (else the cs_6_5 compile would fail / fall back); the debug pass
    // is gated on the same support, so it stays null otherwise.
    if (!matRtDebug_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_debug_cs.hlsl";
        cd.csEntry = "CSMain";
        matRtDebug_ = mm->GetOrCreateCompute(renderer, cd);
    }

    if (!matRtReflect_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_reflections_cs.hlsl";
        cd.csEntry = "CSMain";
        matRtReflect_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // Gather-then-shade split of the OPAQUE RT reflection (async-compute prep): trace = traversal
    // + full hit shading except the lit-HDR sample, resolve = payload + lightT. The monolithic
    // matRtReflect_ stays for the glass dispatch.
    if (!matRtTrace_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_trace_cs.hlsl";
        cd.csEntry = "CSMain";
        matRtTrace_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // L8: both again, walking the world light grid (RT_REFLECT_WORLD_GRID=1, rt_reflect_common.hlsli). The scene renderer
    // takes these when the frame's grid serves the consumer's lamps; the two above walk every lamp alone (by measurement:
    // the grid's branch compiled into them, not taken, cost the RT trace 0.02 ms at the bathroom and the beach).
    if (!matRtReflectGrid_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_reflections_cs.hlsl";
        cd.csEntry = "CSMain";
        cd.defines = { { "RT_REFLECT_WORLD_GRID", "1" } };
        matRtReflectGrid_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matRtTraceGrid_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_trace_cs.hlsl";
        cd.csEntry = "CSMain";
        cd.defines = { { "RT_REFLECT_WORLD_GRID", "1" } };
        matRtTraceGrid_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // Interior lighting plan S: the RT sky visibility -- this frame's rays (CSTrace)...
    if (!matSkyVis_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_sky_visibility_cs.hlsl";
        cd.csEntry = "CSTrace";
        matSkyVis_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // ...filtered in space and blended into the history (CSAccumulate, UE DFAO's order).
    if (!matSkyVisAccumulate_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_sky_visibility_cs.hlsl";
        cd.csEntry = "CSAccumulate";
        matSkyVisAccumulate_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // ...and the A/B's filter over the accumulation (`skyVis.filterFirst:0`, the order before 2026-10-27).
    if (!matSkyVisFilterHistory_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_sky_visibility_cs.hlsl";
        cd.csEntry = "CSFilterHistory";
        matSkyVisFilterHistory_ = mm->GetOrCreateCompute(renderer, cd);
    }
    // The RT reflection's glossy filter: the reflection's mip pyramid and the GGX-lobe gather from it.
    if (!matReflectionPyramid_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/reflection_pyramid_cs.hlsl";
        cd.csEntry = "CSMain";
        matReflectionPyramid_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matReflectionGlossy_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/reflection_glossy_cs.hlsl";
        cd.csEntry = "CSMain";
        matReflectionGlossy_ = mm->GetOrCreateCompute(renderer, cd);
    }
    if (!matRtResolve_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_resolve_cs.hlsl";
        cd.csEntry = "CSMain";
        matRtResolve_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // RW: wind deform for per-instance dynamic BLASes -- only meaningful with RT.
    if (!matRtWindDeform_ && renderer->IsRaytracingSupported())
    {
        Material::ComputeDesc cd{};
        cd.shaderFile = L"shaders/rt_wind_deform_cs.hlsl";
        cd.csEntry = "CSMain";
        matRtWindDeform_ = mm->GetOrCreateCompute(renderer, cd);
    }

    // S15b: glass reflection G-buffer prepass PSO (front-face normal RTV + depth DSV). Built on
    // all HW — glass off-screen reflections work in SSR mode too (ssr_cs), not just RT.
    if (!matGlassReflPrepass_)
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/glass_refl_prepass.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = "PosNormTanUV";
        gd.numRT = 1;
        gd.rtvFormats[0] = renderer->GetGBuffer1Format();
        gd.dsvFormat = renderer->GetDsvFormat();
        gd.depth.DepthEnable = TRUE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // reverse-Z, front-most wins
        gd.raster.CullMode = D3D12_CULL_MODE_BACK;
        matGlassReflPrepass_ = mm->GetOrCreateGraphics(renderer, gd);
    }

    if (!matDebug_)
    {
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/debug_texture.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = "";
        gd.numRT = 1;
        gd.rtvFormats[0] = renderer->GetBackbufferFormat();
        gd.dsvFormat = DXGI_FORMAT_UNKNOWN;
        gd.depth.DepthEnable = FALSE;
        matDebug_ = mm->GetOrCreateGraphics(renderer, gd);
    }
}

void SceneResourceBootstrapper::RefreshObjectMaterials(Renderer* renderer,
    const std::vector<std::unique_ptr<RenderableObjectBase>>& objects,
    Skybox* skybox)
{
    for (const auto& obj : objects)
    {
        if (obj)
        {
            obj->OnMaterialHotReload(renderer);
        }
    }

    if (skybox)
    {
        skybox->OnMaterialHotReload(renderer);
    }
}

void SceneResourceBootstrapper::RefreshHandles()
{
    lightingHandles_.Populate(matLighting_.get());
    pointHandles_.Populate(matPointLightCS_.get());
    spotHandles_.Populate(matSpotLightCS_.get());
    composeHandles_.Populate(matComposeCS_.get());
    fxaaHandles_.Populate(matFxaaCS_.get());
    tonemapHandles_.Populate(matTonemapCS_.get());
    exposureHistogramHandles_.Populate(matExposureBuildCS_.get());
    exposureSolveHandles_.Populate(matExposureSolveCS_.get());
    exposureBaseLumHandles_.Populate(matExposureBaseLumCS_.get());
    exposureBilateralHandles_.Populate(matExposureBilateralCS_.get());
    gtaoHandles_.Populate(matGtaoCS_.get());
    gtaoFilterHandles_.Populate(matGtaoFilterCS_.get());
    gtaoTemporalHandles_.Populate(matGtaoTemporalCS_.get());
    ssrTemporalHandles_.Populate(matSsrTemporalCS_.get());
    gtaoUpsampleHandles_.Populate(matGtaoUpsampleCS_.get());
    hzbHandles_.Populate(matHzbCS_.get());
    fogScatterHandles_.Populate(matFogScatterCS_.get(), 1u);   // FogCB at b1 (b0 = lighting)
    fogIntegrateHandles_.Populate(matFogIntegrateCS_.get(), 0u);
    for (UINT k = 0u; k < kLightShaftKernels; ++k) { lightShaftHandles_[k].Populate(matLightShaftCS_[k].get()); }
    bloomHandles_.Populate(matBloomCS_.get());
    bloomFftHandles_.Populate(matBloomFftCS_.get());
    bloomConvHandles_.Populate(matBloomConvCS_.get());
    lensFlareHandles_.Populate(matLensFlare_.get());
    debugPreviewHandles_.Populate(matDebugPreviewCS_.get());
    ssrHandles_.Populate(matSSR_.get());
    blurHandles_.Populate(matBlur_.get());
    selectionOutlineHandles_.Populate(matSelectionOutlineCS_.get());
}

UINT SceneResourceBootstrapper::GetLightingCBSizeBytes() const
{
    return matLighting_ ? matLighting_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetPointLightCBSizeBytes() const
{
    return matPointLightCS_ ? matPointLightCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetSpotLightCBSizeBytes() const
{
    return matSpotLightCS_ ? matSpotLightCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetSsrCBSizeBytes() const
{
    return matSSR_ ? matSSR_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetWaterCompositeCBSizeBytes() const
{
    return matWaterComposite_ ? matWaterComposite_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetBlurCBSizeBytes() const
{
    return matBlur_ ? matBlur_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetComposeCBSizeBytes() const
{
    return matComposeCS_ ? matComposeCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetFxaaCBSizeBytes() const
{
    return matFxaaCS_ ? matFxaaCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetTonemapCBSizeBytes() const
{
    return matTonemapCS_ ? matTonemapCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetExposureHistogramCBSizeBytes() const
{
    return matExposureBuildCS_ ? matExposureBuildCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void GtaoHandles::Populate(Material* material)
{
    if (!material) { return; }
    view = material->ComputeCB0FieldHandle("view");
    invProj = material->ComputeCB0FieldHandle("invProj");
    aoSize = material->ComputeCB0FieldHandle("aoSize");
    invAoSize = material->ComputeCB0FieldHandle("invAoSize");
    depthA = material->ComputeCB0FieldHandle("depthA");
    depthB = material->ComputeCB0FieldHandle("depthB");
    worldRadius = material->ComputeCB0FieldHandle("worldRadius");
    thickness = material->ComputeCB0FieldHandle("thickness");
    intensity = material->ComputeCB0FieldHandle("intensity");
    fadeStart = material->ComputeCB0FieldHandle("fadeStart");
    fadeEnd = material->ComputeCB0FieldHandle("fadeEnd");
    invTanHalfFovY = material->ComputeCB0FieldHandle("invTanHalfFovY");
    numAngles = material->ComputeCB0FieldHandle("numAngles");
    numSteps = material->ComputeCB0FieldHandle("numSteps");
    frameIndex = material->ComputeCB0FieldHandle("frameIndex");
    useGBufferNormal = material->ComputeCB0FieldHandle("useGBufferNormal");
    useHzb = material->ComputeCB0FieldHandle("useHzb");
    hzbMipBias = material->ComputeCB0FieldHandle("hzbMipBias");
    hzbMipCount = material->ComputeCB0FieldHandle("hzbMipCount");
    skyRadius = material->ComputeCB0FieldHandle("skyRadius");
    skyMipBias = material->ComputeCB0FieldHandle("skyMipBias");
    skyIntensity = material->ComputeCB0FieldHandle("skyIntensity");
}

UINT SceneResourceBootstrapper::GetGtaoCBSizeBytes() const
{
    return matGtaoCS_ ? matGtaoCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteGtaoConstants(const GtaoPassConstants& d, uint8_t* dest) const
{
    if (!matGtaoCS_ || !dest) { return; }
    const auto& h = gtaoHandles_;
    matGtaoCS_->UpdateCBField(h.view, d.view, dest);
    matGtaoCS_->UpdateCBField(h.invProj, d.invProj, dest);
    matGtaoCS_->UpdateCBField(h.aoSize, d.aoSize, dest);
    matGtaoCS_->UpdateCBField(h.invAoSize, d.invAoSize, dest);
    matGtaoCS_->UpdateCBField(h.depthA, d.depthA, dest);
    matGtaoCS_->UpdateCBField(h.depthB, d.depthB, dest);
    matGtaoCS_->UpdateCBField(h.worldRadius, d.worldRadius, dest);
    matGtaoCS_->UpdateCBField(h.thickness, d.thickness, dest);
    matGtaoCS_->UpdateCBField(h.intensity, d.intensity, dest);
    matGtaoCS_->UpdateCBField(h.fadeStart, d.fadeStart, dest);
    matGtaoCS_->UpdateCBField(h.fadeEnd, d.fadeEnd, dest);
    matGtaoCS_->UpdateCBField(h.invTanHalfFovY, d.invTanHalfFovY, dest);
    matGtaoCS_->UpdateCBField(h.numAngles, d.numAngles, dest);
    matGtaoCS_->UpdateCBField(h.numSteps, d.numSteps, dest);
    matGtaoCS_->UpdateCBField(h.frameIndex, d.frameIndex, dest);
    matGtaoCS_->UpdateCBField(h.useGBufferNormal, d.useGBufferNormal, dest);
    matGtaoCS_->UpdateCBField(h.useHzb, d.useHzb, dest);
    matGtaoCS_->UpdateCBField(h.hzbMipBias, d.hzbMipBias, dest);
    matGtaoCS_->UpdateCBField(h.hzbMipCount, d.hzbMipCount, dest);
    matGtaoCS_->UpdateCBField(h.skyRadius, d.skyRadius, dest);
    matGtaoCS_->UpdateCBField(h.skyMipBias, d.skyMipBias, dest);
    matGtaoCS_->UpdateCBField(h.skyIntensity, d.skyIntensity, dest);
}

void GtaoFilterHandles::Populate(Material* material)
{
    if (!material) { return; }
    aoSize = material->ComputeCB0FieldHandle("aoSize");
    invAoSize = material->ComputeCB0FieldHandle("invAoSize");
    outSize = material->ComputeCB0FieldHandle("outSize");
    invOutSize = material->ComputeCB0FieldHandle("invOutSize");
    depthA = material->ComputeCB0FieldHandle("depthA");
    depthB = material->ComputeCB0FieldHandle("depthB");
    planeTolerance = material->ComputeCB0FieldHandle("planeTolerance");
    blendWeight = material->ComputeCB0FieldHandle("blendWeight");
    upsampleTolerance = material->ComputeCB0FieldHandle("upsampleTolerance");
    historyValid = material->ComputeCB0FieldHandle("historyValid");
    filterRadius = material->ComputeCB0FieldHandle("filterRadius");
    temporalClampRange = material->ComputeCB0FieldHandle("temporalClampRange");
}

namespace
{
// The three P6B filter kernels declare the SAME cbuffer, so one writer serves all of them; only
// the (material, handles) pair differs. Written out rather than repeated three times because the
// failure mode of a drifting copy is a field that silently keeps its default.
void WriteGtaoFilterCB(Material* material, const GtaoFilterHandles& h,
                       const GtaoFilterConstants& d, uint8_t* dest)
{
    if (!material || !dest) { return; }
    material->UpdateCBField(h.aoSize, d.aoSize, dest);
    material->UpdateCBField(h.invAoSize, d.invAoSize, dest);
    material->UpdateCBField(h.outSize, d.outSize, dest);
    material->UpdateCBField(h.invOutSize, d.invOutSize, dest);
    material->UpdateCBField(h.depthA, d.depthA, dest);
    material->UpdateCBField(h.depthB, d.depthB, dest);
    material->UpdateCBField(h.planeTolerance, d.planeTolerance, dest);
    material->UpdateCBField(h.blendWeight, d.blendWeight, dest);
    material->UpdateCBField(h.upsampleTolerance, d.upsampleTolerance, dest);
    material->UpdateCBField(h.historyValid, d.historyValid, dest);
    material->UpdateCBField(h.filterRadius, d.filterRadius, dest);
    material->UpdateCBField(h.temporalClampRange, d.temporalClampRange, dest);
}
} // namespace

void DebugPreviewHandles::Populate(Material* material)
{
    if (!material) { return; }
    previewSize = material->ComputeCB0FieldHandle("previewSize");
    gain = material->ComputeCB0FieldHandle("gain");
    stretch = material->ComputeCB0FieldHandle("stretch");
    showAlpha = material->ComputeCB0FieldHandle("showAlpha");
}

UINT SceneResourceBootstrapper::GetDebugPreviewCBSizeBytes() const
{
    return matDebugPreviewCS_
        ? matDebugPreviewCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteDebugPreviewConstants(const DebugPreviewConstants& d,
    uint8_t* dest) const
{
    if (!matDebugPreviewCS_ || !dest) { return; }
    matDebugPreviewCS_->UpdateCBField(debugPreviewHandles_.previewSize, d.previewSize, dest);
    matDebugPreviewCS_->UpdateCBField(debugPreviewHandles_.gain, d.gain, dest);
    matDebugPreviewCS_->UpdateCBField(debugPreviewHandles_.stretch, d.stretch, dest);
    matDebugPreviewCS_->UpdateCBField(debugPreviewHandles_.showAlpha, d.showAlpha, dest);
}

void HzbHandles::Populate(Material* material)
{
    if (!material) { return; }
    dstSize = material->ComputeCB0FieldHandle("dstSize");
    srcSize = material->ComputeCB0FieldHandle("srcSize");
    fromDepth = material->ComputeCB0FieldHandle("fromDepth");
    writeClosest = material->ComputeCB0FieldHandle("writeClosest");
}

void FogHandles::Populate(Material* material, UINT cbRegister)
{
    if (!material) { return; }
    gridZParams = material->ComputeCBFieldHandle(cbRegister, "fogGridZParams");
    nearFadeInInv = material->ComputeCBFieldHandle(cbRegister, "fogNearFadeInInv");
    gridSize = material->ComputeCBFieldHandle(cbRegister, "fogGridSize");
    flags = material->ComputeCBFieldHandle(cbRegister, "fogFlags");
    invViewProjNoJitter = material->ComputeCBFieldHandle(cbRegister, "fogInvViewProjNoJitter");
    prevViewProjNoJitter = material->ComputeCBFieldHandle(cbRegister, "fogPrevViewProjNoJitter");
    projZ = material->ComputeCBFieldHandle(cbRegister, "fogProjZ");
    jitter = material->ComputeCBFieldHandle(cbRegister, "fogJitter");
    medium0 = material->ComputeCBFieldHandle(cbRegister, "fogMedium0");
    medium1 = material->ComputeCBFieldHandle(cbRegister, "fogMedium1");
    medium2 = material->ComputeCBFieldHandle(cbRegister, "fogMedium2");
    misc = material->ComputeCBFieldHandle(cbRegister, "fogMisc");
    local = material->ComputeCBFieldHandle(cbRegister, "fogLocal");
    localParams = material->ComputeCBFieldHandle(cbRegister, "fogLocalParams");
    localParams2 = material->ComputeCBFieldHandle(cbRegister, "fogLocalParams2");
    depthParams = material->ComputeCBFieldHandle(cbRegister, "fogDepthParams");
}

namespace
{
    void WriteFogConstantsTo(Material* material, const FogHandles& h, const FogPassConstants& d, uint8_t* dest)
    {
        if (!material || !dest) { return; }
        material->UpdateCBField(h.gridZParams, d.gridZParams, dest);
        material->UpdateCBField(h.nearFadeInInv, d.nearFadeInInv, dest);
        material->UpdateCBField(h.gridSize, d.gridSize, dest);
        material->UpdateCBField(h.flags, d.flags, dest);
        material->UpdateCBField(h.invViewProjNoJitter, d.invViewProjNoJitter, dest);
        material->UpdateCBField(h.prevViewProjNoJitter, d.prevViewProjNoJitter, dest);
        material->UpdateCBField(h.projZ, d.projZ, dest);
        material->UpdateCBField(h.jitter, d.jitter, dest);
        material->UpdateCBField(h.medium0, d.medium0, dest);
        material->UpdateCBField(h.medium1, d.medium1, dest);
        material->UpdateCBField(h.medium2, d.medium2, dest);
        material->UpdateCBField(h.misc, d.misc, dest);
        material->UpdateCBField(h.local, d.local, dest);
        material->UpdateCBField(h.localParams, d.localParams, dest);
        material->UpdateCBField(h.localParams2, d.localParams2, dest);
        material->UpdateCBField(h.depthParams, d.depthParams, dest);
    }
}

UINT SceneResourceBootstrapper::GetFogScatterCBSizeBytes() const
{
    return matFogScatterCS_ ? matFogScatterCS_->GetCBSizeBytesAligned(1, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetFogIntegrateCBSizeBytes() const
{
    return matFogIntegrateCS_ ? matFogIntegrateCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteFogScatterConstants(const FogPassConstants& d, uint8_t* dest) const
{
    WriteFogConstantsTo(matFogScatterCS_.get(), fogScatterHandles_, d, dest);
}

void SceneResourceBootstrapper::WriteFogIntegrateConstants(const FogPassConstants& d, uint8_t* dest) const
{
    WriteFogConstantsTo(matFogIntegrateCS_.get(), fogIntegrateHandles_, d, dest);
}

void LightShaftHandles::Populate(Material* material)
{
    if (!material) { return; }
    origin = material->ComputeCB0FieldHandle("lsOrigin");
    bloom = material->ComputeCB0FieldHandle("lsBloom");
    tint = material->ComputeCB0FieldHandle("lsTint");
    depth = material->ComputeCB0FieldHandle("lsDepth");
    size = material->ComputeCB0FieldHandle("lsSize");
    invSize = material->ComputeCB0FieldHandle("lsInvSize");
    temporal = material->ComputeCB0FieldHandle("lsTemporal");
}

UINT SceneResourceBootstrapper::GetLightShaftCBSizeBytes(UINT kernel) const
{
    return (kernel < kLightShaftKernels && matLightShaftCS_[kernel])
        ? matLightShaftCS_[kernel]->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteLightShaftConstants(UINT kernel, const LightShaftConstants& d, uint8_t* dest) const
{
    if (kernel >= kLightShaftKernels || !matLightShaftCS_[kernel] || !dest) { return; }
    Material* material = matLightShaftCS_[kernel].get();
    const LightShaftHandles& h = lightShaftHandles_[kernel];
    material->UpdateCBField(h.origin, d.origin, dest);
    material->UpdateCBField(h.bloom, d.bloom, dest);
    material->UpdateCBField(h.tint, d.tint, dest);
    material->UpdateCBField(h.depth, d.depth, dest);
    material->UpdateCBField(h.size, d.size, dest);
    material->UpdateCBField(h.invSize, d.invSize, dest);
    material->UpdateCBField(h.temporal, d.temporal, dest);
}

UINT SceneResourceBootstrapper::GetHzbCBSizeBytes() const
{
    return matHzbCS_ ? matHzbCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void BloomHandles::Populate(Material* material)
{
    if (!material) { return; }
    stage = material->ComputeCB0FieldHandle("stage");
    exposureEnabled = material->ComputeCB0FieldHandle("exposureEnabled");
    dstSize = material->ComputeCB0FieldHandle("dstSize");
    srcSize = material->ComputeCB0FieldHandle("srcSize");
    threshold = material->ComputeCB0FieldHandle("threshold");
    softKnee = material->ComputeCB0FieldHandle("softKnee");
    radius = material->ComputeCB0FieldHandle("radius");
    fireflyClamp = material->ComputeCB0FieldHandle("fireflyClamp");
    levelWeight = material->ComputeCB0FieldHandle("levelWeight");
    srcWeight = material->ComputeCB0FieldHandle("srcWeight");
}

UINT SceneResourceBootstrapper::GetBloomCBSizeBytes() const
{
    return matBloomCS_ ? matBloomCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void BloomFftHandles::Populate(Material* material)
{
    if (!material) { return; }
    transformSize = material->ComputeCB0FieldHandle("transformSize");
    isVertical = material->ComputeCB0FieldHandle("isVertical");
    isInverse = material->ComputeCB0FieldHandle("isInverse");
    mode = material->ComputeCB0FieldHandle("mode");
    lineCount = material->ComputeCB0FieldHandle("lineCount");
    loadLimit = material->ComputeCB0FieldHandle("loadLimit");
    writeLimit = material->ComputeCB0FieldHandle("writeLimit");
}

UINT SceneResourceBootstrapper::GetBloomFftCBSizeBytes() const
{
    return matBloomFftCS_ ? matBloomFftCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void BloomConvHandles::Populate(Material* material)
{
    if (!material) { return; }
    convStage = material->ComputeCB0FieldHandle("convStage");
    exposureEnabled = material->ComputeCB0FieldHandle("exposureEnabled");
    transformSize = material->ComputeCB0FieldHandle("transformSize");
    imageSize = material->ComputeCB0FieldHandle("imageSize");
    sourceSize = material->ComputeCB0FieldHandle("sourceSize");
    preFilterMin = material->ComputeCB0FieldHandle("preFilterMin");
    preFilterMax = material->ComputeCB0FieldHandle("preFilterMax");
    preFilterMult = material->ComputeCB0FieldHandle("preFilterMult");
    kernelSpanTexels = material->ComputeCB0FieldHandle("kernelSpanTexels");
    kernelBoxTaps = material->ComputeCB0FieldHandle("kernelBoxTaps");
    kernelBoxStep = material->ComputeCB0FieldHandle("kernelBoxStep");
    kernelClampLevel = material->ComputeCB0FieldHandle("kernelClampLevel");
    kernelCenterUV = material->ComputeCB0FieldHandle("kernelCenterUV");
    resolveScale = material->ComputeCB0FieldHandle("resolveScale");
    leHighlightContrast = material->ComputeCB0FieldHandle("leHighlightContrast");
    leShadowContrast = material->ComputeCB0FieldHandle("leShadowContrast");
    leDetailStrength = material->ComputeCB0FieldHandle("leDetailStrength");
    leBlurredBlend = material->ComputeCB0FieldHandle("leBlurredBlend");
    leHighlightThreshold = material->ComputeCB0FieldHandle("leHighlightThreshold");
    leShadowThreshold = material->ComputeCB0FieldHandle("leShadowThreshold");
    leMinLogLum = material->ComputeCB0FieldHandle("leMinLogLum");
    leInvLogLumRange = material->ComputeCB0FieldHandle("leInvLogLumRange");
    leExposure = material->ComputeCB0FieldHandle("leExposure");
    anamorphicIntensity = material->ComputeCB0FieldHandle("anamorphicIntensity");
    anamorphicLength = material->ComputeCB0FieldHandle("anamorphicLength");
    anamorphicSigma = material->ComputeCB0FieldHandle("anamorphicSigma");
    anamorphicThreshold = material->ComputeCB0FieldHandle("anamorphicThreshold");
    anamorphicChroma = material->ComputeCB0FieldHandle("anamorphicChroma");
    anamorphicTint = material->ComputeCB0FieldHandle("anamorphicTint");
    streakWeight = material->ComputeCB0FieldHandle("streakWeight");
    streakSrcWeight = material->ComputeCB0FieldHandle("streakSrcWeight");
    streakOffsets = material->ComputeCB0FieldHandle("streakOffsets");
    ghostCount = material->ComputeCB0FieldHandle("ghostCount");
    ghostIntensity = material->ComputeCB0FieldHandle("ghostIntensity");
    sunGlareDir = material->ComputeCB0FieldHandle("sunGlareDir");
    sunGlareProj = material->ComputeCB0FieldHandle("sunGlareProj");
    sunGlareParams = material->ComputeCB0FieldHandle("sunGlareParams");
    historyParams = material->ComputeCB0FieldHandle("historyParams");
    sunShare = material->ComputeCB0FieldHandle("sunShare");
}

void LensFlareHandles::Populate(Material* material)
{
    if (!material) { return; }
    tileCount = material->ComputeCB0FieldHandle("tileCount");
    flareRTSize = material->ComputeCB0FieldHandle("flareRTSize");
    srcInvSize = material->ComputeCB0FieldHandle("srcInvSize");
    tileSizeTexels = material->ComputeCB0FieldHandle("tileSizeTexels");
    kernelSizePx = material->ComputeCB0FieldHandle("kernelSizePx");
    threshold = material->ComputeCB0FieldHandle("threshold");
    kernelAreaInverse = material->ComputeCB0FieldHandle("kernelAreaInverse");
    sunDirView = material->ComputeCB0FieldHandle("sunDirView");
    sunShare = material->ComputeCB0FieldHandle("sunShare");
}

UINT SceneResourceBootstrapper::GetBloomConvCBSizeBytes() const
{
    return matBloomConvCS_ ? matBloomConvCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SsrTemporalHandles::Populate(Material* material)
{
    if (!material) { return; }
    texSize = material->ComputeCB0FieldHandle("texSize");
    invTexSize = material->ComputeCB0FieldHandle("invTexSize");
    blendWeight = material->ComputeCB0FieldHandle("blendWeight");
    historyValid = material->ComputeCB0FieldHandle("historyValid");
    clampExpand = material->ComputeCB0FieldHandle("clampExpand");
    hitReprojection = material->ComputeCB0FieldHandle("hitReprojection");
    invProj = material->ComputeCB0FieldHandle("invProj");
    invView = material->ComputeCB0FieldHandle("invView");
    viewProjNoJitter = material->ComputeCB0FieldHandle("viewProjNoJitter");
    prevViewProjNoJitter = material->ComputeCB0FieldHandle("prevViewProjNoJitter");
    missDistance = material->ComputeCB0FieldHandle("missDistance");
}

UINT SceneResourceBootstrapper::GetSsrTemporalCBSizeBytes() const
{
    return matSsrTemporalCS_
        ? matSsrTemporalCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteSsrTemporalConstants(const SsrTemporalConstants& d,
                                                          uint8_t* dest) const
{
    if (!matSsrTemporalCS_ || !dest) { return; }
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.texSize, d.texSize, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.invTexSize, d.invTexSize, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.blendWeight, d.blendWeight, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.historyValid, d.historyValid, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.clampExpand, d.clampExpand, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.hitReprojection, d.hitReprojection, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.invProj, d.invProj, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.invView, d.invView, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.viewProjNoJitter, d.viewProjNoJitter, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.prevViewProjNoJitter, d.prevViewProjNoJitter, dest);
    matSsrTemporalCS_->UpdateCBField(ssrTemporalHandles_.missDistance, d.missDistance, dest);
}

void SceneResourceBootstrapper::WriteHzbConstants(const HzbPassConstants& d, uint8_t* dest) const
{
    if (!matHzbCS_ || !dest) { return; }
    matHzbCS_->UpdateCBField(hzbHandles_.dstSize, d.dstSize, dest);
    matHzbCS_->UpdateCBField(hzbHandles_.srcSize, d.srcSize, dest);
    matHzbCS_->UpdateCBField(hzbHandles_.fromDepth, d.fromDepth, dest);
    matHzbCS_->UpdateCBField(hzbHandles_.writeClosest, d.writeClosest, dest);
}

void SceneResourceBootstrapper::WriteBloomFftConstants(const BloomFftConstants& d, uint8_t* dest) const
{
    if (!matBloomFftCS_ || !dest) { return; }
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.transformSize, d.transformSize, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.isVertical, d.isVertical, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.isInverse, d.isInverse, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.mode, d.mode, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.lineCount, d.lineCount, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.loadLimit, d.loadLimit, dest);
    matBloomFftCS_->UpdateCBField(bloomFftHandles_.writeLimit, d.writeLimit, dest);
}

void SceneResourceBootstrapper::WriteBloomConvConstants(const BloomConvConstants& d, uint8_t* dest) const
{
    if (!matBloomConvCS_ || !dest) { return; }
    const auto& h = bloomConvHandles_;
    matBloomConvCS_->UpdateCBField(h.convStage, d.convStage, dest);
    matBloomConvCS_->UpdateCBField(h.exposureEnabled, d.exposureEnabled, dest);
    matBloomConvCS_->UpdateCBField(h.transformSize, d.transformSize, dest);
    matBloomConvCS_->UpdateCBField(h.imageSize, d.imageSize, dest);
    matBloomConvCS_->UpdateCBField(h.sourceSize, d.sourceSize, dest);
    matBloomConvCS_->UpdateCBField(h.preFilterMin, d.preFilterMin, dest);
    matBloomConvCS_->UpdateCBField(h.preFilterMax, d.preFilterMax, dest);
    matBloomConvCS_->UpdateCBField(h.preFilterMult, d.preFilterMult, dest);
    matBloomConvCS_->UpdateCBField(h.kernelSpanTexels, d.kernelSpanTexels, dest);
    matBloomConvCS_->UpdateCBField(h.kernelBoxTaps, d.kernelBoxTaps, dest);
    matBloomConvCS_->UpdateCBField(h.kernelBoxStep, d.kernelBoxStep, dest);
    matBloomConvCS_->UpdateCBField(h.kernelClampLevel, d.kernelClampLevel, dest);
    matBloomConvCS_->UpdateCBField(h.kernelCenterUV,
        Math::float2(d.kernelCenterUV[0], d.kernelCenterUV[1]), dest);
    matBloomConvCS_->UpdateCBField(h.resolveScale,
        Math::float3(d.resolveScale[0], d.resolveScale[1], d.resolveScale[2]), dest);
    matBloomConvCS_->UpdateCBField(h.leHighlightContrast, d.leHighlightContrast, dest);
    matBloomConvCS_->UpdateCBField(h.leShadowContrast, d.leShadowContrast, dest);
    matBloomConvCS_->UpdateCBField(h.leDetailStrength, d.leDetailStrength, dest);
    matBloomConvCS_->UpdateCBField(h.leBlurredBlend, d.leBlurredBlend, dest);
    matBloomConvCS_->UpdateCBField(h.leHighlightThreshold, d.leHighlightThreshold, dest);
    matBloomConvCS_->UpdateCBField(h.leShadowThreshold, d.leShadowThreshold, dest);
    matBloomConvCS_->UpdateCBField(h.leMinLogLum, d.leMinLogLum, dest);
    matBloomConvCS_->UpdateCBField(h.leInvLogLumRange, d.leInvLogLumRange, dest);
    matBloomConvCS_->UpdateCBField(h.leExposure, d.leExposure, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicIntensity, d.anamorphicIntensity, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicLength, d.anamorphicLength, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicSigma, d.anamorphicSigma, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicThreshold, d.anamorphicThreshold, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicChroma, d.anamorphicChroma, dest);
    matBloomConvCS_->UpdateCBField(h.anamorphicTint,
        Math::float3(d.anamorphicTint[0], d.anamorphicTint[1], d.anamorphicTint[2]), dest);
    matBloomConvCS_->UpdateCBField(h.streakWeight,
        Math::float3(d.streakWeight[0], d.streakWeight[1], d.streakWeight[2]), dest);
    matBloomConvCS_->UpdateCBField(h.streakSrcWeight,
        Math::float3(d.streakSrcWeight[0], d.streakSrcWeight[1], d.streakSrcWeight[2]), dest);
    matBloomConvCS_->UpdateCBField(h.streakOffsets, d.streakOffsets, dest);
    matBloomConvCS_->UpdateCBField(h.ghostCount, d.ghostCount, dest);
    matBloomConvCS_->UpdateCBField(h.ghostIntensity, d.ghostIntensity, dest);
    matBloomConvCS_->UpdateCBField(h.sunGlareDir, d.sunGlareDir, dest);
    matBloomConvCS_->UpdateCBField(h.sunGlareProj, d.sunGlareProj, dest);
    matBloomConvCS_->UpdateCBField(h.sunGlareParams, d.sunGlareParams, dest);
    matBloomConvCS_->UpdateCBField(h.historyParams, d.historyParams, dest);
    matBloomConvCS_->UpdateCBField(h.sunShare, d.sunShare, dest);
}

UINT SceneResourceBootstrapper::GetFogApplyCBSizeBytes() const
{
    return matFogApply_ ? matFogApply_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetLensFlareCBSizeBytes() const
{
    return matLensFlare_ ? matLensFlare_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteLensFlareConstants(const LensFlareConstants& d, uint8_t* dest) const
{
    if (!matLensFlare_ || !dest) { return; }
    const auto& h = lensFlareHandles_;
    matLensFlare_->UpdateCBField(h.tileCount, d.tileCount, dest);
    matLensFlare_->UpdateCBField(h.flareRTSize, Math::float2(d.flareRTSize[0], d.flareRTSize[1]), dest);
    matLensFlare_->UpdateCBField(h.srcInvSize, Math::float2(d.srcInvSize[0], d.srcInvSize[1]), dest);
    matLensFlare_->UpdateCBField(h.tileSizeTexels, d.tileSizeTexels, dest);
    matLensFlare_->UpdateCBField(h.kernelSizePx, d.kernelSizePx, dest);
    matLensFlare_->UpdateCBField(h.threshold, d.threshold, dest);
    matLensFlare_->UpdateCBField(h.kernelAreaInverse, d.kernelAreaInverse, dest);
    matLensFlare_->UpdateCBField(h.sunDirView, d.sunDirView, dest);
    matLensFlare_->UpdateCBField(h.sunShare, d.sunShare, dest);
}

void SceneResourceBootstrapper::WriteBloomConstants(const BloomPassConstants& d, uint8_t* dest) const
{
    if (!matBloomCS_ || !dest) { return; }
    matBloomCS_->UpdateCBField(bloomHandles_.stage, d.stage, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.exposureEnabled, d.exposureEnabled, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.dstSize, d.dstSize, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.srcSize, d.srcSize, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.threshold, d.threshold, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.softKnee, d.softKnee, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.radius, d.radius, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.fireflyClamp, d.fireflyClamp, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.levelWeight, d.levelWeight, dest);
    matBloomCS_->UpdateCBField(bloomHandles_.srcWeight, d.srcWeight, dest);
}

UINT SceneResourceBootstrapper::GetGtaoFilterCBSizeBytes() const
{
    return matGtaoFilterCS_ ? matGtaoFilterCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetGtaoTemporalCBSizeBytes() const
{
    return matGtaoTemporalCS_ ? matGtaoTemporalCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetGtaoUpsampleCBSizeBytes() const
{
    return matGtaoUpsampleCS_ ? matGtaoUpsampleCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteGtaoFilterConstants(const GtaoFilterConstants& d, uint8_t* dest) const
{
    WriteGtaoFilterCB(matGtaoFilterCS_.get(), gtaoFilterHandles_, d, dest);
}

void SceneResourceBootstrapper::WriteGtaoTemporalConstants(const GtaoFilterConstants& d, uint8_t* dest) const
{
    WriteGtaoFilterCB(matGtaoTemporalCS_.get(), gtaoTemporalHandles_, d, dest);
}

void SceneResourceBootstrapper::WriteGtaoUpsampleConstants(const GtaoFilterConstants& d, uint8_t* dest) const
{
    WriteGtaoFilterCB(matGtaoUpsampleCS_.get(), gtaoUpsampleHandles_, d, dest);
}

UINT SceneResourceBootstrapper::GetExposureBaseLumCBSizeBytes() const
{
    return matExposureBaseLumCS_ ? matExposureBaseLumCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteExposureBaseLumConstants(uint8_t* dest, uint32_t stage,
                                                              float blurRadiusTexels) const
{
    if (!matExposureBaseLumCS_ || !dest)
    {
        return;
    }
    matExposureBaseLumCS_->UpdateCBField(exposureBaseLumHandles_.baseWidth,
        ExposureMetering::kBaseLumWidth, dest);
    matExposureBaseLumCS_->UpdateCBField(exposureBaseLumHandles_.baseHeight,
        ExposureMetering::kBaseLumHeight, dest);
    matExposureBaseLumCS_->UpdateCBField(exposureBaseLumHandles_.invPreExposure,
        1.0f / std::max(render::g_preExposure, 1.0e-8f), dest);
    matExposureBaseLumCS_->UpdateCBField(exposureBaseLumHandles_.baseStage, stage, dest);
    matExposureBaseLumCS_->UpdateCBField(exposureBaseLumHandles_.blurRadius, blurRadiusTexels, dest);
}

UINT SceneResourceBootstrapper::GetExposureBilateralCBSizeBytes() const
{
    return matExposureBilateralCS_ ? matExposureBilateralCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteExposureBilateralConstants(uint8_t* dest) const
{
    if (!matExposureBilateralCS_ || !dest)
    {
        return;
    }
    const auto& h = exposureBilateralHandles_;
    // The metering range, verbatim: the tonemap receives the same two numbers, so the slice
    // lands on the bins this build wrote.
    const float range = ExposureMeteringConstants::kMaxLogLum - ExposureMeteringConstants::kMinLogLum;
    matExposureBilateralCS_->UpdateCBField(h.invPreExposure,
        1.0f / std::max(render::g_preExposure, 1.0e-8f), dest);
    matExposureBilateralCS_->UpdateCBField(h.minLogLum, ExposureMeteringConstants::kMinLogLum, dest);
    matExposureBilateralCS_->UpdateCBField(h.invLogLumRange, 1.0f / range, dest);
    matExposureBilateralCS_->UpdateCBField(h.inputWidth, ExposureMetering::kBilateralInputWidth, dest);
    matExposureBilateralCS_->UpdateCBField(h.inputHeight, ExposureMetering::kBilateralInputHeight, dest);
    matExposureBilateralCS_->UpdateCBField(h.tilesX, ExposureMetering::kBilateralTilesX, dest);
    matExposureBilateralCS_->UpdateCBField(h.tilesY, ExposureMetering::kBilateralTilesY, dest);
}

UINT SceneResourceBootstrapper::GetExposureSolveCBSizeBytes() const
{
    return matExposureSolveCS_ ? matExposureSolveCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

UINT SceneResourceBootstrapper::GetSelectionOutlineCBSizeBytes() const
{
    return matSelectionOutlineCS_ ? matSelectionOutlineCS_->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) : 0u;
}

void SceneResourceBootstrapper::WriteLightingConstants(const LightingPassConstants& data, uint8_t* dest) const
{
    if (!matLighting_ || !dest)
    {
        return;
    }

    const auto& handles = lightingHandles_;
    matLighting_->UpdateCBField(handles.sunDir, data.sunDir, dest);
    matLighting_->UpdateCBField(handles.ambient, data.ambient, dest);
    matLighting_->UpdateCBField(handles.lightRgb, data.lightRgb, dest);
    matLighting_->UpdateCBField(handles.ambientRgb, data.ambientRgb, dest);
    matLighting_->UpdateCBField(handles.skyIrradianceEnabled, data.skyIrradianceEnabled, dest);
    matLighting_->UpdateCBField(handles.skyIrradianceScale, data.skyIrradianceScale, dest);
    matLighting_->UpdateCBField(handles.gtaoEnabled, data.gtaoEnabled, dest);
    matLighting_->UpdateCBField(handles.gtaoStrength, data.gtaoStrength, dest);
    matLighting_->UpdateCBField(handles.groundAlbedoRgb, data.groundAlbedoRgb, dest);
    matLighting_->UpdateCBField(handles.foliageBackSky, data.foliageBackSky, dest);
    matLighting_->UpdateCBField(handles.foliageTransmissionUe, data.foliageTransmissionUe, dest);
    matLighting_->UpdateCBField(handles.roughDiffuse, data.roughDiffuse, dest);
    matLighting_->UpdateCBField(handles.bumpShadowing, data.bumpShadowing, dest);
    matLighting_->UpdateCBField(handles.exposure, data.exposure, dest);
    matLighting_->UpdateCBField(handles.camPos, data.camPos, dest);
    matLighting_->UpdateCBField(handles.camDir, data.camDir, dest);
    matLighting_->UpdateCBField(handles.invView, data.invView, dest);
    matLighting_->UpdateCBField(handles.invProj, data.invProj, dest);

    for (size_t i = 0; i < data.lightViewProj.size(); ++i)
    {
        matLighting_->UpdateCBField(handles.lightViewProj, data.lightViewProj[i], dest, static_cast<uint32_t>(i));
    }
    for (size_t i = 0; i < data.cascadeScaleBias.size(); ++i)
    {
        matLighting_->UpdateCBField(handles.cascadeScaleBias, data.cascadeScaleBias[i], dest, static_cast<uint32_t>(i));
    }

    matLighting_->UpdateCBField(handles.cascadeSplits, data.cascadeSplits, dest);
    matLighting_->UpdateCBField(handles.shadowAtlasSize, data.shadowAtlasSize, dest);
    matLighting_->UpdateCBField(handles.shadowBiasNDC, data.shadowBiasNDC, dest);
    matLighting_->UpdateCBField(handles.cascadeTexelWS, data.cascadeTexelWS, dest);
    matLighting_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matLighting_->UpdateCBField(handles.invScreenSize, data.invScreenSize, dest);
    matLighting_->UpdateCBField(handles.sunMetalSpec, data.sunMetalSpec, dest);
    matLighting_->UpdateCBField(handles.sunAngularSize, data.sunAngularSize, dest);
    matLighting_->UpdateCBField(handles.sunSoftRadius, data.sunSoftRadius, dest);
    matLighting_->UpdateCBField(handles.sunTerminator, data.sunTerminator, dest);
    matLighting_->UpdateCBField(handles.terminatorOffset, data.terminatorOffset, dest);
    matLighting_->UpdateCBField(handles.lightPreExposure, data.lightPreExposure, dest);
    matLighting_->UpdateCBField(handles.useVsm, data.useVsm, dest);
    matLighting_->UpdateCBField(handles.vsmDepthBias, data.vsmDepthBias, dest);
    matLighting_->UpdateCBField(handles.clipmapNormalBias, data.clipmapNormalBias, dest);
    matLighting_->UpdateCBField(handles.clipmapDepthBiasDecay, data.clipmapDepthBiasDecay, dest);
    matLighting_->UpdateCBField(handles.clipmapDepthBiasFloorNdc, data.clipmapDepthBiasFloorNdc, dest);
    matLighting_->UpdateCBField(handles.clipmapFirstLevel, data.clipmapFirstLevel, dest);
    matLighting_->UpdateCBField(handles.smrtRayCount, data.smrtRayCount, dest);
    matLighting_->UpdateCBField(handles.smrtSamplesPerRay, data.smrtSamplesPerRay, dest);
    matLighting_->UpdateCBField(handles.smrtRayLengthScale, data.smrtRayLengthScale, dest);
    matLighting_->UpdateCBField(handles.smrtExtrapolateMaxSlope, data.smrtExtrapolateMaxSlope, dest);
    matLighting_->UpdateCBField(handles.smrtSourceRadius, data.smrtSourceRadius, dest);
    matLighting_->UpdateCBField(handles.smrtTexelDitherScale, data.smrtTexelDitherScale, dest);
    matLighting_->UpdateCBField(handles.smrtClipResBias, data.smrtClipResBias, dest);
    matLighting_->UpdateCBField(handles.smrtFrameIndex, data.smrtFrameIndex, dest);
    matLighting_->UpdateCBField(handles.smrtAdaptiveRayCount, data.smrtAdaptiveRayCount, dest);
    matLighting_->UpdateCBField(handles.smrtScreenRayLength, data.smrtScreenRayLength, dest);
    matLighting_->UpdateCBField(handles.smrtScreenRaySamples, data.smrtScreenRaySamples, dest);
    matLighting_->UpdateCBField(handles.viewProj, data.viewProj, dest);
    matLighting_->UpdateCBField(handles.projMatrix, data.projMatrix, dest);
    matLighting_->UpdateCBField(handles.contactShadowLength, data.contactShadowLength, dest);
    matLighting_->UpdateCBField(handles.contactShadowIntensity, data.contactShadowIntensity, dest);
    matLighting_->UpdateCBField(handles.contactShadowSteps, data.contactShadowSteps, dest);
    matLighting_->UpdateCBField(handles.contactShadowLengthInWS, data.contactShadowLengthInWS, dest);
    matLighting_->UpdateCBField(handles.contactShadowNormalOffset, data.contactShadowNormalOffset, dest);
    matLighting_->UpdateCBField(handles.contactShadowGrazingFade, data.contactShadowGrazingFade, dest);
    matLighting_->UpdateCBField(handles.contactShadowMinDist, data.contactShadowMinDist, dest);
    matLighting_->UpdateCBField(handles.contactShadowMaxDist, data.contactShadowMaxDist, dest);
    matLighting_->UpdateCBField(handles.contactShadowFadeBand, data.contactShadowFadeBand, dest);
    matLighting_->UpdateCBField(handles.contactShadowThickness, data.contactShadowThickness, dest);
    matLighting_->UpdateCBField(handles.contactShadowFrameId, data.contactShadowFrameId, dest);
    matLighting_->UpdateCBField(handles.causticsTint, data.causticsTint, dest);
    matLighting_->UpdateCBField(handles.causticsParams0, data.causticsParams0, dest);
    matLighting_->UpdateCBField(handles.causticsParams1, data.causticsParams1, dest);
    matLighting_->UpdateCBField(handles.causticsParams2, data.causticsParams2, dest);
    matLighting_->UpdateCBField(handles.causticsAtlasLayout, data.causticsAtlasLayout, dest);
    matLighting_->UpdateCBField(handles.causticsFrameSize, data.causticsFrameSize, dest);
    matLighting_->UpdateCBField(handles.csmDebugMode, data.csmDebugMode, dest);
    matLighting_->UpdateCBField(handles.csmFilterMode, data.csmFilterMode, dest);
    matLighting_->UpdateCBField(handles.csmFilterParams, data.csmFilterParams, dest);
    matLighting_->UpdateCBField(handles.csmFadeParams, data.csmFadeParams, dest);
    matLighting_->UpdateCBField(handles.enableSkySpecular, data.enableSkySpecular, dest);
    matLighting_->UpdateCBField(handles.skySpecMipCount, data.skySpecMipCount, dest);
    matLighting_->UpdateCBField(handles.skyboxIntensity, data.skyboxIntensity, dest);
    matLighting_->UpdateCBField(handles.cloudShadowViewProj, data.cloudShadowViewProj, dest);
    matLighting_->UpdateCBField(handles.cloudShadowParams, data.cloudShadowParams, dest);
    matLighting_->UpdateCBField(handles.csmSdsmPartitions, data.csmSdsmPartitions, dest);
    matLighting_->UpdateCBField(handles.skyVisParams, data.skyVisParams, dest);
    matLighting_->UpdateCBField(handles.ddgiBase, data.ddgiBase, dest);
    matLighting_->UpdateCBField(handles.ddgiParams, data.ddgiParams, dest);
    matLighting_->UpdateCBField(handles.ddgiFarBase, data.ddgiFarBase, dest);
    matLighting_->UpdateCBField(handles.ddgiFarParams, data.ddgiFarParams, dest);
    for (size_t i = 0; i < data.clipmapViewProj.size(); ++i)
    {
        matLighting_->UpdateCBField(handles.clipmapViewProj, data.clipmapViewProj[i], dest, static_cast<uint32_t>(i));
    }
    matLighting_->UpdateCBField(handles.clipmapUvNormal, data.clipmapUvNormal, dest); // P16.16
}

void SceneResourceBootstrapper::WritePointLightConstants(const PointLightPassConstants& data, uint8_t* dest) const
{
    if (!matPointLightCS_ || !dest)
    {
        return;
    }

    const auto& handles = pointHandles_;
    matPointLightCS_->UpdateCBField(handles.invView, data.invView, dest);
    matPointLightCS_->UpdateCBField(handles.invProj, data.invProj, dest);
    matPointLightCS_->UpdateCBField(handles.camPos, data.camPos, dest);
    matPointLightCS_->UpdateCBField(handles.lightCount, data.lightCount, dest);
    matPointLightCS_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matPointLightCS_->UpdateCBField(handles.invScreenSize, data.invScreenSize, dest);
    matPointLightCS_->UpdateCBField(handles.invPointShadowSize, data.invPointShadowSize, dest);
    matPointLightCS_->UpdateCBField(handles.useVsm, data.useVsm, dest);
    matPointLightCS_->UpdateCBField(handles.vsmRefDist, data.vsmRefDist, dest);
    matPointLightCS_->UpdateCBField(handles.localLateralTexels, data.localLateralTexels, dest);
    matPointLightCS_->UpdateCBField(handles.localDepthPushTexels, data.localDepthPushTexels, dest);
    matPointLightCS_->UpdateCBField(handles.vsmTexelBias, data.vsmTexelBias, dest);
    matPointLightCS_->UpdateCBField(handles.vsmLocalMip, data.vsmLocalMip, dest);
    matPointLightCS_->UpdateCBField(handles.vsmSmrtCounts, data.vsmSmrtCounts, dest);
    matPointLightCS_->UpdateCBField(handles.vsmSmrtShape, data.vsmSmrtShape, dest);
    matPointLightCS_->UpdateCBField(handles.vsmSmrtNormalBias, data.vsmSmrtNormalBias, dest);
    matPointLightCS_->UpdateCBField(handles.viewProj, data.viewProj, dest);
    matPointLightCS_->UpdateCBField(handles.projMatrix, data.projMatrix, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowLength, data.contactShadowLength, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowIntensity, data.contactShadowIntensity, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowSteps, data.contactShadowSteps, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowLengthInWS, data.contactShadowLengthInWS, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowNormalOffset, data.contactShadowNormalOffset, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowGrazingFade, data.contactShadowGrazingFade, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowMinDist, data.contactShadowMinDist, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowMaxDist, data.contactShadowMaxDist, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowFadeBand, data.contactShadowFadeBand, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowThickness, data.contactShadowThickness, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowFrameId, data.contactShadowFrameId, dest);
    matPointLightCS_->UpdateCBField(handles.contactShadowLocalMode, data.contactShadowLocalMode, dest);
    matPointLightCS_->UpdateCBField(handles.lightPreExposure, data.lightPreExposure, dest);
}

void SceneResourceBootstrapper::WriteSpotLightConstants(const SpotLightPassConstants& data, uint8_t* dest) const
{
    if (!matSpotLightCS_ || !dest)
    {
        return;
    }

    const auto& handles = spotHandles_;
    matSpotLightCS_->UpdateCBField(handles.invView, data.invView, dest);
    matSpotLightCS_->UpdateCBField(handles.invProj, data.invProj, dest);
    matSpotLightCS_->UpdateCBField(handles.camPos, data.camPos, dest);
    matSpotLightCS_->UpdateCBField(handles.lightCount, data.lightCount, dest);
    matSpotLightCS_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matSpotLightCS_->UpdateCBField(handles.invScreenSize, data.invScreenSize, dest);
    matSpotLightCS_->UpdateCBField(handles.invShadowSize, data.invShadowSize, dest);
    matSpotLightCS_->UpdateCBField(handles.useVsm, data.useVsm, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmRefDist, data.vsmRefDist, dest);
    matSpotLightCS_->UpdateCBField(handles.localLateralTexels, data.localLateralTexels, dest);
    matSpotLightCS_->UpdateCBField(handles.localDepthPushTexels, data.localDepthPushTexels, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmTexelBias, data.vsmTexelBias, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmLocalMip, data.vsmLocalMip, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmSmrtCounts, data.vsmSmrtCounts, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmSmrtShape, data.vsmSmrtShape, dest);
    matSpotLightCS_->UpdateCBField(handles.vsmSmrtNormalBias, data.vsmSmrtNormalBias, dest);
    matSpotLightCS_->UpdateCBField(handles.viewProj, data.viewProj, dest);
    matSpotLightCS_->UpdateCBField(handles.projMatrix, data.projMatrix, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowLength, data.contactShadowLength, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowIntensity, data.contactShadowIntensity, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowSteps, data.contactShadowSteps, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowLengthInWS, data.contactShadowLengthInWS, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowNormalOffset, data.contactShadowNormalOffset, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowGrazingFade, data.contactShadowGrazingFade, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowMinDist, data.contactShadowMinDist, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowMaxDist, data.contactShadowMaxDist, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowFadeBand, data.contactShadowFadeBand, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowThickness, data.contactShadowThickness, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowFrameId, data.contactShadowFrameId, dest);
    matSpotLightCS_->UpdateCBField(handles.contactShadowLocalMode, data.contactShadowLocalMode, dest);
    matSpotLightCS_->UpdateCBField(handles.lightPreExposure, data.lightPreExposure, dest);
}

void SceneResourceBootstrapper::WriteSsrConstants(const SsrPassConstants& data, uint8_t* dest) const
{
    if (!matSSR_ || !dest)
    {
        return;
    }

    const auto& handles = ssrHandles_;
    matSSR_->UpdateCBField(handles.view, data.view, dest);
    matSSR_->UpdateCBField(handles.proj, data.proj, dest);
    matSSR_->UpdateCBField(handles.invView, data.invView, dest);
    matSSR_->UpdateCBField(handles.invProj, data.invProj, dest);
    matSSR_->UpdateCBField(handles.clipToPrevClip, data.clipToPrevClip, dest);
    matSSR_->UpdateCBField(handles.depthA, data.depthA, dest);
    matSSR_->UpdateCBField(handles.depthB, data.depthB, dest);
    matSSR_->UpdateCBField(handles.zNear, data.zNear, dest);
    matSSR_->UpdateCBField(handles.zFar, data.zFar, dest);
    matSSR_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matSSR_->UpdateCBField(handles.invScreenSize, data.invScreenSize, dest);
    matSSR_->UpdateCBField(handles.technique, data.technique, dest);
    matSSR_->UpdateCBField(handles.useHzb, data.useHzb, dest);
    matSSR_->UpdateCBField(handles.hzbMipCount, data.hzbMipCount, dest);
    matSSR_->UpdateCBField(handles.frameIndexMod8, data.frameIndexMod8, dest);
    matSSR_->UpdateCBField(handles.hzbSize, data.hzbSize, dest);
    matSSR_->UpdateCBField(handles.hzbInvSize, data.hzbInvSize, dest);
    matSSR_->UpdateCBField(handles.sceneColorHistoryValid, data.sceneColorHistoryValid, dest);
    matSSR_->UpdateCBField(handles.ueNumSteps, data.ueNumSteps, dest);
    matSSR_->UpdateCBField(handles.ueNumRays, data.ueNumRays, dest);
    matSSR_->UpdateCBField(handles.ueGlossyRays, data.ueGlossyRays, dest);
    matSSR_->UpdateCBField(handles.ueIntensity, data.ueIntensity, dest);
    matSSR_->UpdateCBField(handles.ueRoughnessMaskScale, data.ueRoughnessMaskScale, dest);
    matSSR_->UpdateCBField(handles.ueUseRoughnessTexture, data.ueUseRoughnessTexture, dest);
    matSSR_->UpdateCBField(handles.ueRoughnessOverride, data.ueRoughnessOverride, dest);
    matSSR_->UpdateCBField(handles.invPrevPreExposure, data.invPrevPreExposure, dest);
    matSSR_->UpdateCBField(handles.preExposure, data.preExposure, dest);
    matSSR_->UpdateCBField(handles.originMask, data.originMask, dest);
    matSSR_->UpdateCBField(handles.flatNormal, data.flatNormal, dest);
}

void SceneResourceBootstrapper::WriteBlurConstants(const BlurPassConstants& data, uint8_t* dest) const
{
    if (!matBlur_ || !dest)
    {
        return;
    }

    const auto& handles = blurHandles_;
    matBlur_->UpdateCBField(handles.dir, data.direction, dest);
    matBlur_->UpdateCBField(handles.radius, data.radius, dest);
    matBlur_->UpdateCBField(handles.glossyScale, data.glossyScale, dest);
}

void SceneResourceBootstrapper::WriteTonemapConstants(bool exposureEnabled,
                                                      const render::ColorPipelineSettings& color,
                                                      const render::CameraExposureSettings& camera,
                                                      const BloomApplyConstants& bloomApply,
                                                      bool bilateralBuilt,
                                                      const SunRaysConstants& sunRays,
                                                      uint8_t* dest) const
{
    if (!matTonemapCS_ || !dest)
    {
        return;
    }
    const auto& h = tonemapHandles_;
    matTonemapCS_->UpdateCBField(h.exposureEnabled,
        static_cast<uint32_t>(exposureEnabled ? 1u : 0u), dest);
    // P16.1: the factor every writer of scene colour already applied, divided back out here.
    matTonemapCS_->UpdateCBField(h.preExposure, render::g_preExposure, dest);
    matTonemapCS_->UpdateCBField(h.preExposureActive,
        static_cast<uint32_t>(render::g_preExposureEnabled ? 1u : 0u), dest);
    matTonemapCS_->UpdateCBField(h.toneCurve,
        static_cast<uint32_t>(color.toneCurve), dest);
    matTonemapCS_->UpdateCBField(h.ueColorPipeline, static_cast<uint32_t>(color.ueGamut ? 1u : 0u), dest);
    matTonemapCS_->UpdateCBField(h.expandGamut, color.expandGamut, dest);
    matTonemapCS_->UpdateCBField(h.blueCorrection, color.blueCorrection, dest);
    matTonemapCS_->UpdateCBField(h.vignetteIntensity, color.vignetteIntensity, dest);
    matTonemapCS_->UpdateCBField(h.agxSlope, color.agxSlope, dest);
    matTonemapCS_->UpdateCBField(h.agxPower, color.agxPower, dest);
    matTonemapCS_->UpdateCBField(h.agxSaturation, color.agxSaturation, dest);
    matTonemapCS_->UpdateCBField(h.gradeSaturation, color.gradeSaturation, dest);
    matTonemapCS_->UpdateCBField(h.gradeContrast, color.gradeContrast, dest);
    matTonemapCS_->UpdateCBField(h.gradeGamma, color.gradeGamma, dest);
    matTonemapCS_->UpdateCBField(h.gradeGain, color.gradeGain, dest);
    matTonemapCS_->UpdateCBField(h.gradeOffset, color.gradeOffset, dest);
    matTonemapCS_->UpdateCBField(h.filmSlope, color.filmSlope, dest);
    matTonemapCS_->UpdateCBField(h.filmToe, color.filmToe, dest);
    matTonemapCS_->UpdateCBField(h.filmShoulder, color.filmShoulder, dest);
    matTonemapCS_->UpdateCBField(h.filmBlackClip, color.filmBlackClip, dest);
    matTonemapCS_->UpdateCBField(h.filmWhiteClip, color.filmWhiteClip, dest);
    matTonemapCS_->UpdateCBField(h.localHighlightContrast, camera.localHighlightContrast, dest);
    matTonemapCS_->UpdateCBField(h.localShadowContrast, camera.localShadowContrast, dest);
    matTonemapCS_->UpdateCBField(h.localDetailStrength, camera.localDetailStrength, dest);
    matTonemapCS_->UpdateCBField(h.localHighlightThreshold, camera.localHighlightThreshold, dest);
    matTonemapCS_->UpdateCBField(h.localShadowThreshold, camera.localShadowThreshold, dest);
    // P3B bilateral base. A grid that was not built this frame must not be sliced: a blend of 1
    // is the shader's "blur only" branch and never reads the 3D texture.
    matTonemapCS_->UpdateCBField(h.localBlurredBlend,
        bilateralBuilt ? std::clamp(camera.localBlurredBlend, 0.0f, 1.0f) : 1.0f, dest);
    matTonemapCS_->UpdateCBField(h.bilateralMinLogLum, ExposureMeteringConstants::kMinLogLum, dest);
    matTonemapCS_->UpdateCBField(h.bilateralInvLogLumRange,
        1.0f / (ExposureMeteringConstants::kMaxLogLum - ExposureMeteringConstants::kMinLogLum), dest);
    // Time-of-day E2: night vision. Only with the photographic camera on -- the shader also checks --
    // since without it the frame is not in luminance.
    matTonemapCS_->UpdateCBField(h.nightVision, camera.enabled ? std::clamp(camera.nightVision, 0.0f, 1.0f) : 0.0f, dest);
    const float nightTint[4] = { std::max(camera.nightTint[0], 0.0f), std::max(camera.nightTint[1], 0.0f),
                                 std::max(camera.nightTint[2], 0.0f), std::clamp(camera.nightDesaturation, 0.0f, 1.0f) };
    matTonemapCS_->UpdateCBField(h.nightTint, nightTint, dest);
    matTonemapCS_->UpdateCBField(h.bloomSceneApply, bloomApply.sceneApply, dest);
    matTonemapCS_->UpdateCBField(h.bloomScatterApply, bloomApply.scatterApply, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysDir, sunRays.dir, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysProj, sunRays.proj, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysShape, sunRays.shape, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysLook, sunRays.look, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysExtra, sunRays.extra, dest);
    matTonemapCS_->UpdateCBField(h.sunRaysWidth, sunRays.width, dest);
}

void SceneResourceBootstrapper::WriteExposureHistogramConstants(const ExposureMeteringConstants& data,
                                                                uint8_t* dest) const
{
    if (!matExposureBuildCS_ || !dest)
    {
        return;
    }
    const auto& handles = exposureHistogramHandles_;
    const float range = ExposureMeteringConstants::kHistogramMaxLogLum - ExposureMeteringConstants::kHistogramMinLogLum;
    matExposureBuildCS_->UpdateCBField(handles.sampleGridX, ExposureMeteringConstants::kSampleGridX, dest);
    matExposureBuildCS_->UpdateCBField(handles.sampleGridY, ExposureMeteringConstants::kSampleGridY, dest);
    matExposureBuildCS_->UpdateCBField(handles.minLogLum, ExposureMeteringConstants::kHistogramMinLogLum, dest);
    matExposureBuildCS_->UpdateCBField(handles.invPreExposure,
                                       1.0f / std::max(render::g_preExposure, 1.0e-8f), dest);
    matExposureBuildCS_->UpdateCBField(handles.invLogLumRange, 1.0f / range, dest);
    matExposureBuildCS_->UpdateCBField(handles.maskStrength, data.maskStrength, dest);
    matExposureBuildCS_->UpdateCBField(handles.maskInnerRadius, data.maskInnerRadius, dest);
    matExposureBuildCS_->UpdateCBField(handles.maskOuterRadius, data.maskOuterRadius, dest);
    matExposureBuildCS_->UpdateCBField(handles.maskSkyBias, data.maskSkyBias, dest);
    matExposureBuildCS_->UpdateCBField(handles.skyVisValid, data.skyVisValid, dest);
}

void SceneResourceBootstrapper::WriteExposureSolveConstants(const ExposureMeteringConstants& data, uint8_t* dest) const
{
    if (!matExposureSolveCS_ || !dest)
    {
        return;
    }
    const auto& handles = exposureSolveHandles_;
    const float range = ExposureMeteringConstants::kHistogramMaxLogLum - ExposureMeteringConstants::kHistogramMinLogLum;
    matExposureSolveCS_->UpdateCBField(handles.minLogLum, ExposureMeteringConstants::kHistogramMinLogLum, dest);
    matExposureSolveCS_->UpdateCBField(handles.logLumRange, range, dest);
    matExposureSolveCS_->UpdateCBField(handles.lowPercentile, data.lowPercentile, dest);
    matExposureSolveCS_->UpdateCBField(handles.highPercentile, data.highPercentile, dest);
    matExposureSolveCS_->UpdateCBField(handles.compensationEv, data.compensationEv, dest);
    matExposureSolveCS_->UpdateCBField(handles.manualCompensationEv, data.manualCompensationEv, dest);
    matExposureSolveCS_->UpdateCBField(handles.minEv100, data.minEv100, dest);
    matExposureSolveCS_->UpdateCBField(handles.maxEv100, data.maxEv100, dest);
    matExposureSolveCS_->UpdateCBField(handles.deltaTime, data.deltaTime, dest);
    matExposureSolveCS_->UpdateCBField(handles.speedUp, data.speedUp, dest);
    matExposureSolveCS_->UpdateCBField(handles.speedDown, data.speedDown, dest);
    matExposureSolveCS_->UpdateCBField(handles.manualEv100, data.manualEv100, dest);
    matExposureSolveCS_->UpdateCBField(handles.autoExposure, data.autoExposure, dest);
    matExposureSolveCS_->UpdateCBField(handles.resetHistory, data.resetHistory, dest);
    matExposureSolveCS_->UpdateCBField(handles.startDistance, data.startDistance, dest);
    matExposureSolveCS_->UpdateCBField(handles.exponentialUpM, data.exponentialUpM, dest);
    matExposureSolveCS_->UpdateCBField(handles.exponentialDownM, data.exponentialDownM, dest);
    matExposureSolveCS_->UpdateCBField(handles.blackBucketInfluence, data.blackBucketInfluence, dest);
    matExposureSolveCS_->UpdateCBField(handles.curvePoints, data.curvePoints, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveEvA, data.curveEvA, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveEvB, data.curveEvB, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveEvC, data.curveEvC, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveCompA, data.curveCompA, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveCompB, data.curveCompB, dest);
    matExposureSolveCS_->UpdateCBField(handles.curveCompC, data.curveCompC, dest);
    matExposureSolveCS_->UpdateCBField(handles.nightSteady, data.nightSteady, dest);
    matExposureSolveCS_->UpdateCBField(handles.nightOpenSky, data.nightOpenSky, dest);
}

void SceneResourceBootstrapper::WriteComposeConstants(const ComposePassConstants& data, uint8_t* dest) const
{
    if (!matComposeCS_ || !dest)
    {
        return;
    }

    const auto& handles = composeHandles_;
    matComposeCS_->UpdateCBField(handles.invView, data.invView, dest);
    matComposeCS_->UpdateCBField(handles.invProj, data.invProj, dest);
    matComposeCS_->UpdateCBField(handles.skyboxIntensity, data.skyboxIntensity, dest);
    matComposeCS_->UpdateCBField(handles.camPos, data.camPos, dest);
    matComposeCS_->UpdateCBField(handles.enableSkySpecular, data.enableSkySpecular, dest);
    matComposeCS_->UpdateCBField(handles.skySpecMipCount, data.skySpecMipCount, dest);
    matComposeCS_->UpdateCBField(handles.gtaoEnabled, data.gtaoEnabled, dest);
    matComposeCS_->UpdateCBField(handles.gtaoStrength, data.gtaoStrength, dest);
    matComposeCS_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matComposeCS_->UpdateCBField(handles.invScreenSize, data.invScreenSize, dest);
    matComposeCS_->UpdateCBField(handles.shoreWetnessWindow, data.shoreWetnessWindow, dest);
    matComposeCS_->UpdateCBField(
        handles.shoreWetnessAppearance, data.shoreWetnessAppearance, dest);
    matComposeCS_->UpdateCBField(
        handles.shoreWetnessFallback, data.shoreWetnessFallback, dest);
    matComposeCS_->UpdateCBField(
        handles.shoreWetnessBreakup, data.shoreWetnessBreakup, dest);
    matComposeCS_->UpdateCBField(handles.fogParams0, data.fogParams0, dest);
    matComposeCS_->UpdateCBField(handles.fogParams1, data.fogParams1, dest);
    matComposeCS_->UpdateCBField(handles.fogParams2, data.fogParams2, dest);
    matComposeCS_->UpdateCBField(handles.fogSunDir, data.fogSunDir, dest);
    matComposeCS_->UpdateCBField(handles.fogSunColor, data.fogSunColor, dest);
    matComposeCS_->UpdateCBField(handles.fogInscatter, data.fogInscatter, dest);
    matComposeCS_->UpdateCBField(handles.fogSunDirectional, data.fogSunDirectional, dest);
    matComposeCS_->UpdateCBField(handles.fogDebugView, data.fogDebugView, dest);
    matComposeCS_->UpdateCBField(handles.fogVolumeParams, data.fogVolumeParams, dest);
    matComposeCS_->UpdateCBField(handles.fogVolumeZParams, data.fogVolumeZParams, dest);
    matComposeCS_->UpdateCBField(handles.skyViewPlanet, data.skyViewPlanet, dest);
    matComposeCS_->UpdateCBField(handles.preExposure, data.preExposure, dest);
    matComposeCS_->UpdateCBField(handles.aerialParams, data.aerialParams, dest);
    matComposeCS_->UpdateCBField(handles.aerialViewProj, data.aerialViewProj, dest);
    matComposeCS_->UpdateCBField(handles.cloudParams, data.cloudParams, dest);
    matComposeCS_->UpdateCBField(handles.cloudJitter, data.cloudJitter, dest);
    matComposeCS_->UpdateCBField(handles.sunDiscDir, data.sunDiscDir, dest);
    matComposeCS_->UpdateCBField(handles.sunDiscLuminance, data.sunDiscLuminance, dest);
    matComposeCS_->UpdateCBField(handles.skyVisParams, data.skyVisParams, dest);
}

void SceneResourceBootstrapper::WriteFxaaConstants(const FxaaPassConstants& data, uint8_t* dest) const
{
    if (!matFxaaCS_ || !dest)
    {
        return;
    }

    const auto& handles = fxaaHandles_;
    matFxaaCS_->UpdateCBField(handles.invResolution, data.invResolution, dest);
    matFxaaCS_->UpdateCBField(handles.subpix, data.subpix, dest);
    matFxaaCS_->UpdateCBField(handles.edgeThreshold, data.edgeThreshold, dest);
    matFxaaCS_->UpdateCBField(handles.edgeThresholdMin, data.edgeThresholdMin, dest);
}

void SceneResourceBootstrapper::WriteSelectionOutlineConstants(const SelectionOutlinePassConstants& data, uint8_t* dest) const
{
    if (!matSelectionOutlineCS_ || !dest)
    {
        return;
    }

    const auto& handles = selectionOutlineHandles_;
    matSelectionOutlineCS_->UpdateCBField(handles.screenSize, data.screenSize, dest);
    matSelectionOutlineCS_->UpdateCBField(handles.selectedBit, data.selectedBit, dest);
    matSelectionOutlineCS_->UpdateCBField(handles.outlineRadius, data.outlineRadius, dest);
    matSelectionOutlineCS_->UpdateCBField(handles.outlineColor, data.outlineColor, dest);
}
