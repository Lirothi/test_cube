// t7 = GlassReflection: the off-screen RT glass reflection (S15b), computed by the
// GlassReflGbuffer + GlassReflections passes and sampled here. It's a normal texture
// (no RayQuery in this shader), so the glass PSO is identical on RT and non-RT HW.
//
// GLASS_MATERIAL = 1: the thinTranslucent shading model (UE MSM_ThinTranslucent, glTF
// KHR_materials_transmission) -- a GBufferRenderable's glass material SLOT drawn by
// GBufferRenderable::RenderTranslucent with the slot's own textures (t15 albedo, t16 MR, t17
// transmission, t6 normal; s3 the material sampler) and MaterialParams (the mat* fields of b0). It
// blends OVER what is behind (ONE / INV_SRC_ALPHA) instead of replacing it, so glass behind glass shows.
#ifndef GLASS_MATERIAL
#define GLASS_MATERIAL 0
#endif
#if GLASS_MATERIAL
#define GLASS_RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), CBV(b1), DescriptorTable(SRV(t0, numDescriptors=22, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)), DescriptorTable(Sampler(s0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE))"
#else
#define GLASS_RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), CBV(b1), DescriptorTable(SRV(t0, numDescriptors=17, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)), DescriptorTable(Sampler(s0, numDescriptors=3, flags=DESCRIPTORS_VOLATILE))"
#endif
#pragma pack_matrix(row_major)
#include "shared/shader_types.h" // TC_REGISTER
#include "shared/glass_slots.h"  // the pass's registers by name (architecture plan R5.3), shared with the C++
#include "utils.hlsli"
#include "ibl_common.hlsli" // P5: the shared roughness <-> mip mapping
#include "vsm_sample.hlsli"
#include "csm_sample.hlsli"
#include "local_shadow_bias.hlsli" // plan S1: the point light's receiver bias, the light pass's own
#include "local_shadow_filter.hlsli" // plan S2: the light passes' spot / point filters
#include "height_fog.hlsli" // plan A5: the analytic medium beyond the fog volume
#include "fog_common.hlsli"  // plan A5: the froxel volume
#include "sky_visibility.hlsli" // plan S: UE's DFAO formulas, lighting_cs's own

struct PointLightData
{
    float3 position;
    float radius;
    float3 color;
    float intensity;
    float4 shadowParams; // x = shadow slot (-1 = none), y = bias, z = nearPlane, w = farPlane (radius)
    float4 volumetric;   // x = volumetric scattering intensity (plan A4d), y = UE slope scale (S1), z = sharpen, w = filter (S2)
    float4 shadowFade;   // x = UE's shadow fade (S3), y = the atlas page (S9), z = 1 / its face res (S4), w = texel-bias normal texels
    float4 shadowAtlas;  // S9: its 3f x 2f block in the page, page UV: xy = corner, zw = one face -- mirrors LightManager::PointLightGpu
    float4 shadowParams4; // S10e: x = the light's VSM mip bias (unread here); S4: y = 1 / (f - n) of a LINEAR face depth;
                          // S9e: z = the VSM view of its +X face
};

struct SpotLightData
{
    float4 positionRange;      // xyz = position, w = range
    float4 directionCosOuter;  // xyz = direction, w = cos(outer)
    float4 colorIntensity;     // xyz = color, w = intensity
    float4 shadowParams;       // x = cos(inner), y = shadow index, z = invAngleRange, w = depth bias
    float4 shadowParams2;      // x = normal bias (world units), y = volumetric scattering, z = UE's shadow fade (S3),
                               // w = the texel bias's normal texels (> 0 marks it; x is then its push texels)
    float4x4 viewProj;
    float4 shadowParams3;      // S2: x = near, y = soft-transition scale (1/m), z = sharpen, w = 1 UE's tent / 0 old box
    float4 shadowAtlas;        // S9: its square in its atlas page, page UV: xy = corner, z = size, w = page
    float4 shadowParams4;      // S10e: x = the light's VSM mip bias (unread here); S4: y = 1 / (f - n) of a LINEAR atlas depth;
                               // S9e: z = its VSM view
};

// Per-object data (unique per glass instance).
#include "shared/glass_params.h" // GlassParams's fields, once for HLSL and C++ (architecture plan R5.3)
cbuffer GlassParams : TC_REGISTER(b, GLASS_B_PARAMS)
{
    GLASS_PARAMS_FIELDS
};

#include "glass_view_cb.hlsli" // b1: the transparent pass's shared per-view CB (also particles)
#include "forward_sun_shadow.hlsli" // the sun's shadow, the ocean's own

Texture2D SceneOpaque : TC_REGISTER(t, GLASS_T_SCENE_OPAQUE);
Texture2D ShadowAtlas : TC_REGISTER(t, GLASS_T_SHADOW_ATLAS);
Texture2DArray SpotShadowAtlas : TC_REGISTER(t, GLASS_T_SPOT_SHADOW);
TextureCube SkyboxTex : TC_REGISTER(t, GLASS_T_SKYBOX);
StructuredBuffer<PointLightData> PointLights : TC_REGISTER(t, GLASS_T_POINT_LIGHTS);
StructuredBuffer<SpotLightData> SpotLights : TC_REGISTER(t, GLASS_T_SPOT_LIGHTS);
Texture2D NormalMap : TC_REGISTER(t, GLASS_T_NORMAL_MAP);
Texture2D GlassReflection : TC_REGISTER(t, GLASS_T_REFLECTION); // S15b: premultiplied off-screen RT glass reflection
Texture2DArray PointShadowAtlas : TC_REGISTER(t, GLASS_T_POINT_SHADOW); // B3: point shadow faces, 6 per light (D16 -> R16); a 2D array since S4
StructuredBuffer<uint> VsmPageTable : TC_REGISTER(t, GLASS_T_VSM_PAGE_TABLE);  // Rung 2 / Step 21
Texture2D VsmPool : TC_REGISTER(t, GLASS_T_VSM_POOL);
// P5: GGX-prefiltered sky. Inert unless skySpecMipCount says this level's sky has it, in which case
// glass stops guessing `rough * 5` on the display cube and reads the shared environment.
TextureCube SkySpecular : TC_REGISTER(t, GLASS_T_SKY_SPECULAR);
Texture3D<float4> FogVolume : TC_REGISTER(t, GLASS_T_FOG_VOLUME); // plan A5: the integrated froxel volume
// t13: S15, this frame's SDSM partitions. glass is a PIXEL shader, which is why the partition
// buffer's canonical state carries the PIXEL bit as well as the non-pixel one.
StructuredBuffer<SdsmPartition> SdsmPartitions : TC_REGISTER(t, GLASS_T_SDSM_PARTITIONS);
// Plan S7, the direct read: the local shadow cache's pool -- a light whose atlas page is negative is read there (page
// -page - 1, the atlas layout). The spot atlas stands in while there is no pool.
Texture2DArray LocalShadowPool : TC_REGISTER(t, GLASS_T_LOCAL_SHADOW_POOL);
// L2 (docs/light_grid_plan.md): the light grid -- a cell's header (uint2) and the list of lamp indices -- this frame's, or
// the one-cell grid marked LIGHT_GRID_WALK_ALL (lights.grid 0). Its constants are GlassView's tail (LIGHT_GRID_FIELDS).
StructuredBuffer<uint2> LightGridHeaders : TC_REGISTER(t, GLASS_T_LIGHT_GRID_HEADERS);
StructuredBuffer<uint> LightGridList : TC_REGISTER(t, GLASS_T_LIGHT_GRID_LIST);
#include "light_grid.hlsli" // the cell of a pixel at a depth, its lamps
#if GLASS_MATERIAL
Texture2D MatAlbedo : TC_REGISTER(t, GLASS_T_MAT_ALBEDO);       // sRGB view
Texture2D MatMR : TC_REGISTER(t, GLASS_T_MAT_MR);           // R = metal, G = rough (B/G when MR_LAYOUT_GLTF)
Texture2D MatTransmission : TC_REGISTER(t, GLASS_T_MAT_TRANSMISSION); // R multiplies matSurface.z
Texture2D SceneOpaqueDepth : TC_REGISTER(t, GLASS_T_OPAQUE_DEPTH); // the opaque depth (Main_Transparent's snapshot, SceneOpaque's pair)
Texture2D<float4> SkyVisTex : TC_REGISTER(t, GLASS_T_SKY_VIS); // plan S: the RT sky visibility of the opaque scene (gated by glassSkyVis.x)
#endif

SamplerState LinearSampler : TC_REGISTER(s, GLASS_S_LINEAR);
SamplerComparisonState ShadowSampler : TC_REGISTER(s, GLASS_S_SHADOW);
SamplerState EnvSampler : TC_REGISTER(s, GLASS_S_ENV);
#if GLASS_MATERIAL
SamplerState MatSampler : TC_REGISTER(s, GLASS_S_MATERIAL);    // the G-buffer's own (anisotropic, wrap): material UVs tile
#endif

// A lamp's shadow -- the point's cube, the spot's map; VSM, the atlases or the cache pool -- the light passes' biases and
// filters (local_light_shadow.hlsli, shared with the water since L7 of docs/light_grid_plan.md).
#define LLS_SHADOW_SAMPLER ShadowSampler
#define LLS_LINEAR_SAMPLER LinearSampler
#define LLS_VSM_PARAMS vsmParams
#define LLS_CAM_POS camPosSky.xyz
#define LLS_SPOT_SHADOW_INFO spotShadowInfo
#include "local_light_shadow.hlsli"

struct VSIn
{
    float3 P : POSITION;
    float3 N : NORMAL;
    float4 T : TANGENT;
    float2 UV : TEXCOORD0;
};

struct VSOut
{
    float4 posH : SV_POSITION;
    float4 prevPosH : TEXCOORD5;
    float4 clipPos : TEXCOORD6;
    float3 posWS : TEXCOORD0;
    float3 normalWS : TEXCOORD1;
    float3 tangentWS : TEXCOORD2;
    float3 bitangentWS : TEXCOORD3;
    float2 uv : TEXCOORD4;
};

#if GLASS_MATERIAL
#if GLASS_MATERIAL_SRV_COUNT != 22 || GLASS_MATERIAL_SAMPLER_COUNT != 4
#error "GLASS_RS (GLASS_MATERIAL): the SRV / sampler table sizes no longer match shared/glass_slots.h"
#endif
#elif GLASS_PASS_SRV_COUNT != 17 || GLASS_SAMPLER_COUNT != 3
#error "GLASS_RS: the SRV / sampler table sizes no longer match shared/glass_slots.h"
#endif
[RootSignature(GLASS_RS)]
VSOut VSMain(VSIn input)
{
    VSOut o;
    float4 localPos = float4(input.P, 1.0f);
    float4 worldPos = mul(localPos, world);
    o.posWS = worldPos.xyz;
    o.posH = mul(worldPos, viewProj);
    o.clipPos = mul(worldPos, viewProjNoJitter);
    float4 prevWorldPos = mul(localPos, prevWorld);
    o.prevPosH = mul(prevWorldPos, prevViewProjNoJitter);
    float3x3 w3 = (float3x3) world;
    float3 tangentWS = mul(input.T.xyz, w3);
    float3 normalWS = mul(input.N, w3);
    tangentWS = normalize(tangentWS);
    normalWS = normalize(normalWS);
    float3 bitangentWS = normalize(cross(normalWS, tangentWS) * input.T.w);
    o.normalWS = normalWS;
    o.tangentWS = tangentWS;
    o.bitangentWS = bitangentWS;
    o.uv = input.UV;
    return o;
}

#ifndef NORMALMAP_IS_RG
#define NORMALMAP_IS_RG 0
#endif

// The clipmap / cascades / SDSM partitions with lighting_cs's arithmetic and numbers (forward_sun_shadow.hlsli,
// shared with the ocean), SMRT at the frame's full ray count.
float SampleShadowCSM(float3 Pws, float3 Nws, float NdotL)
{
    return ForwardSunShadow(Pws, Nws, NdotL, 0xFFFFFFFFu, ShadowAtlas, VsmPageTable, VsmPool, SdsmPartitions,
                            ShadowSampler, LinearSampler);
}

#if GLASS_MATERIAL
// What a ROUGH pane shows of the scene behind it: SceneOpaque has one mip, so the GGX lobe's spread is
// taken as a disc of 8 taps + the centre, rough^2 * 3 % of the frame's height across (the frosted
// shelf glass of the_bathroom_free is 0.73). Clear glass (< 1 px) reads one tap. Pre-exposed, as stored.
float3 SampleBehindGlass(float2 uv, float rough)
{
    const float radius = rough * rough * 0.03f;                       // UV units of the height
    const float3 centre = SceneOpaque.SampleLevel(LinearSampler, uv, 0).rgb;
    if (radius < screenSizeInv.w) { return centre; }
    static const float2 kDisc[8] = {
        float2( 0.707f,  0.707f), float2(-0.707f,  0.707f), float2(-0.707f, -0.707f), float2( 0.707f, -0.707f),
        float2( 0.5f,    0.0f),   float2(-0.5f,    0.0f),   float2( 0.0f,    0.5f),   float2( 0.0f,   -0.5f)
    };
    const float2 scale = float2(radius * screenSizeInv.z / screenSizeInv.w, radius);
    float3 acc = centre;
    [unroll]
    for (int k = 0; k < 8; ++k)
    {
        acc += SceneOpaque.SampleLevel(LinearSampler, saturate(uv + kDisc[k] * scale), 0).rgb;
    }
    return acc * (1.0f / 9.0f);
}

// The glass's local shape at a pixel: the quadric that has the surface's two principal curvatures there --
// an ellipsoid centred R behind the surface (R = 1 / k1, the larger curvature) with semi-axes R along the
// normal and along t1, R / s along t2 (s = sqrt(k2 / k1)). A sphere where the surface is round both ways
// (s = 1), a cylinder along a tumbler's side (s = 0: its axis runs up the wall, which does not bend what is
// above or below), exactly what the curvatures say in between. Every ray test runs where it is a sphere
// of radius R: t2 scaled by s.
struct GlassShell
{
    float3 c;  // centre
    float3 t1; // the strongly curved direction
    float3 t2; // the weakly curved one (a cylinder's axis)
    float3 n;  // the normal at the pixel
    float s;   // sqrt(k2 / k1)
};

float3 GlassShellLocal(GlassShell sh, float3 v)
{
    return float3(dot(v, sh.t1), dot(v, sh.t2) * sh.s, dot(v, sh.n));
}

// Ray (o, unit d) against the shell scaled to radius r (r = R: the outer surface, R - wall: the hollow):
// both distances along the world ray, false on a miss or along a cylinder's axis.
bool GlassRayShell(GlassShell sh, float3 o, float3 d, float r, out float t0, out float t1)
{
    const float3 oc = GlassShellLocal(sh, o - sh.c);
    const float3 dl = GlassShellLocal(sh, d);
    const float a = dot(dl, dl);
    t0 = 0.0f;
    t1 = 0.0f;
    if (a < 1.0e-8f) { return false; }
    const float b = dot(oc, dl) / a;
    const float h = b * b - (dot(oc, oc) - r * r) / a;
    if (h < 0.0f) { return false; }
    const float sq = sqrt(h);
    t0 = -b - sq;
    t1 = -b + sq;
    return true;
}

// The shell's outward normal at a point on it: the gradient of |GlassShellLocal(x - c)|^2.
float3 GlassShellNormal(GlassShell sh, float3 x)
{
    const float3 v = x - sh.c;
    return normalize(sh.t1 * dot(v, sh.t1) + sh.t2 * (sh.s * sh.s * dot(v, sh.t2)) + sh.n * dot(v, sh.n));
}

// Out of the glass through the outer surface (radius R), from `o` inside it along `d`: the exit point and
// direction. Total internal reflection there keeps the direction (one more bounce inside a wall is a
// sliver of the rim that no screen copy can show anyway).
void GlassExitOuter(inout float3 o, inout float3 d, GlassShell sh, float R, float ior)
{
    float t0, t1;
    if (!GlassRayShell(sh, o, d, R, t0, t1)) { return; }
    o += d * max(t1, 0.0f);
    const float3 outDir = refract(d, -GlassShellNormal(sh, o), ior);
    if (dot(outDir, outDir) > 1.0e-6f) { d = outDir; }
}

// Glass refraction (owner 2026-10-24, "the glasses pass the background straight through, no distortion").
// The surface is taken locally as a GlassShell: its curvatures those of the interpolated geometric normal
// across the pixel quad (the normal map would read as bumps), `wall` m of glass under it. A wall thinner
// than the shape is round is HOLLOW: the view ray is refracted through it exactly -- into the near wall,
// out into the hollow, into the far wall, out -- with a total internal reflection at the hollow (the band
// just inside the rim) bounced once and sent out through the wall. A wall at least that thick is SOLID
// glass, the default (glass.wall 0.5): the owner picked Sketchfab's look, whose screen-space refraction
// bends every cup like a block, over the hollow tumbler the_bathroom_free models (4.3 mm). HDRP's
// RefractionModelSphere given the surface's own two curvatures: a sphere of the larger one bent a
// tumbler's background into a dome, where its side is a cylinder. A flat pane
// or a concave face (the inside of a cup seen over its rim) is not bent. The exit ray then meets the opaque
// scene on the proxy plane at the depth behind the pixel, refined once at the depth it lands on (HDRP's
// proxy raycast); a landing IN FRONT of the glass (an object between the camera and the cup) keeps the
// straight-through sample.
float2 GlassRefractedUv(float3 P, float3 Ngeo, float3 V, float ior, float wall, float2 pixelUv, float glassDeviceZ)
{
    const float3 dPx = ddx(P);
    const float3 dPy = ddy(P);
    const float3 dNx = ddx(Ngeo);
    const float3 dNy = ddy(Ngeo);
    // The shape operator S (dN = S dP) in a tangent basis, from the quad: its eigenvalues are the principal
    // curvatures, its eigenvectors their directions (positive = convex, the normal turning the way the
    // surface runs).
    const float3 dPxT = dPx - Ngeo * dot(dPx, Ngeo);
    if (dot(dPxT, dPxT) < 1.0e-14f) { return pixelUv; }
    const float3 e1 = normalize(dPxT);
    const float3 e2 = cross(Ngeo, e1);
    const float2 px = float2(dot(dPx, e1), dot(dPx, e2));
    const float2 py = float2(dot(dPy, e1), dot(dPy, e2));
    const float2 nx = float2(dot(dNx, e1), dot(dNx, e2));
    const float2 ny = float2(dot(dNy, e1), dot(dNy, e2));
    const float det = px.x * py.y - py.x * px.y;
    if (abs(det) < 1.0e-14f) { return pixelUv; } // the quad edge-on
    const float s00 = (nx.x * py.y - ny.x * px.y) / det;
    const float s01 = (ny.x * px.x - nx.x * py.x) / det;
    const float s10 = (nx.y * py.y - ny.y * px.y) / det;
    const float s11 = (ny.y * px.x - nx.y * py.x) / det;
    const float sb = 0.5f * (s01 + s10); // symmetric in theory; the interpolated normal is not quite
    const float sm = 0.5f * (s00 + s11);
    const float sr = sqrt(0.25f * (s00 - s11) * (s00 - s11) + sb * sb);
    const float k1 = sm + sr;
    const float k2 = sm - sr;
    if (k1 < 0.01f) { return pixelUv; } // concave, or flatter than a 100 m sphere: a pane, a sub-millimetre shift
    // k1's eigenvector: the longer of the two forms of (S - k1 I) v = 0.
    const float2 va = float2(sb, k1 - s00);
    const float2 vb = float2(k1 - s11, sb);
    const float2 v = dot(va, va) > dot(vb, vb) ? va : vb;
    GlassShell sh;
    sh.n = Ngeo;
    sh.t1 = dot(v, v) > 1.0e-12f ? normalize(v.x * e1 + v.y * e2) : e1; // umbilic (a sphere): any direction
    sh.t2 = cross(Ngeo, sh.t1);
    sh.s = sqrt(saturate(k2 / k1)); // a saddle's concave direction is taken as straight
    const float R = 1.0f / k1;
    sh.c = P - Ngeo * R;
    const float Ri = R - wall; // <= 0: a wall thicker than the shape is round -- solid glass

    float3 o = P;
    float3 d = refract(-V, Ngeo, 1.0f / ior); // into the near wall
    float t0, t1;
    if (Ri > 0.0f && GlassRayShell(sh, o, d, Ri, t0, t1) && t0 > 0.0f)
    {
        o += d * t0;
        const float3 n = GlassShellNormal(sh, o);
        const float3 intoHollow = refract(d, n, ior);
        if (dot(intoHollow, intoHollow) > 1.0e-6f)
        {
            // Across the hollow to its far side, into the far wall, out of it.
            d = intoHollow;
            if (GlassRayShell(sh, o, d, Ri, t0, t1))
            {
                o += d * max(t1, 0.0f);
                const float3 n2 = GlassShellNormal(sh, o);
                const float3 intoWall = refract(d, -n2, 1.0f / ior);
                if (dot(intoWall, intoWall) > 1.0e-6f) { d = intoWall; }
            }
        }
        else
        {
            d = reflect(d, n); // total internal reflection at the hollow: back into the near wall
        }
    }
    GlassExitOuter(o, d, sh, R, ior); // ...and out of whichever wall the ray is in

    const float3 fwd = camDirWS.xyz;
    const float3 camPos = camPosSky.xyz;
    const float dz = dot(d, fwd);
    if (dz < 1.0e-3f) { return pixelUv; } // leaves sideways or back toward the camera
    const float exitViewZ = dot(o - camPos, fwd);
    float2 uv = pixelUv;
    [unroll]
    for (int k = 0; k < 2; ++k)
    {
        const int2 texel = clamp(int2(uv * screenSizeInv.xy), 0, int2(screenSizeInv.xy) - 1);
        const float zb = SceneOpaqueDepth.Load(int3(texel, 0)).r;
        const float behindViewZ = zb > 1.0e-6f ? dot(ReconstructPosWS(uv, zb, invProj, invView) - camPos, fwd)
                                               : exitViewZ + 1000.0f; // the sky: far enough to be a direction
        const float3 hit = o + d * (max(behindViewZ - exitViewZ, 0.0f) / dz);
        const float4 clip = mul(float4(hit, 1.0f), viewProj);
        if (clip.w <= 1.0e-4f) { return pixelUv; }
        uv = saturate(clip.xy / clip.w * float2(0.5f, -0.5f) + 0.5f);
    }
    const int2 landed = clamp(int2(uv * screenSizeInv.xy), 0, int2(screenSizeInv.xy) - 1);
    // Reverse-Z: a larger device depth is nearer. What lies in front of the glass is not behind it.
    return SceneOpaqueDepth.Load(int3(landed, 0)).r > glassDeviceZ ? pixelUv : uv;
}
#endif

// L2: one lamp's light on a glass fragment at P, added to the accumulators -- the body of both of PSMain's walks (every
// lamp in the one-cell grid, the lamps of the fragment's cell otherwise). `index` is into LightManager's buffer.
void GlassAddPointLight(uint index, float3 P, float3 N, float3 geomN, float3 V, float3 tint, float rough, float metal,
                        inout float3 diffuseAccum, inout float3 specAccum)
{
    PointLightData light = PointLights[index];
    float3 Lvec = light.position - P;
    float dist = length(Lvec);
    if (dist > light.radius || light.radius <= kEpsilon)
    {
        return;
    }
    float3 L = Lvec / max(dist, kEpsilon);
    const float atten = LightDistanceAttenuation(dist, light.radius); // P16.5

    BRDFInput bi;
    bi.albedo = tint;
    bi.rough = rough;
    bi.metal = metal;
    bi.N = N;
    bi.V = V;
    bi.L = L;

    BRDFResult br = EvalBRDF(bi);
    if (br.NdotL <= 0.0f)
    {
        return;
    }

    float shadow = PointShadowFactor(light, P, N, geomN);
    if (shadow <= 0.0f)
    {
        return;
    }

    float3 radiance = light.color * light.intensity * atten;
    diffuseAccum += br.diffBRDF * br.NdotL * radiance * shadow;
    specAccum += br.specBRDF * br.NdotL * radiance * shadow;
}

void GlassAddSpotLight(uint index, float3 P, float3 N, float3 geomN, float3 V, float3 tint, float rough, float metal,
                       inout float3 diffuseAccum, inout float3 specAccum)
{
    SpotLightData light = SpotLights[index];
    float3 Lvec = light.positionRange.xyz - P;
    float dist = length(Lvec);
    if (dist >= light.positionRange.w || light.positionRange.w <= kEpsilon)
    {
        return;
    }
    float3 L = Lvec / max(dist, kEpsilon);

    float spotCos = dot(-L, light.directionCosOuter.xyz);
    if (spotCos <= light.directionCosOuter.w)
    {
        return;
    }

    float angleAtten = saturate((spotCos - light.directionCosOuter.w) * light.shadowParams.z);
    angleAtten *= angleAtten;

    const float distAtten = LightDistanceAttenuation(dist, light.positionRange.w); // P16.5

    BRDFInput bi;
    bi.albedo = tint;
    bi.rough = rough;
    bi.metal = metal;
    bi.N = N;
    bi.V = V;
    bi.L = L;

    BRDFResult br = EvalBRDF(bi);
    if (br.NdotL <= 0.0f)
    {
        return;
    }

    float shadow = SampleSpotShadow(light, P, N, geomN, br.NdotL);
    float3 radiance = light.colorIntensity.xyz * light.colorIntensity.w * distAtten * angleAtten;
    diffuseAccum += br.diffBRDF * br.NdotL * radiance * shadow;
    specAccum += br.specBRDF * br.NdotL * radiance * shadow;
}

struct PSOut
{
    float4 color : SV_Target0;
    float2 velocity : SV_Target1;
#ifdef EDITOR_OBJECT_ID
    uint objectId : SV_Target2;
#endif
};

#if GLASS_MATERIAL
// The slot's shading normal before the face flip: the material's normal map in the FRONT face's frame. PSMain shades by
// it, and PSReflGbuffer hands it to the glass-reflection trace -- the mirror ray of the very normal the colour pass
// reflects the sky by.
float3 GlassMaterialNormal(VSOut i, float2 matUv)
{
    float3 N = normalize(i.normalWS);
    if (matTexFlags.z > 0.5f)
    {
        const float3 T = normalize(i.tangentWS);
        const float3 B = normalize(i.bitangentWS);
#if NORMALMAP_IS_RG
        const float2 nrg = NormalMap.Sample(MatSampler, matUv).rg * 2.0f - 1.0f;
        const float3 nTS = normalize(float3(nrg * matTexFlags.w, max(sqrt(saturate(1.0f - dot(nrg, nrg))), 1e-4f)));
#else
        float3 nTS = NormalMap.Sample(MatSampler, matUv).xyz * 2.0f - 1.0f;
        nTS = normalize(float3(nTS.xy * matTexFlags.w, nTS.z));
#endif
        N = normalize(T * nTS.x + B * nTS.y + N * nTS.z);
    }
    return N;
}
#endif

[RootSignature(GLASS_RS)]
#if GLASS_MATERIAL
PSOut PSMain(VSOut i, bool isFront : SV_IsFrontFace)
#else
PSOut PSMain(VSOut i)
#endif
{
    float3 N = normalize(i.normalWS);
#if GLASS_MATERIAL
    // A two-sided slot (CULL_NONE) shades the face it shows: the normal maps below are applied in the
    // FRONT face's frame and the result is flipped (gbuffer.hlsl says why: T and B arrive unflipped).
    const float faceSign = isFront ? 1.0f : -1.0f;
#else
    const float faceSign = 1.0f;
#endif
    const float3 geomN = N * faceSign; // the local shadows' texel bias pushes along this, never the normal map's
    float3 camPos = camPosSky.xyz;
    float3 V = normalize(camPos - i.posWS);
    float ior = max(matExtra.x, 1.0f);
    float3 absorption = max(absorptionThickness.xyz, 0.0f.xxx);
    float thickness = max(absorptionThickness.w, 0.0f);
    float3 tint = saturate(tintRoughness.xyz);
    float rough = saturate(tintRoughness.w);
    float reflectionStrength = max(matExtra.y, 0.0f);
    float refractionDistortion = matExtra.z;
    float skyIntensity = camPosSky.w;
    const float skySpecMipCount = camDirWS.w;
    float normalInfo = matExtra.w;
    float normalStrength = max(refractionDistortion, 0.0f);

    float metal = 0.0f;
#if GLASS_MATERIAL
    // The slot's material, as the G-buffer reads it (gbuffer_common.hlsli FetchShadingValuesP).
    const float2 matUv = i.uv * matTexOffsScale.zw + matTexOffsScale.xy;
    const float4 albedoTex = (matTexFlags.x > 0.5f) ? MatAlbedo.Sample(MatSampler, matUv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    // The alpha-test SPLIT: the texels the cutout keeps were drawn opaque by the G-buffer (a glass
    // slot's G-buffer half); this pass draws what it removed. Cutoff -1 = no split, the slot is all glass.
    if (matSurface.w >= 0.0f && albedoTex.a * matBaseColor.a >= matSurface.w) { discard; }
    // glTF BLEND alpha is COVERAGE on top of the transmission model -- what three.js and Blender do
    // with it. Sketchfab's exporter writes a pane's opacity both as this alpha and as 1 - transmission
    // (the_bathroom_free's shelf 0.404 / 0.596, the tumblers 0.498 / 0.502): left out, the shelf was a
    // full sheet of blue glass where the source shows 60 % of the room through it untouched. The share
    // it leaves open is still THIS glass seen through, not a hole beside it: it takes the same bend
    // (untinted, unblurred -- see the blend below), or half of every tumbler showed the room straight.
    const float coverage = saturate(albedoTex.a * matBaseColor.a);
    tint = saturate(albedoTex.rgb * matBaseColor.rgb);
    float2 mr = matSurface.xy;
    if (matTexFlags.y > 0.5f)
    {
#if MR_LAYOUT_GLTF
        const float2 mrTex = MatMR.Sample(MatSampler, matUv).bg;
#else
        const float2 mrTex = MatMR.Sample(MatSampler, matUv).rg;
#endif
        mr = lerp(mrTex, mrTex * matSurface.xy, matGlass.y);
    }
    metal = saturate(mr.x);
    rough = saturate(mr.y);
    const float transmissionShare = saturate(matSurface.z *
        ((matGlass.x > 0.5f) ? MatTransmission.Sample(MatSampler, matUv).r : 1.0f));
    N = GlassMaterialNormal(i, matUv);
    bool useNormalMap = false; // the material's map, applied above
#else
    bool useNormalMap = (normalInfo > 0.5f) && (normalStrength > 0.0f);
#endif
    if (useNormalMap)
    {
        float3 baseN = N;
        float3 T = normalize(i.tangentWS);
        float3 B = normalize(i.bitangentWS);
#if NORMALMAP_IS_RG
        float2 nrg = NormalMap.Sample(LinearSampler, i.uv).rg * 2.0f - 1.0f;
        float nz = sqrt(saturate(1.0f - dot(nrg, nrg)));
        float3 nTS = normalize(float3(nrg * normalStrength, max(nz, 1e-4f)));
#else
        float3 nRGB = NormalMap.Sample(LinearSampler, i.uv).xyz * 2.0f - 1.0f;
        float3 nTS = float3(nRGB.xy * normalStrength, nRGB.z);
        nTS = normalize(nTS);
#endif
        N = normalize(T * nTS.x + B * nTS.y + baseN * nTS.z);
    }
    N *= faceSign;

    float3 sunDir = normalize(sunDirAmbient.xyz);
    float ambientIntensity = sunDirAmbient.w;
    float3 sunColor = sunColorExposure.xyz * sunColorExposure.w;

    // P16.9: `ambientIntensity` is the level's `ambient`, and `ambient` has always meant "this
    // FRACTION OF THE SUN'S COLOUR bounces around" -- lighting_cs's flat branch spells it out as
    // `ambient * ambientRgb` where ambientRgb IS the sun colour. Glass dropped the sun and kept the
    // fraction, so its ambient was an ABSOLUTE 0.05-0.1 with no light in it at all: fine while the
    // scene sat near 1, a thousandth of the frame once the sun was in lux.
    float3 diffuseAccum = tint * ambientIntensity * sunColor;
    float3 specAccum = 0.0f.xxx;
#if GLASS_MATERIAL
    // Plan S on glass (owner 2026-10-24, "why are the transparent objects so blue"): the sky's fill and its
    // reflection were unoccluded, so a tumbler in a closed room at night reflected the whole night sky (x the
    // night brightness) and took a tenth of the moonlight as ambient. Glass has no bent normal of its own; the
    // opaque surface right behind it does -- for a cup on a shelf, the shelf's -- and stands in for it (the
    // same proxy UE's translucency takes from the opaque scene's AO). Off, or no surface behind: the open sky.
    float4 glassSkyVisBent = 0.0f.xxxx;
    if (glassSkyVis.x > 0.0f)
    {
        const int2 skyTexel = clamp(int2(i.posH.xy), 0, int2(screenSizeInv.xy) - 1);
        glassSkyVisBent = SkyVisUpsample(SkyVisTex, i.posH.xy * screenSizeInv.zw, SceneOpaqueDepth.Load(int3(skyTexel, 0)).r);
    }
    if (glassSkyVisBent.w > 0.0f)
    {
        float3 lookupN; float visibility; float dotFactor;
        SkyVisDiffuse(glassSkyVisBent.xyz, geomN, glassSkyVis.y, lookupN, visibility, dotFactor);
        diffuseAccum *= visibility * dotFactor;
    }
#endif

    // Directional light
    {
        BRDFInput bi;
        bi.albedo = tint;
        bi.rough = rough;
        bi.metal = metal;
        bi.N = N;
        bi.V = V;
        bi.L = normalize(-sunDir);

        BRDFResult br = EvalBRDF(bi, preExposureParams.y, preExposureParams.z);   // the sun's disc (UE sphere light)
        // No sun (a closed cloud deck), no shadow lookup: its passes did not run (lighting_cs.hlsl).
        if (br.NdotL > 0.0f && any(sunColor > 0.0f))
        {
            float shadow = SampleShadowCSM(i.posWS, N, br.NdotL);
            float3 radiance = sunColor;
            diffuseAccum += br.diffBRDF * br.NdotL * radiance * shadow;
            specAccum += br.specBRDF * br.NdotL * radiance * shadow;
        }
    }

    // L2: the lamps of this fragment's light grid cell, within a type ascending -- the order the old loops added them
    // in. The one-cell grid (lights.grid 0, a view without its own grid) is a fact of the constants, the same for the
    // whole wave: there the walk over every lamp keeps the old loops' bound and lamp loads uniform (a walk by the
    // cell's header made them per-lane: +0.05 ms of glass at the boat's view, docs/light_grid_plan.md L2). One body,
    // GlassAddPointLight / GlassAddSpotLight, for both walks; a real grid's cell marked LIGHT_GRID_WALK_ALL (its list
    // did not fit) walks every lamp through the list's accessors.
    [branch] if (LightGridIsOneCell())
    {
        for (uint pa = 0; pa < lgCounts.x; ++pa)
        {
            GlassAddPointLight(pa, i.posWS, N, geomN, V, tint, rough, metal, diffuseAccum, specAccum);
        }
        for (uint sa = 0; sa < lgCounts.y; ++sa)
        {
            GlassAddSpotLight(sa, i.posWS, N, geomN, V, tint, rough, metal, diffuseAccum, specAccum);
        }
    }
    else
    {
        const LightGridCell gridCell =
            LightGridReadCell(LightGridHeaders[LightGridCellIndex((uint2)i.posH.xy, LightGridViewDepth(i.posH.z))]);
        for (uint pk = 0; pk < gridCell.points; ++pk)
        {
            GlassAddPointLight(LightGridPointAt(LightGridList, gridCell, pk), i.posWS, N, geomN, V, tint, rough, metal,
                               diffuseAccum, specAccum);
        }
        for (uint sk = 0; sk < gridCell.spots; ++sk)
        {
            GlassAddSpotLight(LightGridSpotAt(LightGridList, gridCell, sk), i.posWS, N, geomN, V, tint, rough, metal,
                              diffuseAccum, specAccum);
        }
    }

    float3 reflectionDir = reflect(-V, N);
    float3 skyRefl = 0.0f.xxx;
    if (lightCounts.w > 0.5f)
    {
        // P5: the shared roughness <-> mip mapping (ibl_common.hlsli), so glass, water and opaque
        // surfaces all broaden their reflections by the same rule.
        skyRefl = (skySpecMipCount > 0.0f)
            ? SkySpecular.SampleLevel(EnvSampler, reflectionDir,
                                      IblMipFromRoughness(rough, skySpecMipCount)).rgb * skyIntensity
            : SkyboxTex.SampleLevel(EnvSampler, reflectionDir, rough * 5.0f).rgb * skyIntensity;
#if GLASS_MATERIAL
        if (glassSkyVisBent.w > 0.0f)
        {
            skyRefl *= SkyVisSpecular(glassSkyVisBent.xyz, reflectionDir, rough, glassSkyVis.z); // lighting_cs's line
        }
#endif
    }
    float3 envRefl = skyRefl;
    // S15b off-screen RT reflection: the GlassReflGbuffer + GlassReflections passes traced this
    // glass surface's reflection (on-screen AND off-screen recompute, via rt_reflections_cs) into
    // GlassReflection, premultiplied (rgb = radiance, a = coverage). Composite the skybox where the
    // ray missed (a < 1). Gated by lightCounts.z (reflection source is SSR/RT); when off,
    // GlassReflection is not produced this frame and is never read here. lightCounts.w
    // independently suppresses the cubemap in the true None mode.
    if (lightCounts.z > 0.5f)
    {
        float2 reflUV = i.posH.xy * screenSizeInv.zw; // SV_POSITION pixel -> normalized screen UV
        float4 gr = GlassReflection.SampleLevel(LinearSampler, reflUV, 0);
#if GLASS_MATERIAL
        // A material slot is in the glass-reflection G-buffer too since 2026-12-05 (PSReflGbuffer, drawn by
        // GBufferRenderable::RenderGlassReflection; before, its reflection was the sky's alone -- docs/light_grid_plan.md,
        // L8's "found on the way" 3). The trace is a MIRROR with no lobe of its own: a rough slot takes it by its gloss
        // and the sky's mip at its roughness the rest, the rule an off-screen hit's sky follows (rt_reflect_common.hlsli).
        // The panes take it whole, as before.
        gr *= saturate(1.0f - rough);
#endif
        envRefl = gr.rgb + skyRefl * (1.0f - gr.a);
    }
    //return float4(envRefl, 1.0f);

    //ior = 1.0f;
    float eta = 1.0f / ior;
    float3 refrDir = refract(-V, N, eta);
    bool totalInternal = dot(refrDir, refrDir) < 1e-6f;

    //thickness = 0.01f;
    float3 refrColor = 0.0f.xxx;
    const float2 pixelUv = i.posH.xy * screenSizeInv.zw;
    float2 refrUv = pixelUv;
    if (!totalInternal)
    {
        float3 refrPosWS = i.posWS + refrDir * thickness;
        float4 clip = mul(mul(float4(refrPosWS, 1.0f), view), proj);
        float2 uv = clip.xy / max(clip.w, 1e-6f);
        uv = uv * float2(0.5f, -0.5f) + float2(0.5f, 0.5f);
        uv = saturate(uv);
        refrUv = uv;
        // P16.1: this is a COPY OF SCENE COLOUR and is therefore already pre-exposed, while
        // everything else in this shader is raw radiance. Bring it back to raw here; the whole
        // result is scaled once at the end. Scaling it twice is a plain brightness error on
        // whatever is seen THROUGH the glass, which is most of what glass shows.
        refrColor = SceneOpaque.Sample(LinearSampler, uv).rgb / max(preExposureParams.x, 1.0e-8f);
    }

#if GLASS_MATERIAL
    // UE ThinTranslucent / glTF transmission, thin-walled. The interface reflects Fenv (roughness-aware
    // Schlick, Fdez-Aguera: a frosted pane does not turn into a mirror at grazing angles); of the rest,
    // the transmission share goes THROUGH tinted by the base colour, and 1 - share is the surface's own
    // diffuse, lit as an opaque one. A metal transmits nothing.
    const float invPreExposure = 1.0f / max(preExposureParams.x, 1.0e-8f);
    const float cosV = saturate(dot(N, V));
    const float r0g = (ior - 1.0f) / (ior + 1.0f);
    const float3 F0g = lerp((r0g * r0g).xxx, tint, metal);
    const float3 Fenv = totalInternal ? 1.0f.xxx
                                      : F0g + (max((1.0f - rough).xxx, F0g) - F0g) * pow(1.0f - cosV, 5.0f);
    const float3 surface = (1.0f - transmissionShare) * diffuseAccum + specAccum + envRefl * Fenv;
    const float3 through = transmissionShare * (1.0f - metal) * (1.0f - Fenv) * tint;
    const float throughAvg = (through.x + through.y + through.z) * (1.0f / 3.0f);
    // ONE / INV_SRC_ALPHA keeps throughAvg of what the target already holds -- the opaque scene AND any
    // glass drawn behind this one. The tint's colour and the refraction's bend are put on here against
    // the opaque copy: exact where only opaque lies behind, the tint's average where more glass does.
    // The shell's wall (m), 0 = straight through (the flat transmission before it): the material's ("glassWall": a
    // windshield or a window is a pane, 0) or the frame's glass.wall (glassRefraction.x); glassRefraction.y = 1 while the
    // depth copy the refraction lands on is bound. As a solid block (the frame's 0.5 m) a windshield's wrapped corners
    // read as a glass bottle and its flat middle as half a metre of glass, its curvature jumping from triangle to
    // triangle across the pixel quads: torn, stepped blocks of the cockpit behind it (2026-11-09, owner at small_yacht's
    // bow).
    const float glassWall = matGlass.z >= 0.0f ? matGlass.z : glassRefraction.x;
    if (glassRefraction.y > 0.5f && glassWall > 0.0f) // uniform: the quad derivatives inside need every lane
    {
        refrUv = GlassRefractedUv(i.posWS, geomN, V, ior, glassWall, pixelUv, i.posH.z);
    }
    const float3 behind = SampleBehindGlass(refrUv, rough) * invPreExposure;
    const float3 behindHere = SceneOpaque.SampleLevel(LinearSampler, pixelUv, 0).rgb * invPreExposure;
#else
    //return float4(refrColor, 1.0f);
    //absorption = float3(0.16f, 0.07f, 0.03f) * 1.0f;
    float3 transmittance = exp(-absorption * thickness);
    refrColor *= transmittance;
    //return float4(refrColor, 1.0f);

    float cosTheta = saturate(dot(N, V));
    float r0 = (ior - 1.0f) / (ior + 1.0f);
    float3 F0 = float3(r0 * r0, r0 * r0, r0 * r0);
    float3 F = F_Schlick(cosTheta, F0);
    if (totalInternal)
    {
        F = 1.0f.xxx;
    }

    float3 lightingColor = diffuseAccum + specAccum;
    float3 color = lightingColor + refrColor * (1.0f - F) + envRefl * (reflectionStrength * F);

    //color = diffuseAccum;

	color = max(color, 0.0f.xxx);

    float transAvg = (transmittance.x + transmittance.y + transmittance.z) * (1.0f / 3.0f);
    float Favg = (F.x + F.y + F.z) * (1.0f / 3.0f);
    float alpha = saturate(1.0f - (1.0f - Favg) * transAvg);

    color = lerp(refrColor, color, alpha);
    //color = alpha.xxx;
    //alpha = 1.0f;
    //color = envRefl;
    //color = diffuseAccum;
#endif

    // Volumetric fog (plan A5): the air between the camera and this glass, the same split compose
    // applies to the opaque scene -- the froxel volume to its far plane, the analytic medium beyond
    // (its start pushed out along the ray, UE CombineVolumetricFog). Applied to the FINAL colour
    // (refraction included: what is seen through the glass is behind the same air as the glass).
    // GLASS_MATERIAL: only on the surface's own light -- what shows through it is the scene copy,
    // which compose has already fogged along the whole ray, this glass's stretch of air included.
    float fogTransmit = 1.0f;
    float3 fogAdd = 0.0f.xxx;
    {
        const float3 toPoint = i.posWS - camPos;
        const float dist = length(toPoint);
        const float3 viewDir = dist > 1.0e-4f ? toPoint / dist : float3(0.0f, 0.0f, 1.0f);
        const float viewDepth = max(i.clipPos.w, 1.0e-4f);
        const float2 fogUv = i.posH.xy * screenSizeInv.zw;
        const float4 vol = FogVolumeSampleAt(FogVolume, LinearSampler, fogUv, viewDepth, fogVolumeParams, fogVolumeZParams);
        float fogT = 1.0f;
        float3 fogIn = 0.0f.xxx;
        if (fogParams0.x > 0.0f)
        {
            HeightFogParams fog;
            fog.density = fogParams0.x;
            fog.heightFalloff = fogParams0.y;
            fog.referenceHeight = fogParams0.z;
            fog.startDistance = max(fogParams0.w, FogAnalyticExclude(fogVolumeParams, dist, viewDepth));
            fog.maxOpacity = fogParams1.x;
            fog.sunGroundScale = fogParams1.y;
            fog.sunDirectional = fogSunDirectional.rgb;
            fog.sunScatterExponent = fogParams1.z;
            fog.sunScatterStartDistance = max(fogParams1.w, FogAnalyticExclude(fogVolumeParams, dist, viewDepth));
                const float fogShared = HeightFogSharedIntegral(dist, camPos.y, i.posWS.y, fog);
            const float tau = HeightFogOpticalDepth(fogShared, dist, fog);
            const float minT = HeightFogMinTransmittance(tau, fog.maxOpacity);
            fogT = HeightFogTransmittance(tau, minT);
            const float headroom = HeightFogHeadroom(fogT, minT);
            const float3 skyAlongView = fogInscatter.w > 0.5f ? fogInscatter.rgb // UE's colour, as compose
                : FogSkyAlongView(SkyboxTex, EnvSampler, viewDir, dist,
                                  HeightFogSkyRoughness(headroom, fogParams2.x), fogParams2.zw, skyIntensity);
            const float3 toSun = -normalize(sunDirAmbient.xyz);
            fogIn = HeightFogColor(skyAlongView, sunColorExposure.xyz * sunColorExposure.w,
                                   dot(viewDir, toSun), fogShared, dist, fogT, fog);
        }
        // == (c * fogT + fogIn) * vol.a + vol.rgb, split into its two factors (fogIn is UE's FogColor, weighted)
        fogTransmit = fogT * vol.a;
        fogAdd = fogIn * vol.a + vol.rgb;
    }
#if GLASS_MATERIAL
    // The surface covers 1 - throughAvg of the pixel, so it takes that share of the air's in-scatter
    // (the rest is already in the fogged scene behind it). Coverage then scales the whole glass over
    // what is behind: target = c * glass + (1 - c) * target. The open share (1 - c) is seen through the
    // same shell, so its straight-through target is swapped for the refracted copy, sharp and untinted
    // (Sketchfab's refraction opacity: a mix of the bent scene and the surface, never the scene straight).
    // A pane does not bend (refrUv == pixelUv): nothing changes there.
    const float3 behindOpen = SceneOpaque.SampleLevel(LinearSampler, refrUv, 0).rgb * invPreExposure;
    const float3 color = coverage * (max(surface * fogTransmit + fogAdd * (1.0f - throughAvg), 0.0f.xxx)
                                     + through * behind - throughAvg * behindHere)
                         + (1.0f - coverage) * (behindOpen - behindHere);
    const float outAlpha = coverage * (1.0f - throughAvg);
#else
    color = color * fogTransmit + fogAdd;
    const float outAlpha = 1.0f;
#endif

    float2 currUv = ClipToUV(i.clipPos);
    float2 prevUv = ClipToUV(i.prevPosH);
    float2 motion = currUv - prevUv;

    PSOut o;
    // P16.1: the one place the factor goes on. Alpha is a blend weight, not a colour, so it stays.
    o.color = float4(color * preExposureParams.x, outAlpha);
    o.velocity = motion;
#ifdef EDITOR_OBJECT_ID
    o.objectId = objectId;
#endif
    return o;
}

#if GLASS_MATERIAL
// The glass slot's DEPTH PREPASS (GBufferRenderable::RenderTranslucent, colour writes off, depth on):
// a cup has two surfaces facing the camera on most pixels -- the near wall's outside and the far
// wall's inside -- and drawn in index order without depth the far one blended OVER the near one: the
// cup looked inside out. The prepass leaves the object's nearest glass surface in the depth buffer, so
// the colour pass (GREATER_EQUAL, same VS) shades exactly that one (HDRP's transparent depth prepass).
// The split's opaque texels are skipped: the G-buffer already put them there.
[RootSignature(GLASS_RS)]
void PSDepthOnly(VSOut i)
{
    const float2 matUv = i.uv * matTexOffsScale.zw + matTexOffsScale.xy;
    const float alpha = (matTexFlags.x > 0.5f) ? MatAlbedo.Sample(MatSampler, matUv).a : 1.0f;
    if (matSurface.w >= 0.0f && alpha * matBaseColor.a >= matSurface.w) { discard; }
}

// The glass slot's entry into the glass-reflection G-buffer (SceneRenderer::Pass_GlassReflGbuffer through
// GBufferRenderable::RenderGlassReflection, at the reflection's resolution, depth GREATER_EQUAL + write against the
// panes' own): glass_refl_prepass.hlsl's output for a material slot -- the split's glass texels only (PSDepthOnly's
// cut), the shading normal PSMain reflects by, encoded as the G-buffer's (rt_reflections_cs / ssr_cs decode gb1).
// Reads only the draw's textures (t6, t17): the pass part of its table is null there.
[RootSignature(GLASS_RS)]
float4 PSReflGbuffer(VSOut i, bool isFront : SV_IsFrontFace) : SV_Target0
{
    const float2 matUv = i.uv * matTexOffsScale.zw + matTexOffsScale.xy;
    const float alpha = (matTexFlags.x > 0.5f) ? MatAlbedo.Sample(MatSampler, matUv).a : 1.0f;
    if (matSurface.w >= 0.0f && alpha * matBaseColor.a >= matSurface.w) { discard; }
    const float3 N = GlassMaterialNormal(i, matUv) * (isFront ? 1.0f : -1.0f);
    return float4(N * 0.5f + 0.5f, 1.0f);
}
#endif
