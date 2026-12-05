// A lamp's shadow at a point, for the forward draws -- glass (glass.hlsl) and the water (ocean_lamps.hlsli, L7 of
// docs/light_grid_plan.md): the point light's cube and the spot's map, in VSM from the page pool, otherwise from the
// atlases or the local shadow cache's pool, with the light passes' biases and filters (pointlight_cs.hlsl /
// spotlight_cs.hlsl; local_shadow_bias.hlsli, local_shadow_filter.hlsli). Moved out of glass.hlsl unchanged.
//
// The includer declares first: PointLightData / SpotLightData (LightManager's layout, rt_lights.hlsli's names); the
// textures SpotShadowAtlas, PointShadowAtlas, LocalShadowPool (Texture2DArray), VsmPageTable, VsmPool; and the names
// this file reads them by --
//   LLS_SHADOW_SAMPLER   the comparison sampler (SamplerComparisonState)
//   LLS_LINEAR_SAMPLER   a linear clamp sampler (the spot's tent filter)
//   LLS_VSM_PARAMS       GlassView's vsmParams (x = VSM on, y = the reference distance)
//   LLS_CAM_POS          the camera's position (float3)
//   LLS_SPOT_SHADOW_INFO GlassView's spotShadowInfo (zw = 1 / the spot atlas's size)
// vsm_sample.hlsli, local_shadow_bias.hlsli and local_shadow_filter.hlsli come before it.
#ifndef LOCAL_LIGHT_SHADOW_HLSLI
#define LOCAL_LIGHT_SHADOW_HLSLI

// Omnidirectional (cube) point shadow, depth-cube approach (B3). Mirrors PointShadowFactor
// in pointlight_cs.hlsl: normal-offset receiver, WORLD-space depth bias subtracted from the
// compare distance before projecting to the standard-projection depth (render is
// PerspectiveFovLH(90,1,near,far), LESS_EQUAL, clear 1.0 = far), then SampleCmpLevelZero on
// the light's face (PointShadowCubeUV, plan S4). 1 = lit, 0 = shadowed. The bias is local_shadow_bias.hlsli's.
static const float kPointPcfRadius  = 0.015f; // PCF disk radius as a fraction of the light distance
static const float3 kPointPcfOffsets[8] = {
    float3( 1,  1,  1), float3( 1, -1,  1), float3(-1, -1,  1), float3(-1,  1,  1),
    float3( 1,  1, -1), float3( 1, -1, -1), float3(-1, -1, -1), float3(-1,  1, -1)
};
// `Ng` = the vertex normal (no normal map) -- the texel bias's push, as the light passes' geometric normal.
float PointShadowFactorMap(PointLightData Ld, float3 P, float3 N, float3 Ng)
{
    if (Ld.shadowParams.x < 0.0f) { return 1.0f; }
    float3 Poff = P + N * ((Ld.shadowFade.w > 0.0f) ? 0.0f : PointShadowNormalOffset(Ld.shadowParams)); // the old bias only
    // Rung 2 / Step 21: sample the VSM page pool (matches pointlight_cs.hlsl's VSM branch).
    if (LLS_VSM_PARAMS.x != 0.0f)
    {
        // The push toward the light the atlas path compares at (local_shadow_bias.hlsli), as metres here.
        float3 toLight = Ld.position - Poff;
        const float dist = length(toLight);
        Poff += (toLight / max(dist, 1e-4f)) * (dist - PointShadowCompareDistance(dist, Ld.shadowParams, Ld.volumetric.y, 1.0f));
        return VsmPointShadow((uint)Ld.shadowParams4.z, Poff, Ld.position, Ld.shadowParams.z, // S9e: its first VSM view
                              Ld.shadowParams.w, LLS_CAM_POS, LLS_VSM_PARAMS.y, 0.0f,
                              VsmPageTable, VsmPool, LLS_SHADOW_SAMPLER);
    }
    // The TEXEL bias, as pointlight_cs.hlsl's (local_shadow_bias.hlsli): the receiver moves, the compare carries none.
    if (Ld.shadowFade.w > 0.0f)
    {
        const float3 d0 = P - Ld.position;
        const float texelWorld = 2.0f * max(abs(d0.x), max(abs(d0.y), abs(d0.z))) * Ld.shadowFade.z;
        Poff = LocalShadowTexelOffset(P, Ng, normalize(Ld.position - P), texelWorld, Ld.shadowFade.w, Ld.volumetric.y);
    }
    float3 d = Poff - Ld.position;
    float m = max(abs(d.x), max(abs(d.y), abs(d.z)));
    float nearP = Ld.shadowParams.z;
    float farP = max(Ld.shadowParams.w, nearP + 1e-3f);
    const float NoL = dot(N, normalize(Ld.position - P));
    // Plan S9: the light's 3f x 2f block of an atlas page (as pointlight_cs.hlsl's); a page texel = one face / res.
    const float4 block = Ld.shadowAtlas;
    const bool fromPool = Ld.shadowFade.y < 0.0f; // plan S7: its block in the cache pool (LocalShadowPool)
    const float page = fromPool ? -Ld.shadowFade.y - 1.0f : Ld.shadowFade.y;
    const float2 texel = block.zw * Ld.shadowFade.z;
    // Plan S8 (unblocked by S4, which put the light's resolution in its own data): pointlight_cs's filter, UE's 29-tap
    // disc, sharpened and squared -- glass no longer shades a point shadow its own way.
    if (Ld.volumetric.w != 0.0f && (Ld.shadowParams.y < 0.0f || Ld.shadowFade.w > 0.0f))
    {
        float s;
        [branch]
        if (fromPool)
        {
            s = PointShadowDisc29(LocalShadowPool, LLS_SHADOW_SAMPLER, d, m, Ld.shadowParams, Ld.volumetric.y, NoL, Ld.shadowFade.z,
                                  block, page, texel, Ld.shadowParams4.y);
        }
        else
        {
            s = PointShadowDisc29(PointShadowAtlas, LLS_SHADOW_SAMPLER, d, m, Ld.shadowParams, Ld.volumetric.y, NoL, Ld.shadowFade.z,
                                  block, page, texel, Ld.shadowParams4.y);
        }
        return LocalShadowFinish(s, Ld.volumetric.z);
    }
    float mBiased = PointShadowCompareDistance(m, Ld.shadowParams, Ld.volumetric.y, NoL);
    float zc = PointShadowCompareDepth(mBiased, nearP, farP, Ld.shadowParams4.y); // plan S4
    // PCF: 8 cube taps, offset scaled by m for a ~constant world-space footprint (the old filter,
    // shadow.localFilterUe:0).
    float radius = m * kPointPcfRadius;
    float shadow = 0.0f;
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        float3 sd = d + kPointPcfOffsets[i] * radius;
        const float3 tap = PointShadowCubeUV(sd, block, page, texel);
        shadow += fromPool ? LocalShadowPool.SampleCmpLevelZero(LLS_SHADOW_SAMPLER, tap, zc)
                           : PointShadowAtlas.SampleCmpLevelZero(LLS_SHADOW_SAMPLER, tap, zc);
    }
    return shadow * 0.125f;
}

// Plan S3: UE's shadow fade, as pointlight_cs.hlsl's.
float PointShadowFactor(PointLightData Ld, float3 P, float3 N, float3 Ng)
{
    return lerp(1.0f, PointShadowFactorMap(Ld, P, N, Ng), Ld.shadowFade.x);
}

float ShadowPCF3x3Array(Texture2DArray atlas, float3 uvw, float depth, float2 texel)
{
    float s = 0.0f;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            float2 offset = float2(x, y) * texel;
            s += atlas.SampleCmpLevelZero(LLS_SHADOW_SAMPLER, float3(uvw.xy + offset, uvw.z), depth);
        }
    }
    return s / 9.0f;
}

float SampleSpotShadowMap(const SpotLightData light, float3 P, float3 N, float3 Ng, float NdotL)
{
    // shadowParams.y < 0 => this spot has no shadow slot this frame (unshadowed).
    if (light.shadowParams.y < 0.0f)
    {
        return 1.0f;
    }

    // The TEXEL bias as spotlight_cs.hlsl's (shadowParams2.w > 0: .w = normal texels, .x = push texels).
    const bool texelBias = light.shadowParams2.w > 0.0f;
    float normalBias = texelBias ? 0.0f : light.shadowParams2.x;
    float depthBias = light.shadowParams.w;
    float3 Poff = P + N * normalBias;

    // Rung 2 / Step 21: sample the VSM page pool (matches spotlight_cs.hlsl's VSM branch).
    if (LLS_VSM_PARAMS.x != 0.0f)
    {
        const uint view = (uint)light.shadowParams4.z; // plan S9e: the light's VSM view
        return VsmSpotShadow(view, light.viewProj, Poff, LLS_CAM_POS, LLS_VSM_PARAMS.y, depthBias,
                             VsmPageTable, VsmPool, LLS_SHADOW_SAMPLER);
    }

    float texelWorld = 0.0f;
    if (texelBias)
    {
        const float cosOuter = max(light.directionCosOuter.w, 1e-3f);
        const float tanOuter = sqrt(saturate(1.0f - cosOuter * cosOuter)) / cosOuter;
        const float res = max(light.shadowAtlas.z / max(LLS_SPOT_SHADOW_INFO.z, 1e-9f), 1.0f);
        texelWorld = 2.0f * max(mul(float4(P, 1.0f), light.viewProj).w, 0.0f) * tanOuter / res;
        Poff = LocalShadowTexelOffset(P, Ng, normalize(light.positionRange.xyz - P), texelWorld,
                                      light.shadowParams2.w, light.shadowParams2.x);
    }

    float4 clip = mul(float4(Poff, 1.0f), light.viewProj);
    float3 ndc = clip.xyz / max(clip.w, 1e-6f);
    float2 uv = ndc.xy * float2(0.5f, -0.5f) + float2(0.5f, 0.5f);
    const float linearInvRange = light.shadowParams4.y; // plan S4: the atlas's encoding, as spotlight_cs.hlsl's
    float depth = SpotReceiverDepth(clip, light.shadowParams3.x, linearInvRange);
    if (any(uv < 0.0f) || any(uv > 1.0f) || depth <= 0.0f || depth >= 1.0f)
    {
        return 1.0f;
    }

    float2 texel = LLS_SPOT_SHADOW_INFO.zw;
    uv = LocalShadowAtlasUV(uv, light.shadowAtlas.xy, light.shadowAtlas.zz, texel, 3.0f); // plan S9: its square of a page
    const bool fromPool = light.shadowAtlas.w < 0.0f; // plan S7: its picture in the cache pool (LocalShadowPool)
    const float page = fromPool ? -light.shadowAtlas.w - 1.0f : light.shadowAtlas.w;
    float3 uvw = float3(uv, page);
    if (light.shadowParams3.w != 0.0f) // plan S2: the spot pass's own filter (local_shadow_filter.hlsli)
    {
        const float n = light.shadowParams3.x;
        const float f = max(light.positionRange.w, n + 0.1f);
        const float ts = (texelBias ? 1.0f / max(kSpotRampTexels * texelWorld, 1e-4f) : light.shadowParams3.y)
                       * lerp(0.5f, 1.0f, saturate(dot(N, normalize(light.positionRange.xyz - P))));
        float s;
        [branch]
        if (fromPool)
        {
            s = SpotShadowTent6x6(LocalShadowPool, LLS_LINEAR_SAMPLER, uv, page, clip.w, ts, n, f, 1.0f / texel, texel, linearInvRange);
        }
        else
        {
            s = SpotShadowTent6x6(SpotShadowAtlas, LLS_LINEAR_SAMPLER, uv, page, clip.w, ts, n, f, 1.0f / texel, texel, linearInvRange);
        }
        return LocalShadowFinish(s, light.shadowParams3.z);
    }
    [branch]
    if (fromPool) { return ShadowPCF3x3Array(LocalShadowPool, uvw, depth - depthBias, texel); }
    return ShadowPCF3x3Array(SpotShadowAtlas, uvw, depth - depthBias, texel);
}

// Plan S3: UE's shadow fade, as spotlight_cs.hlsl's.
float SampleSpotShadow(const SpotLightData light, float3 P, float3 N, float3 Ng, float NdotL)
{
    return lerp(1.0f, SampleSpotShadowMap(light, P, N, Ng, NdotL), light.shadowParams2.z);
}

#endif // LOCAL_LIGHT_SHADOW_HLSLI
