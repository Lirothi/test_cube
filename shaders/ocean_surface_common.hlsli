// THE OCEAN SURFACES' COMMON GROUND -- every function the surf-sim surface
// (ocean_surface_surf_sim.hlsli) and the run-up surface (ocean_surface_runup.hlsli) had
// textually identical, pulled out on 2026-09-12 (owner: "общие функции в общий инклуд"). Each
// surface includes this after its cbuffer, textures, samplers and structs, so the functions read
// the same names either way; the acceptance test of the move was byte-identical DXIL for all four
// permutations (VS/PS x surf-sim/run-up). A function that DIFFERS between the surfaces stays in its
// file; do not "fix" one copy here without checking that both surfaces want the change.
//
// The cloud shadow on the water (plan C3) lives here too: the map, and the read every sun term is
// scaled by (see CloudSunVisibility).
#ifndef OCEAN_SURFACE_COMMON_HLSLI
#define OCEAN_SURFACE_COMMON_HLSLI
#include "cloud_shadow_common.hlsli" // plan C3: the cloud shadow map's read, shared with the lighting and the fog

Texture2D<float4> CloudShadowMap : TC_REGISTER(t, OCEAN_T_CLOUD_SHADOW); // plan C3: the cloud shadow map (a dummy when no clouds; cloudShadowParams.x gates the read)

// Plan C3 on the water: the sun's visibility through the cloud column above this point, the SAME
// map and helper the deferred lighting and the fog multiply into the sun. The water had no sun
// shadow at all (shadowAttenuation was a constant 1), so under a closed deck the sea kept sparkling
// while the sand beside it went dark (owner, 2026-09-12). It fills the light's shadowAttenuation
// slot: the specular and the foam already multiply by it, and the body terms (GetOceanColor) light
// with the sun through the cloud PLUS the sky irradiance -- a first version scaled the sun colour
// itself, and the water, which had no sky term of its own, went black beside sand that keeps its
// sky irradiance ("дико тёмные").
float CloudSunVisibility(float3 worldPos)
{
    // x is also the share by the light's height (VolumetricCloud::ShadowSurfaceStrength): at grazing light
    // the map flickers, and the moon's or sun's glitter path under it blinked at dusk and dawn.
    if (cloudShadowParams.x == 0.0f) { return 1.0f; }
    return lerp(1.0f, CloudShadowTransmittance(worldPos, cloudShadowViewProj, cloudShadowParams.y, CloudShadowMap, LinearClampSampler),
                saturate(cloudShadowParams.x));
}

// The sun's shadow from GEOMETRY on the water (2026-11-02, owner: "make the ocean receive shadows"): the frame's
// clipmap (VSM) / cascades (Legacy) / partitions (SDSM), read exactly as glass reads them -- forward_sun_shadow.hlsli
// and the transparent pass's GlassView CB at b1, declared as a struct because OceanCB already names view, proj,
// sunDirAmbient and the fog block. The bindings are the transports glass uses (GlassPassSrvs).
#include "vsm_sample.hlsli"
#include "csm_sample.hlsli"
#define GLASS_VIEW_CB_STRUCT 1
#include "glass_view_cb.hlsli"
#include "forward_sun_shadow.hlsli"
Texture2D ShadowAtlas : TC_REGISTER(t, OCEAN_T_SHADOW_ATLAS);                          // the sun's cascade / SDSM atlas
StructuredBuffer<uint> VsmPageTable : TC_REGISTER(t, OCEAN_T_VSM_PAGE_TABLE);
Texture2D VsmPool : TC_REGISTER(t, OCEAN_T_VSM_POOL);
StructuredBuffer<SdsmPartition> SdsmPartitions : TC_REGISTER(t, OCEAN_T_SDSM_PARTITIONS); // the inert dummy outside SDSM (csmSdsmParams.x gates)
SamplerComparisonState ShadowCompareSampler : TC_REGISTER(s, OCEAN_S_SHADOW_COMPARE);

// sunShapeParams.z: 0 = no geometry shadow (`ocean.sunShadow:0`, the A/B); w: the VSM clipmap's SMRT rays
// (`ocean.sunShadowRays`, at most the frame's; 0 = its single tap). Legacy and SDSM read their cascades either way.
// The biases take the FLAT surface, not the shading normal: the water is no caster, so they only keep the sea floor at
// the waterline from shadowing it, and a ripple's normal would tilt the receiver plane a texel never sees.
float OceanSunShadow(float3 worldPos)
{
    [branch] if (sunShapeParams.z < 0.5f) { return 1.0f; }
    const float3 Ng = float3(0.0f, 1.0f, 0.0f);
    const float NdotL = saturate(-normalize(sunDirAmbient.xyz).y);
    return ForwardSunShadow(worldPos, Ng, NdotL, (uint)sunShapeParams.w,
                            ShadowAtlas, VsmPageTable, VsmPool, SdsmPartitions, ShadowCompareSampler, LinearClampSampler);
}

// THE WATER'S G-BUFFER LAYER (docs/ocean_gbuffer_ssr_unification_plan.md S1/S4, UE SingleLayerWater):
// what the forward draw leaves behind for Main_WaterReflection -- its screen-space trace reads the
// normal and roughness, its composite (water_composite_cs.hlsl) the weight and the sky.
//   GB0.a  = PackRM(the roughness the reflection is filtered with, metal 0) -- the PSO masks GB0.rgb,
//            so the opaque albedo under the water survives;
//   GB1    = the normal the reflection is taken about (OceanReflectionNormal: the shading normal
//            pulled toward +Y by the reflection normal strength) -- the sky sample and the screen-space
//            trace use the same one;
//   GB2    = weight * sky * preExposure: the sky half of the reflection exactly as this shader added
//            it (`reflected` is the environment cube alone since S4), so the composite can swap it for
//            the screen-space hit; GB2 is dead after compose, which is why the slot is free;
//   GBAux  = (AO 1, indirect specular 1, kShadingModelWater, REFLECTION WEIGHT).
// The weight is everything that multiplies `reflected` on its way into the scene colour except the
// frame's pre-exposure: the Fresnel lerp, then every later lerp toward something else (foam, the
// horizon fade, the refraction soft edge, debug overlays). Each of those is linear in the colour, so
// final = rest + reflected * weight * skyParams.z EXACTLY.
struct OceanGBuffer
{
    float3 reflectionNormal;
    float  reflectionRoughness;
    float  reflectionWeight;
    float3 reflectionSky;
};

float4 OceanGBuffer0(const OceanGBuffer g)
{
    return float4(0.0f, 0.0f, 0.0f, PackRM(g.reflectionRoughness, 0.0f));
}

float4 OceanGBuffer1(const OceanGBuffer g)
{
    return float4(NrmTo01(normalize(g.reflectionNormal)), 0.0f);
}

float4 OceanGBuffer2(const OceanGBuffer g, float preExposure)
{
    return float4(max(g.reflectionSky, 0.0f.xxx) * saturate(g.reflectionWeight) * preExposure, 0.0f);
}

float4 OceanGBufferAux(const OceanGBuffer g)
{
    return float4(1.0f, 1.0f, EncodeShadingModel(kShadingModelWater), saturate(g.reflectionWeight));
}

Gradient CreateGradient(float4 src[kGradientMaxKeys], float2 params)
{
    Gradient g;
    [unroll]
    for (uint i = 0u; i < kGradientMaxKeys; ++i)
    {
        g.colors[i] = src[i];
    }
    g.colorsCount = (int)params.x;
    g.type = params.y > 0.5f;
    return g;
}

float3 SampleGradient(Gradient grad, float t)
{
    float3 color = grad.colors[0].rgb;
    [unroll]
    for (uint i = 1u; i < kGradientMaxKeys; ++i)
    {
        float prevPos = grad.colors[i - 1u].w;
        float nextPos = grad.colors[i].w;
        float denom = max(nextPos - prevPos, 1e-4f);
        float colorPos = saturate((t - prevPos) / denom);
        float active = step((float)i, (float)(grad.colorsCount - 1));
        colorPos *= active;
        float typeMask = grad.type ? 1.0f : 0.0f;
        float blendType = lerp(colorPos, step(0.01f, colorPos), typeMask);
        color = lerp(color, grad.colors[i].rgb, blendType);
    }
    return color;
}

float2 ComputeScreenUV(float4 clipPosition)
{
    float2 ndc = clipPosition.xy / max(clipPosition.w, 1e-5f);
    return ndc * float2(0.5f, -0.5f) + float2(0.5f, 0.5f);
}

float2 ScreenUVToNDC(float2 uv)
{
    float2 ndc;
    ndc.x = uv.x * 2.0f - 1.0f;
    ndc.y = 1.0f - uv.y * 2.0f;
    return ndc;
}

float3 ViewSpacePosition(float depthSample, float2 uv)
{
    float2 ndc = ScreenUVToNDC(uv);
    float4 clipPos = float4(ndc, depthSample, 1.0f);
    float4 viewPos = mul(clipPos, invProj);
    return viewPos.xyz / max(viewPos.w, 1e-6f);
}

float DepthToViewZ_Fast(float d)
{
    return depthParams.y / (d - depthParams.x);
}

float3 PositionWsFromDepth(float depthSample, float2 uv)
{
    float3 viewPos = ViewSpacePosition(depthSample, uv);
    float4 worldPos = mul(float4(viewPos, 1.0f), invView);
    float invW = rcp(max(worldPos.w, 1e-6f));
    return worldPos.xyz * invW;
}

float2 ShoreDepthUV(float2 baseXZ)
{
    float2 offsetXZ = baseXZ - shoreViewParams.xy;
    float invExtent = shoreViewParams.w;
    return float2(offsetXZ.x * invExtent + 0.5f, 0.5f - offsetXZ.y * invExtent);
}

// surf sim injection (debug): the modern surface's SDF UV mapping, duplicated for the debug view.
float2 ShoreSdfUV(float2 baseXZ)
{
    float2 offsetXZ = baseXZ - shoreSdfParams.xy;
    float invExtent = shoreSdfParams.z;
    return float2(offsetXZ.x * invExtent + 0.5f, 0.5f - offsetXZ.y * invExtent);
}

float ShoreViewDepth(float depthSample)
{
    return lerp(shoreDepthParams.x, shoreDepthParams.y, depthSample);
}

float ModifiedManhattanDistance(float3 a, float3 b)
{
    float3 v = a - b;
    return max(abs(v.x + v.z) + abs(v.x - v.z), abs(v.y)) * 0.5f;
}

float EaseInOutClamped(float x)
{
    x = saturate(x);
    return 3.0f * x * x - 2.0f * x * x * x;
}

float4 LodWeights(float viewDist, float lodScale)
{
    float4 length = max(cascadeLengthScales, float4(1e-3f, 1e-3f, 1e-3f, 1e-3f));
    float4 fade = max(length * lodScale, float4(1e-3f, 1e-3f, 1e-3f, 1e-3f));
    float4 x = (viewDist - fade) / fade;
    return float4(1.0f, 1.0f, 1.0f, 1.0f) - float4(
        EaseInOutClamped(x.x),
        EaseInOutClamped(x.y),
        EaseInOutClamped(x.z),
        EaseInOutClamped(x.w));
}

float3 ClipMapVertexInternal(float3 positionOS,
    float2 uv,
    float clipScale,
    float levelHalfSize,
    float3 viewerPosition)
{
    float3 morphOffset = float3(uv.x, 0.0f, uv.y);
    positionOS *= clipScale;
    float meshScale = positionOS.y;
    float step = max(meshScale * 4.0f, 1e-3f);

    float snappedX = floor(viewerPosition.x / step) * step;
    float snappedZ = floor(viewerPosition.z / step) * step;
    float3 worldPos = float3(snappedX + positionOS.x, 0.0f, snappedZ + positionOS.z);

    float morphStart = ((levelHalfSize + 1.0f) * 0.5f + 8.0f) * meshScale;
    float morphEnd = (levelHalfSize - 2.0f) * meshScale;

    float denom = max(1e-3f, morphEnd - morphStart);
    float t = saturate((ModifiedManhattanDistance(worldPos, viewerPosition) - morphStart) / denom);
    worldPos += morphOffset * meshScale * t;
    return worldPos;
}

float3 ClipMapVertex(float3 positionOS, float2 uv)
{
    return ClipMapVertexInternal(positionOS, uv, clipMapParams.x, clipMapParams.y, clipMapViewer.xyz);
}

float3 ClipMapVertexPrev(float3 positionOS, float2 uv)
{
    return ClipMapVertexInternal(positionOS, uv, prevClipMapParams.x, prevClipMapParams.y, prevClipMapViewer.xyz);
}

float2 ApplyClipMapWarp(float2 worldUV, float viewDistXzSquared, float warpDistance)
{
    float warpScale = min(1.0f, viewDistXzSquared / max(warpDistance * warpDistance * 100.0f, 1.0f));
    float2 warpOffset = sin(worldUV.yx / max(warpDistance, 1e-3f)) * warpDistance * 0.4f * windParams0.w;
    return worldUV + warpOffset * warpScale;
}

float3 SampleDisplacementCascadeTexture(Texture2DArray<float4> tex, float2 worldXZ, uint cascade)
{
    float lengthScale = max(cascadeLengthScales[cascade], 1e-3f);
    float3 uvw = float3(worldXZ / lengthScale, cascade * 2.0f);
    float4 sample = tex.SampleLevel(LinearWrapSampler, uvw, 0);
    return sample.xyz;
}

static const float kLodThreshold = 0.05f;

float3 SampleDisplacementTexture(Texture2DArray<float4> tex, float2 worldXZ, float4 weights, uint cascadesCount)
{
    float3 displacement = float3(0.0f, 0.0f, 0.0f);
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
    {
        if (cascade >= cascadesCount)
        {
            break;
        }
        float w = weights[cascade];
        if (cascade == 0 || w > kLodThreshold)
        {
            displacement += w * SampleDisplacementCascadeTexture(tex, worldXZ, cascade);
        }
    }
    return displacement;
}

float3 SampleCurrentDisplacement(float2 worldXZ, float4 weights, uint cascadesCount)
{
    return SampleDisplacementTexture(DisplacementDerivatives, worldXZ, weights, cascadesCount);
}

float3 SamplePreviousDisplacement(float2 worldXZ, float4 weights, uint cascadesCount)
{
    return SampleDisplacementTexture(PrevDisplacementDerivatives, worldXZ, weights, cascadesCount);
}

float4 CombineDerivatives(DerivativesSet derivatives, float4 weights)
{
    float4 combined = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
    {
        combined += derivatives.cascades[cascade] * weights[cascade];
    }
    return combined;
}

// The shading normal's slopes over the ones the simulation makes (absorptionGradientParams.z: the level's
// normalScale, `ocean.normalScale`). 1 = the cascades' own slopes, the default. It was a constant 1.5 here. The
// cascades' mean square slope at wind_test's wind (4.5 m/s) is 0.076, Cox and Munk's sea has 0.026 there, and 1.5
// made the shading's 0.171 -- 6.6 times a real sea's. Such faces turn to the eye and mirror the dark upper sky at
// 4-13 % where a real sea's mirror the bright low sky at 20-45 %, and the sun's glitter covers the whole sea instead
// of a path: the water between the sparkles reads dark (owner, 2026-12-10, of a 15:00 view toward the sun: "isn't
// the ocean a little dark?"; docs/agents/lighting.md "Is the Sea Too Dark").
float OceanNormalScale()
{
    return max(absorptionGradientParams.z, 1.0e-3f);
}

float3 NormalFromCombinedDerivatives(float4 derivatives)
{
    float denomX = max(1e-3f, 1.0f + derivatives.z);
    float denomZ = max(1e-3f, 1.0f + derivatives.w);
    float2 slope = float2(derivatives.x / denomX, derivatives.y / denomZ) * OceanNormalScale();
    return normalize(float3(-slope.x, 1.0f, -slope.y));
}

float3 NormalFromDerivatives(DerivativesSet derivatives, float4 normalWeights)
{
    float4 combined = CombineDerivatives(derivatives, normalWeights);
    return NormalFromCombinedDerivatives(combined);
}

// A shading normal that faces away from the eye is mirrored back to it about the view direction (Ocean-URP's
// Ocean.shader: `if (backface) li.normal = reflect(li.normal, li.viewDir)`; the port had left it out). The normal map
// is finer than the mesh and the level's normalScale may steepen it, so at a grazing view the far faces of a visible
// point's ripples
// turn away from the eye. Unmirrored, the mean Fresnel raised 1 - N.V above 1 -- such a face reflected more than the
// water at the horizon does -- and its reflected ray went down into the water.
float3 OceanFaceViewer(float3 normal, float3 viewDir)
{
    const float nv = dot(normal, viewDir);
    return nv < 0.0f ? normal - 2.0f * nv * viewDir : normal;
}

// EXPERIMENT (2026-10-12): weights that keep the first `count` cascades (the largest waves) and drop
// the rest, for the reflection normal (SceneRenderSettings::waterReflectionNormalCascades,
// normalSamplingParams.z).
float4 ReflectionCascadeMask(float count)
{
    return float4(count > 0.5f ? 1.0f : 0.0f, count > 1.5f ? 1.0f : 0.0f,
                  count > 2.5f ? 1.0f : 0.0f, count > 3.5f ? 1.0f : 0.0f);
}

float4 SampleFoamCascade(float2 worldXZ, uint cascade)
{
    float lengthScale = max(cascadeLengthScales[cascade], 1e-3f);
    float3 uvw = float3(worldXZ / lengthScale, cascade);
    return FoamTurbulence.Sample(LinearWrapSampler, uvw);
}

FoamTurbulenceSet SampleFoamTurbulence(float2 worldXZ, float4 weights, uint cascadesCount)
{
    FoamTurbulenceSet set;
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
    {
        set.cascades[cascade] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (cascade >= cascadesCount)
        {
            continue;
        }

        float w = weights[cascade];
        if (cascade == 0 || w > kLodThreshold)
        {
            float lengthScale = max(cascadeLengthScales[cascade], 1e-3f);
            float3 uvw = float3(worldXZ / lengthScale, cascade);
            set.cascades[cascade] = FoamTurbulence.Sample(LinearWrapSampler, uvw) * w;
        }
    }
    return set;
}

float4 ActiveCascadesMask(uint cascadesCount)
{
    return float4(
        cascadesCount > 0 ? 1.0f : 0.0f,
        cascadesCount > 1 ? 1.0f : 0.0f,
        cascadesCount > 2 ? 1.0f : 0.0f,
        cascadesCount > 3 ? 1.0f : 0.0f);
}

float4 MixTurbulence(FoamTurbulenceSet turbulence, float4 foamWeights, float4 mixWeights)
{
    float4 accum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
    {
        accum += turbulence.cascades[cascade] * foamWeights[cascade];
    }
    float totalWeight = dot(foamWeights * mixWeights, float4(1.0f, 1.0f, 1.0f, 1.0f));
    return accum / max(totalWeight, 1e-3f);
}

float2 RotateUV(float2 uv, float2 center, float2 rotation, float sign)
{
    uv -= center;
    float s = rotation.y;
    float c = rotation.x;
    float2x2 rMatrix = float2x2(c, -sign * s, sign * s, c);
    rMatrix *= 0.5f;
    rMatrix += 0.5f;
    rMatrix = rMatrix * 2.0f - 1.0f;
    uv = mul(uv, rMatrix);
    uv += center;
    return uv;
}

float FoamTrailSample(float2 worldUV, float2 direction, float2 scale)
{
    float2 rotated = RotateUV(worldUV, float2(0.0f, 0.0f), direction, 1.0f);
    float2 safeScale = max(scale, float2(1e-3f, 1e-3f));
    return FoamTrailTex.SampleLevel(LinearWrapSampler, rotated / safeScale, 0).r;
}

float DeepFoam(float2 worldUV, float3 viewDir, float3 normal, float time)
{
    float denom = max(dot(normal, viewDir), 1e-3f);
    float2 parallaxDir = (viewDir.xz / denom + 0.5f * normal.xz);
    float2 uv = worldUV - parallaxDir * foamParams2.z - windParams1.xy * time;
    return FoamUnderwaterTex.SampleLevel(LinearWrapSampler, uv * 0.2f, 0).r;
}

float2 Coverage(FoamTurbulenceSet turbulence, float4 mixWeights, float2 worldUV, float deepFoam, float bias)
{
    float4 mixed = MixTurbulence(turbulence, foamCascadeWeights, mixWeights);
    float foamValueCurrent = lerp(mixed.y, mixed.x, foamParams0.z);
    float foamValuePersistent = 0.5f * (mixed.z + mixed.w);
    foamValueCurrent = lerp(foamValueCurrent, foamValuePersistent, foamParams0.w);
    foamValueCurrent -= 1.0f;
    foamValuePersistent -= 1.0f;

    float trail0 = FoamTrailSample(worldUV, foamTrailParams1.xy, foamTrailParams0.xy);
    float trailTexture = trail0;
    if (foamParams2.x > 0.0f)
    {
        float trail1 = FoamTrailSample(worldUV, foamTrailParams1.zw, foamTrailParams0.zw);
        trailTexture = lerp(trail0, trail1, saturate(foamParams2.x));
    }
    
    foamValuePersistent += saturate(foamValuePersistent + 1.0f) * trailTexture * foamParams1.y;
    float foamValue = max(foamValuePersistent + foamParams1.x * (1.0f - bias),
        foamValueCurrent + foamParams0.x * (1.0f - bias));

    float surfaceFoam = saturate(foamValue * foamParams0.y);
    float shallowUnderwaterFoam = saturate((foamValue + 0.1f * foamParams1.z) * foamParams0.y);
    float deepUnderwaterFoam = deepFoam * saturate((foamValue + foamParams1.z * 0.25f) * foamParams0.y * 0.8f);
    return float2(surfaceFoam, max(shallowUnderwaterFoam, deepUnderwaterFoam));
}

float Pow5(float x)
{
    float x2 = x * x;
    return x2 * x2 * x;
}

float SchlickFresnel(float cosTheta)
{
    const float baseReflectivity = 0.02f;
    float clamped = saturate(cosTheta);
    return baseReflectivity + (1.0f - baseReflectivity) * Pow5(1.0f - clamped);
}

float2 SlopeVarianceSquared(float windSpeed, float viewDist, float alignment, float scale)
{
    float upwind = 0.01f * sqrt(max(windSpeed, 0.0f)) * viewDist / max(viewDist + scale, 1e-3f);
    return float2(upwind, upwind * (1.0f - 0.3f * alignment));
}

float3 TransformToWind(float3 v)
{
    return mul(worldToWind, float4(v, 0.0f)).xyz;
}

float SampleDistantRoughness(float2 worldUV, float viewDist)
{
    float2 uv = worldUV * 0.001f * 0.01f;
    float roughness = DistantRoughnessMap.SampleLevel(LinearWrapSampler, uv, 0).r;
    float patchLength = max(simulationParams.x, 1.0f);
    roughness *= saturate((viewDist / patchLength) * 0.05f);
    return roughness;
}

// How much of a light gets INTO the water body. The body is lit through the mean (horizontal) surface: the irradiance
// there is the light's times sin(elevation), and of that the surface reflects F(90 deg - elevation) (Schlick, water) --
// so a sun 2 degrees up puts ~1 % of its noon light into the sea, one 30 degrees up half of it. The body terms used the
// sun colour at FULL strength whatever its height, and at sunset the whole sea lit up green ("солнце на угле 2 градуса
// дико зеленит воду"); UE's water has no such glow.
// The body's colours are the water's diffuse reflectance -- pi x the remote-sensing reflectance of its water type
// (tools/water_color.py) -- so the light they multiply is the irradiance that entered, over pi.
// Until 2026-12-09 the ramp was normalised to 1 at 12 degrees and capped there (the levels kept the look they were
// tuned with): the deep-scatter line, which has no cosine of its own, took the sun whole at every height above it --
// twice the light at 30 degrees, seven times at 12 -- and the lamps' body the same.
// SurfaceEntry: the share the surface lets through, 1 - F. BodyEntry: that with the cosine, for a line without its own
// (the deep scatter); the diffuse line carries N.L and takes SurfaceEntry.
// The sun's two take the preset's lowSunBodyLight (cloudShadowParams.w) as their floor, what the body keeps with the
// sun on the horizon: the pure fade left the sunset sea too dark for the owner ("черезчур погасил"). Only the light
// INTO the water: the glints and the reflected sun are the surface's and keep the full sun. A lamp has no floor
// (ocean_lamps.hlsli, L7), at the sine of its elevation over the point.
float SurfaceEntry(float sinElevation)
{
    return 1.0f - pow(1.0f - sinElevation, 5.0f);
}

float BodyEntry(float sinElevation)
{
    return sinElevation * SurfaceEntry(sinElevation);
}

float SunBodyEntry(float3 lightDirection)
{
    return lerp(saturate(cloudShadowParams.w), 1.0f, BodyEntry(saturate(-lightDirection.y)));
}

float SunSurfaceEntry(float3 lightDirection)
{
    return lerp(saturate(cloudShadowParams.w), 1.0f, SurfaceEntry(saturate(-lightDirection.y)));
}

// LIGHT THROUGH A CREST (2026-12-09, owner: "at a low sun, isn't there too much see-through? how right is it by the
// physics?" -- then "fix all of it, and do it for the point and spot lights too").
//
// What it stands for: water scatters almost only FORWARD, so a wave glows where the eye looks toward a light through
// the thin water of its crest, on the face turned away from that light -- and nowhere else. Looking down-sun there is
// only the body's own colour, which the deep-scatter and diffuse lines carry.
//
// What it was: sssColor x saturate(sun lobe + "sky" lobe) x (sun + sky), faded by 6 m / (6 m + distance). The "sky"
// lobe took the SUN too and knew no azimuth: measured on wind_test at a sun 8 degrees up it was a third of the water's
// luminance looking AWAY from the sun (59 % on single faces), two thirds of the whole term looking toward it, and the
// sea was emerald all round -- turquoise by day. Its height factor was 0.5 at the mean level (the whole surface, not
// the crests), its colour the same saturated green through a 20 cm lip as through metres, and its fade a pool that
// followed the camera.
//
// Now, one lobe per light (the sun or the moon; every lamp of the pixel's cell, ocean_lamps.hlsli):
//   shape = sunScatterStrength x facing the eye x crest (the cube of the point's height between a trough, 0, and a
//           crest, 1, of the live sea's reference height; heightFogParams.x, the level's sssHeightBias, shifts it)
//   lobe  = (toward the light . the view ray)^(1 / spread) x (0.5 - 0.5 L.N)^3 -- forward, on the face turned away
//   light = shape x lobe x the light's colour (the sun's under the body's shadow) x tint
//   tint  = sssColor^(1.75 .. 1/4), trough to crest: sssColor is the light that crossed a wave at the mean level, a
//           crest's tip a quarter of that path (Beer-Lambert: a thinner lip absorbs less, so it is paler, not greener).
// At 0.35 the best face of the highest crest returns 0.05-0.1 of a white surface's light -- about what single
// scattering gives over 0.3 m of coastal water (an estimate: b ~0.3 1/m, the phase function ~0.5 1/sr at 15 degrees);
// the level's 1.5 is what the faces of a real sea need for it to show (docs/agents/lighting.md, measured).
// No distance fade: the Fresnel weight takes the far water to its reflection by itself. The sun's lobe takes the sun
// at full strength, not SunBodyEntry's: that is the entry through the mean, horizontal surface -- right for the body,
// while a crest is lit through its back face, which a low sun meets nearly head-on.
// No sky lobe (skyScatterStrength is gone): from above the water a forward lobe reaches only the sky at the horizon
// behind the wave, 1 / (n + 1) of the lobe -- at the old knob's 0.35 under 1 % of the sky's fill, below what a frame
// shows. The sky lights the body through the deep-scatter and diffuse lines.
// The shape is the industry's crest term: Atlas' (GDC 2019, "Wakes, Explosions and Lighting", slide 52)
//   k1 H <L.-V>^4 (0.5 - 0.5 L.N)^3 Css Lsun / (1 + Lambda(L))
// with the height measured by the live sea, the exponent the level's, and the body's shadow for Lambda; Crest's "sun"
// term with its falloff and Unity HDRP's "direct light tip scattering" are the same idea. Their omnidirectional terms
// (Atlas' k2 <V.N>^2 and k3 <L.N>, Crest's "base", HDRP's "body" and "ambient") are our deep-scatter and diffuse lines.
struct OceanSubsurface
{
    float  shape;    // sunScatterStrength x facing x crest: a lobe's weight before its light's direction
    float  sun;      // the sun's lobe
    float  exponent; // the forward lobe's exponent
    float3 tint;     // the colour of the light after its path through the wave at this height
};

float OceanSubsurfaceLobe(float3 towardLight, const LightingInput li, float exponent)
{
    const float forward = pow(saturate(dot(towardLight, -li.viewDir)), exponent);
    const float backLit = saturate(0.5f - 0.5f * dot(towardLight, li.normal));
    return forward * backLit * backLit * backLit;
}

OceanSubsurface SubsurfaceScattering(const LightingInput li)
{
    OceanSubsurface s;
    const float3 aligned = normalize(lerp(li.viewDir, li.normal, subsurfaceParams.w));
    const float facing = saturate(dot(aligned, li.viewDir));
    // Where the point stands between a trough (0) and a crest (1) of the LIVE sea: heightFogParams.y is its reference
    // height, trough to crest, the mean level half way up; heightFogParams.x, the level's sssHeightBias, shifts the
    // point by crests. The weight is that height's cube: no level at which the light begins. It was a linear ramp
    // from the mean level up, and the ramp's foot drew a straight line across every far wave (owner, 2026-12-10:
    // "the border of the transition from the sss is strongly visible"); the cube has that ramp's mean over a wave
    // and its 1 on a crest, so the strength means what it meant.
    const float height =
        saturate(0.5f + 0.5f * (li.positionWS.y / max(0.1f, 0.5f * heightFogParams.y) + heightFogParams.x));
    const float crest = height * height * height;
    s.exponent = min(50.0f, 1.0f / max(subsurfaceParams.z, 1e-3f));
    s.shape = subsurfaceParams.x * facing * crest;
    s.sun = s.shape * OceanSubsurfaceLobe(-li.mainLight.direction, li, s.exponent);
    // The path through the wave by the same height, one line with no corner at the mean level: sssColor there (a
    // wave, about 4 m), a quarter of that path at a crest's tip, 1.75 of it in a trough.
    s.tint = pow(max(sssColor.rgb, 0.0f), lerp(1.75f, 0.25f, height)); // a black sssColor stays black: no light through
    return s;
}

// LIGHT OUT OF THE FACES TURNED TO THE EYE (2026-12-10, owner: "I in fact do not see the SSS: at a high sun the
// direction vector leaves none of it, at a low one it is damped"). By day the crest's lobe is nothing by its
// construction -- a sun 60 degrees up is 65-70 degrees off the view ray, and (0.5 - 0.5 L.N)^3 of a face under it is
// 0.0003 -- and by the physics that is right: a deep sea's body sends the same half a percent of the light from
// every face (the deep-scatter line), and what the eye reads as depth in a wave's face is the Fresnel weight.
// Games have a glow there all the same. This is that glow as a STYLE term, off at 0: Atlas' k2 <V.N>^2 Css Lsun
// (GDC 2019, slide 52) -- the scatter colour on the faces the eye looks into. Unlike Atlas' it takes the light that
// ENTERED the water (the sun by SunBodyEntry under the body's shadow, the sky's fill, the lamps' body light), so at
// a low sun it fades as the body does and the crest's lobe takes over; its colour is sssColor as it is.
// subsurfaceParams.y is the share of sssColor a face turned straight to the eye sends: the level's
// faceGlowStrength, which counts in the body's brightness, x luminance(deepScatterColor) / luminance(sssColor)
// (OceanRenderable::GetSubsurfaceParams) -- 0.0086 a unit for the Chl 1 water.
float OceanFaceGlow(const LightingInput li)
{
    const float facing = saturate(dot(li.viewDir, li.normal));
    return subsurfaceParams.y * facing * facing;
}

float meanFresnel(float cosThetaV, float sigmaV)
{
    return pow(abs(1.0f - cosThetaV), 5.0f * exp(-2.69f * sigmaV)) / (1.0f + 22.7f * pow(abs(sigmaV), 1.5f));
}

// V, N in wind space
float MeanFresnel(float3 V, float3 N, float2 sigmaSq)
{
    float2 v = V.xz; // view direction in wind space
    float2 t = v * v / (1.0f - V.y * V.y); // cos^2 and sin^2 of view direction
    float sigmaV2 = dot(t, sigmaSq); // slope variance in view direction
    return meanFresnel(dot(V, N), sqrt(sigmaV2));
}

float EffectiveFresnel(const LightingInput li, const BrunetonInputs bi)
{
    //(void)bi;
    //return saturate(SchlickFresnel(dot(li.viewDir, li.normal)));

    const float R = 0.02f;
    float fresnel = R + (1.0f - R) * MeanFresnel(
		bi.viewDirWind,
		bi.normalWind,
		bi.slopeVarianceSquared);
    return saturate(fresnel);
}

// The SUN on the water, the way every other surface takes it (2026-10-15): GGX with UE's sphere light
// (utils.hlsli EvalBRDF at the light's angular radius) and water's F0 0.02 by Schlick. It REPLACED an
// unnormalised Blinn-Phong, pow(N.H, 64..512) x strength x E, whose peak was E x 1 whatever the
// roughness: a facet mirroring the sun showed ~1/1000 of the disc (the glitter path at 17:30 peaked at
// 3.5 pre-exposed under a disc of ~4000), so no glint on the sea could ever reach the bloom. Now a
// mirroring facet shows the disc at its own radiance x F, as the chrome sphere does.
// The roughness is the quantity the Bruneton model already carries: the variance of the slopes the
// normal does NOT resolve (bi.slopeVarianceSquared, per wind axis -- ~0 at the camera, growing with
// distance, scaled by specularParams.y). The mean squared slope is the two axes' sum, and that is a
// Beckmann alpha^2, which GGX takes as it stands (Walter et al. 2007, alpha_b ~ alpha_g).
// specularParams.x is a plain multiplier on it: 1 = physical.
// The glint's GGX roughness (EvalBRDF squares it back to the alpha, and floors it at kMinAlpha) -- the sun's and the
// lamps' (ocean_lamps.hlsli, L7). windParams1.w (OceanRenderConfig::sunGlintSmear): 0 = the glitter path alone -- each
// resolved facet mirrors the disc; 1 = smeared by the unresolved slope variance through GGX's long tails into a broad
// patch (before 2026-11-03).
float OceanGlintRoughness(const BrunetonInputs bi)
{
    return sqrt(sqrt(max(bi.slopeVarianceSquared.x + bi.slopeVarianceSquared.y, 0.0f)) * saturate(windParams1.w));
}

float3 OceanSunSpecular(const LightingInput li, const BrunetonInputs bi)
{
    BRDFInput brdf;
    brdf.albedo = 0.02f.xxx; // water's F0 (n 1.33), through the metal path: F0 = albedo, no diffuse
    brdf.metal = 1.0f;
    brdf.rough = OceanGlintRoughness(bi);
    brdf.N = li.normal;
    brdf.V = li.viewDir;
    brdf.L = -li.mainLight.direction;
    const BRDFResult r = EvalBRDF(brdf, sunShapeParams.x, sunShapeParams.y);
    return r.specBRDF * r.NdotL * li.mainLight.color
         * (specularParams.x * li.mainLight.shadowAttenuation * li.mainLight.geometryShadow);
}

// Horizon pull for the ENVIRONMENT reflection ray (skyParams.w; 1 = identity, the shipped default).
//
// A wave crest swings the reflected ray between "just above the horizon" (bright) and "high into the
// zenith" (dark), and a clear-sky HDRI has a steep Rayleigh gradient between those two — so adjacent
// facets sample very different radiance, and at grazing angles Fresnel is ~1, which passes that
// contrast to the eye at full strength. It reads as hard dark streaks along the crests.
//
// The prefilter is supposed to soften exactly this, but IblClampToSharp (ibl_common.hlsli) bounds the
// blurred sample by the SHARP one in the same direction — a one-sided guard against the sun smearing
// through the lobe. Where the sharp direction lands in the dark zenith, the ceiling is "2x dark" and
// the blur is undone precisely where it was needed, so the streaks stay pixel-crisp at any roughness.
//
// Compressing the ray's Y before the sky lookup keeps the reflection in the band near the horizon,
// which is also where real water reflects from at these view angles. Sun glitter is unaffected while
// the sun is low (this scene's is ~3 degrees) because the pull moves rays TOWARD it; a high sun would
// have its specular handled by the direct term anyway. Only the ocean's env sample is touched --
// the screen-space reflection, the land IBL and the sky itself are untouched.
float3 OceanSkyReflectDir(float3 reflectDir)
{
    const float pull = (skyParams.w > 0.0f) ? skyParams.w : 1.0f;
    if (pull >= 0.999f) { return reflectDir; }
    return normalize(float3(reflectDir.x, reflectDir.y * pull, reflectDir.z));
}

float3 DeepScatterColor(float depthScale)
{
    return deepScatterColor.rgb;
}

float3 DiffuseColor(float depthScale)
{
    return diffuseColor.rgb;
}

float3 AbsorptionTint(float attenuation)
{
    float4 colors[kGradientMaxKeys];
    [unroll]
    for (uint i = 0u; i < kGradientMaxKeys; ++i)
    {
        colors[i] = absorptionColors[i];
    }
    Gradient gradient = CreateGradient(colors, absorptionGradientParams.xy);
    return SampleGradient(gradient, attenuation);
}

// What the eye gets through the water over a bed: the bed through the water's transmittance T, and the body's own colour
// where the water took the bed away -- bed x T + body x (1 - T), a channel each, the shallow-water model of ocean
// optics (Lee et al. 1998, Maritorena et al. 1994). T is the absorption gradient at exp(-path / absorptionDepthScale);
// the path is the view's through the water plus the bed's depth, the sun's way down.
// fogDensity (refractionParams.w, 1/m) is the water's murk on top of that: a grey extinction along the view's path that
// multiplies T. 0 = the gradient's water alone -- clear ocean water shows a sand bed 12 m down at half its brightness;
// 0.1 hides it by 6 m.
// Until 2026-12-09 the body came in by that fog ALONE, lerp(bed x T, body, 1 - exp(-fog x path)): over a bed the water
// had none of its own colour where the fog was thin, however much of the bed the gradient had taken -- a red-less bed
// 5 m down under water half as bright as the same water beside it.
// No bed shows through an endless path, whatever the gradient's first key holds (it was "the tint at infinity" while the
// fog covered it): the transmittance goes to 0 over the gradient's last 5 %, a path of 3 absorption depths and more.
float3 ColorThroughWater(float3 color, float3 volumeColor, float distThroughWater, float depth)
{
    distThroughWater = max(distThroughWater, 0.0f);
    depth = max(depth, 0.0f);

    const float absorptionScale = max(refractionParams.z, 1.0f);
    const float fogDensity = max(refractionParams.w, 0.0f);
    const float attenuation = exp(-(distThroughWater + depth) / absorptionScale);
    const float3 transmittance = saturate(AbsorptionTint(attenuation))
                               * (saturate(attenuation * 20.0f) * exp(-fogDensity * distThroughWater));
    return lerp(volumeColor, color, transmittance);
}

#endif // OCEAN_SURFACE_COMMON_HLSLI
