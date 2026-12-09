// L7 (docs/light_grid_plan.md): the lamps on the water -- the surf-sim surface's (ocean_surface_surf_sim.hlsli; the run-up
// surface has none). To the water a lamp is a local sun: its glint is OceanSunSpecular's GGX (water's F0 0.02, the
// glint's roughness, specularParams.x), its light into the body goes through Refraction's deep scatter and diffuse lines
// (BodyEntry: no preset floor, a lamp is not a low sun), and the foam takes it through LitFoamColor's wrap. A lamp's light
// at the point is what the deferred passes give a surface facing it (rt_lights.hlsli: pointlight_cs / spotlight_cs's
// range, cone and falloff) -- an illuminance, as the sun's colour is. Punctual, as glass and the deferred passes take a
// lamp. Its shadow (lampParams.y, ocean.lampShadows) is glass's (local_light_shadow.hlsli): a lamp with a shadow slot
// this frame is read from its VSM pages -- the page request marks them where the view ray meets the water's plane
// (vsm_page_request_cs.hlsl) -- or from the spot / point atlas or the cache pool; the water is a receiver only (it casts
// nothing), so the receiver biases matter little here. One factor on everything the lamp gives the point -- the glint,
// the body, the foam: the light that scatters in the body under a shadow comes from the lit water round it, which this
// single-scattering body does not carry (the sun's body takes its geometric shadow the same way, ocean.sunShadowBody).
//
// The walk is glass's (glass.hlsl PSMain, L2): the lamps of the pixel's light grid cell, ascending within a type, or in
// the one-cell grid (lights.grid 0, a view without its own grid) every lamp through a loop whose bound and lamp loads the
// wave shares. The grid's constants close GlassView, which the ocean reads as the struct gGlassView
// (GLASS_VIEW_CB_STRUCT, ocean_surface_common.hlsli): the names light_grid.hlsli reads are that struct's fields here.
// lampParams.x (OceanCB) gates the whole walk: 0 = ocean.lamps off, or a frame whose lamp buffers or grid were not bound
// (OceanRenderable::RecordGraphics) -- the water then is the water before L7.
#ifndef OCEAN_LAMPS_HLSLI
#define OCEAN_LAMPS_HLSLI

#include "rt_lights.hlsli" // PointLightData, SpotLightData (LightManager's layout) and their range / cone / falloff

#define lgView gGlassView.lgView
#define lgInvView gGlassView.lgInvView
#define lgProj gGlassView.lgProj
#define lgProjZ gGlassView.lgProjZ
#define lgZParams gGlassView.lgZParams
#define lgGrid gGlassView.lgGrid
#define lgCounts gGlassView.lgCounts
#define lgScreen gGlassView.lgScreen
#define lgMargin gGlassView.lgMargin
#define lgSelfTest gGlassView.lgSelfTest
#define lgDebug gGlassView.lgDebug
#include "light_grid.hlsli" // the cell of a pixel at a depth, its lamps

StructuredBuffer<PointLightData> PointLights : TC_REGISTER(t, OCEAN_T_POINT_LIGHTS);
StructuredBuffer<SpotLightData> SpotLights : TC_REGISTER(t, OCEAN_T_SPOT_LIGHTS);
StructuredBuffer<uint2> LightGridHeaders : TC_REGISTER(t, OCEAN_T_LIGHT_GRID_HEADERS);
StructuredBuffer<uint> LightGridList : TC_REGISTER(t, OCEAN_T_LIGHT_GRID_LIST);

// The lamps' shadows (L7, the second half): the atlases and the cache pool; VSM's page table and pool are the sun's
// t23 / t24 (ocean_surface_common.hlsli).
Texture2DArray SpotShadowAtlas : TC_REGISTER(t, OCEAN_T_SPOT_SHADOW);
Texture2DArray PointShadowAtlas : TC_REGISTER(t, OCEAN_T_POINT_SHADOW);
Texture2DArray LocalShadowPool : TC_REGISTER(t, OCEAN_T_LOCAL_SHADOW_POOL);
#include "local_shadow_bias.hlsli"
#include "local_shadow_filter.hlsli"
#define LLS_SHADOW_SAMPLER ShadowCompareSampler
#define LLS_LINEAR_SAMPLER LinearClampSampler
#define LLS_VSM_PARAMS gGlassView.vsmParams
#define LLS_CAM_POS gGlassView.camPosSky.xyz
#define LLS_SPOT_SHADOW_INFO gGlassView.spotShadowInfo
#include "local_light_shadow.hlsli"

// What the lamps give a water pixel, summed over them: the glint (the sun's specular term's units, before
// specularParams.x), the light into the body (the illuminance x BodyEntry -- the deep scatter's waterLight), the same x N.L
// (the diffuse line's directional part), the light through a crest (the illuminance x the sun's lobe at the lamp's
// direction, before the tint -- SubsurfaceScattering) and the foam's (the illuminance x the wrap 0.2 + 0.8 N.L).
struct OceanLampLight
{
    float3 glint;
    float3 body;
    float3 bodyDiffuse;
    float3 subsurface;
    float3 foam;
};

// One lamp: L toward it, E its illuminance at the point (0 out of its reach or cone, L then (0, 0, 1)).
void OceanAddLamp(float3 L, float3 E, const LightingInput li, float glintRoughness, float3 foamNormal,
                  const OceanSubsurface sss, inout OceanLampLight s)
{
    // Out of reach, or below the water here: a lamp lights nothing of the surface's top from under it.
    if (!(L.y > 0.0f))
    {
        return;
    }
    BRDFInput brdf;
    brdf.albedo = 0.02f.xxx; // water's F0, through the metal path (OceanSunSpecular)
    brdf.metal = 1.0f;
    brdf.rough = glintRoughness;
    brdf.N = li.normal;
    brdf.V = li.viewDir;
    brdf.L = L;
    const BRDFResult r = EvalBRDF(brdf);
    s.glint += r.specBRDF * r.NdotL * E;
    // Into the body as the sun: the deep-scatter line by the irradiance on the mean surface (BodyEntry carries the
    // cosine), the diffuse line by its own N.L and the surface's share.
    s.body += E * BodyEntry(L.y);
    s.bodyDiffuse += E * (SurfaceEntry(L.y) * saturate(dot(li.normal, L)));
    s.subsurface += E * (sss.shape * OceanSubsurfaceLobe(L, li, sss.exponent));
    s.foam += E * (0.2f + 0.8f * saturate(dot(foamNormal, L)));
}

// The shadow is read only for a lamp that reaches the point from above (L.y > 0: RtEval* leaves L at (0, 0, 1) out of
// reach) and has a slot this frame.
void OceanAddPointLamp(uint index, const LightingInput li, float glintRoughness, float3 foamNormal, const OceanSubsurface sss,
                       inout OceanLampLight s)
{
    float3 L;
    float dist;
    const PointLightData light = PointLights[index];
    float3 E = RtEvalPointLight(light, li.lampPos, L, dist);
    [branch] if (lampParams.y > 0.0f && L.y > 0.0f && light.shadowParams.x >= 0.0f)
    {
        E *= PointShadowFactor(light, li.lampPos, li.normal, li.normal);
    }
    OceanAddLamp(L, E, li, glintRoughness, foamNormal, sss, s);
}

void OceanAddSpotLamp(uint index, const LightingInput li, float glintRoughness, float3 foamNormal, const OceanSubsurface sss,
                      inout OceanLampLight s)
{
    float3 L;
    float dist;
    const SpotLightData light = SpotLights[index];
    float3 E = RtEvalSpotLight(light, li.lampPos, L, dist);
    [branch] if (lampParams.y > 0.0f && L.y > 0.0f && light.shadowParams.y >= 0.0f)
    {
        E *= SampleSpotShadow(light, li.lampPos, li.normal, li.normal, saturate(dot(li.normal, L)));
    }
    OceanAddLamp(L, E, li, glintRoughness, foamNormal, sss, s);
}

OceanLampLight OceanLamps(const LightingInput li, float glintRoughness, float3 foamNormal, const OceanSubsurface sss)
{
    OceanLampLight s = (OceanLampLight)0;
    [branch] if (lampParams.x <= 0.0f)
    {
        return s;
    }
    [branch] if (LightGridIsOneCell())
    {
        for (uint pa = 0u; pa < lgCounts.x; ++pa)
        {
            OceanAddPointLamp(pa, li, glintRoughness, foamNormal, sss, s);
        }
        for (uint sa = 0u; sa < lgCounts.y; ++sa)
        {
            OceanAddSpotLamp(sa, li, glintRoughness, foamNormal, sss, s);
        }
    }
    else
    {
        const LightGridCell cell =
            LightGridReadCell(LightGridHeaders[LightGridCellIndex(li.pixel, LightGridViewDepth(li.deviceZ))]);
        for (uint pk = 0u; pk < cell.points; ++pk)
        {
            OceanAddPointLamp(LightGridPointAt(LightGridList, cell, pk), li, glintRoughness, foamNormal, sss, s);
        }
        for (uint sk = 0u; sk < cell.spots; ++sk)
        {
            OceanAddSpotLamp(LightGridSpotAt(LightGridList, cell, sk), li, glintRoughness, foamNormal, sss, s);
        }
    }
    return s;
}

#endif // OCEAN_LAMPS_HLSLI
