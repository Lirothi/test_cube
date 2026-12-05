// The light grid read back on the screen (docs/light_grid_plan.md §3, step L1): two passes over the render's pixels,
// one entry point each (LIGHT_GRID_READ_PASS -- their tables both start at t0 / u0).
//
// CSVerify (lights.gridVerify, Main_LightGridVerify): every pixel at the frame's depth and at five more depths along its
// ray -- three across the slices and two a hair either side of a slice's boundary, moving with the pixel and the frame
// -- walks EVERY lamp with the consumers' own strict test (distance < reach, in world space, as RtEvalPointLight /
// RtEvalSpotLight do) and looks each lamp it finds up in the list of the cell light_grid.hlsli gives that point. A lamp
// that reaches the point but is not in its cell's list is a miss: counted (LIGHT_GRID_COUNTER_MISS_SCREEN), the first
// one's pixel, cell, lamp and depth kept for the log. Integer counts, one frame, one set of inputs: no noise.
//
// CSHeatMap (lights.gridDebug, Main_LightGridDebug; UE's r.Forward.LightGridDebug): the lamps of the pixel's cell at its
// depth (1), or of the most crowded cell of its column (2), as a colour over the lit frame -- blue for one lamp to red at
// lgMargin.w, magenta for a cell marked LIGHT_GRID_WALK_ALL; the cells' edges darkened.
#pragma pack_matrix(row_major)
#include "utils.hlsli"
#include "rt_lights.hlsli" // PointLightData / SpotLightData: LightManager's buffers
#include "shared/shader_types.h"
#include "shared/light_grid.h"

cbuffer LightGridCB : register(b0)
{
    LIGHT_GRID_FIELDS
};
#include "light_grid.hlsli"

#ifndef LIGHT_GRID_READ_PASS
#define LIGHT_GRID_READ_PASS 0
#endif

#if LIGHT_GRID_READ_PASS == 0
// ---- CSVerify ------------------------------------------------------------------------------------------------------

#define LIGHT_GRID_VERIFY_RS \
    "CBV(b0)," \
    "DescriptorTable(SRV(t0, numDescriptors=5, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))," \
    "DescriptorTable(UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))"

Texture2D<float> Depth : register(t0);
StructuredBuffer<PointLightData> PointLights : register(t1);
StructuredBuffer<SpotLightData> SpotLights : register(t2);
StructuredBuffer<uint2> CellHeaders : register(t3);
StructuredBuffer<uint> CellLights : register(t4);
RWByteAddressBuffer Counters : register(u0);

groupshared uint gsPoints;
groupshared uint gsHits;

// Is the lamp in the cell's list? `spot` picks the half of the list; both halves ascend, so the walk stops past it.
bool InCell(LightGridCell c, uint index, bool spot)
{
    if (c.walkAll) { return true; }
    const uint first = c.start + (spot ? c.points : 0u);
    const uint count = spot ? c.spots : c.points;
    for (uint k = 0u; k < count; ++k)
    {
        const uint v = CellLights[first + k];
        if (v == index) { return true; }
        if (v > index) { return false; }
    }
    return false;
}

void Miss(uint2 pixel, uint cellIndex, uint lampId, float depth)
{
    uint before;
    Counters.InterlockedAdd(LIGHT_GRID_COUNTER_MISS_SCREEN * 4u, 1u, before);
    if (before == 0u)
    {
        Counters.Store4(LIGHT_GRID_COUNTER_FIRST_MISS * 4u, uint4(pixel.x | (pixel.y << 16), cellIndex, lampId, asuint(depth)));
    }
}

// One point: every lamp that reaches it must be in its cell. Returns the lamps that reach it.
uint VerifyPoint(uint2 pixel, float2 slope, float depth)
{
    const float3 world = mul(float4(slope * depth, depth, 1.0f), lgInvView).xyz;
    const uint cellIndex = LightGridCellIndex(pixel, depth);
    const LightGridCell c = LightGridReadCell(CellHeaders[cellIndex]);
    uint hits = 0u;
    for (uint i = 0u; i < lgCounts.x; ++i)
    {
        const PointLightData l = PointLights[i];
        if (l.radius > 0.0f && length(l.position - world) < l.radius)
        {
            ++hits;
            if (!InCell(c, i, false)) { Miss(pixel, cellIndex, i, depth); }
        }
    }
    for (uint j = 0u; j < lgCounts.y; ++j)
    {
        const float4 pr = SpotLights[j].positionRange;
        if (pr.w > 0.0f && length(pr.xyz - world) < pr.w)
        {
            ++hits;
            if (!InCell(c, j, true)) { Miss(pixel, cellIndex, lgCounts.x + j, depth); }
        }
    }
    return hits;
}

uint Hash(uint2 p, uint frame)
{
    uint h = p.x * 0x8da6b343u ^ p.y * 0xd8163841u ^ frame * 0xcb1ab31fu;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return h;
}

[numthreads(8, 8, 1)]
[RootSignature(LIGHT_GRID_VERIFY_RS)]
void CSVerify(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0u) { gsPoints = 0u; gsHits = 0u; }
    GroupMemoryBarrierWithGroupSync();

    uint points = 0u;
    uint hits = 0u;
    if (id.x < (uint)lgScreen.x && id.y < (uint)lgScreen.y)
    {
        const float2 ndc = float2((id.x + 0.5f) * lgScreen.z * 2.0f - 1.0f, 1.0f - (id.y + 0.5f) * lgScreen.w * 2.0f);
        const float2 slope = (ndc - lgProj.zw) / lgProj.xy;
        const float deviceZ = Depth[id.xy];
        if (deviceZ > 0.0f) // not the sky
        {
            hits += VerifyPoint(id.xy, slope, LightGridViewDepth(deviceZ));
            ++points;
        }
        const uint h = Hash(id.xy, lgSelfTest.z);
        const float third = (float)lgGrid.z / 3.0f;
        for (uint k = 0u; k < 3u; ++k)
        {
            const float slice = (k + (float)((h >> (k * 8u)) & 0xFFu) / 256.0f) * third;
            hits += VerifyPoint(id.xy, slope, FogDepthFromSlice(lgZParams.xyz, slice));
            ++points;
        }
        // A slice's boundary, a millionth either side: where rounding puts a pixel into the next slice.
        const float boundary = FogDepthFromSlice(lgZParams.xyz, (float)(1u + (h >> 24) % max(lgGrid.z - 1u, 1u)));
        hits += VerifyPoint(id.xy, slope, boundary * (1.0f - 1.0e-6f));
        hits += VerifyPoint(id.xy, slope, boundary * (1.0f + 1.0e-6f));
        points += 2u;
    }
    uint unused;
    InterlockedAdd(gsPoints, points, unused);
    InterlockedAdd(gsHits, hits, unused);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u)
    {
        Counters.InterlockedAdd(LIGHT_GRID_COUNTER_VERIFY_POINTS * 4u, gsPoints, unused);
        Counters.InterlockedAdd(LIGHT_GRID_COUNTER_VERIFY_HITS * 4u, gsHits, unused);
    }
}

#else
// ---- CSHeatMap -----------------------------------------------------------------------------------------------------

#define LIGHT_GRID_HEAT_RS \
    "CBV(b0)," \
    "DescriptorTable(SRV(t0, numDescriptors=2, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))," \
    "DescriptorTable(UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))"

Texture2D<float> Depth : register(t0);
StructuredBuffer<uint2> CellHeaders : register(t1);
RWTexture2D<float4> SceneColor : register(u0);

// Blue (one lamp) -> cyan -> green -> yellow -> red (lgMargin.w lamps and more).
float3 HeatColor(float t)
{
    t = saturate(t);
    const float3 c0 = float3(0.0f, 0.2f, 1.0f);
    const float3 c1 = float3(0.0f, 1.0f, 1.0f);
    const float3 c2 = float3(0.0f, 1.0f, 0.0f);
    const float3 c3 = float3(1.0f, 1.0f, 0.0f);
    const float3 c4 = float3(1.0f, 0.0f, 0.0f);
    const float s = t * 4.0f;
    if (s < 1.0f) { return lerp(c0, c1, s); }
    if (s < 2.0f) { return lerp(c1, c2, s - 1.0f); }
    if (s < 3.0f) { return lerp(c2, c3, s - 2.0f); }
    return lerp(c3, c4, s - 3.0f);
}

[numthreads(8, 8, 1)]
[RootSignature(LIGHT_GRID_HEAT_RS)]
void CSHeatMap(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)lgScreen.x || id.y >= (uint)lgScreen.y) { return; }
    const float deviceZ = Depth[id.xy];
    uint lamps = 0u;
    bool walkAll = false;
    if (lgCounts.w == 1u && deviceZ > 0.0f)
    {
        const LightGridCell c = LightGridReadCell(CellHeaders[LightGridCellIndex(id.xy, LightGridViewDepth(deviceZ))]);
        walkAll = c.walkAll;
        lamps = c.points + c.spots;
    }
    else
    {
        // The column's most crowded cell (and the sky's pixels in mode 1: their column, as UE draws them).
        const uint2 xy = min(id.xy / lgGrid.w, lgGrid.xy - 1u);
        for (uint z = 0u; z < lgGrid.z; ++z)
        {
            const LightGridCell c = LightGridReadCell(CellHeaders[(z * lgGrid.y + xy.y) * lgGrid.x + xy.x]);
            walkAll = walkAll || c.walkAll;
            lamps = max(lamps, c.points + c.spots);
        }
    }
    const bool edge = any(id.xy % lgGrid.w == 0u);
    if (lamps == 0u && !walkAll && !edge) { return; }
    float4 scene = SceneColor[id.xy];
    if (lamps > 0u || walkAll)
    {
        // Display-referred: scaled by what the tonemap still applies (lgDebug.x, the selection outline's rule).
        const float3 heat = walkAll ? float3(1.0f, 0.0f, 1.0f) : HeatColor((float)(lamps - 1u) / max(lgMargin.w - 1.0f, 1.0f));
        scene.rgb = lerp(scene.rgb, heat * lgDebug.x, 0.55f);
    }
    if (edge) { scene.rgb *= 0.6f; }
    SceneColor[id.xy] = scene;
}
#endif
