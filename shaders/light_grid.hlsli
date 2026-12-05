// The light grid's reader (docs/light_grid_plan.md): which cell a pixel at a depth is in, what its header says, the
// lamps of its list -- and the cell's box, which the build tests the lamps against. One function a question, so the
// build, the verify pass and every consumer find a cell the same way.
//
// The including file declares the grid's constants first: its own `cbuffer ... { LIGHT_GRID_FIELDS };` (the grid's
// passes) or LIGHT_GRID_FIELDS appended to its cbuffer (a consumer), after shared/shader_types.h and
// shared/light_grid.h. A view without a grid of its own binds the one-cell grid (lgGrid = 1, 1, 1; its header
// LIGHT_GRID_WALK_ALL): a consumer asks LightGridIsOneCell and walks every lamp by lgCounts there, through the same
// body as a cell's walk.
#ifndef LIGHT_GRID_HLSLI
#define LIGHT_GRID_HLSLI

#include "froxel_common.hlsli"

// The slice of a view depth, clamped to the grid: the first slice runs from the camera, the last on past the furthest
// lamp (UE's ComputeLightGridCellCoordinate). A depth in front of the slices' start gives a negative (or NaN) slice:
// both read as 0.
uint LightGridSlice(float viewDepth)
{
    const float s = FogSliceFromDepth(lgZParams.xyz, viewDepth);
    return s > 0.0f ? (uint)min(s, (float)(lgGrid.z - 1u)) : 0u;
}

// A device depth (reverse Z) to its view depth, through the projection's z row and column (fog_common.hlsli's
// FogViewDepthFromDeviceZ, with the grid's copy of them): the verify pass's points and a reader's own fragment (glass's
// SV_Position.z) find their cell by it.
float LightGridViewDepth(float deviceZ)
{
    return (lgProjZ.y - deviceZ * lgProjZ.w) / (deviceZ * lgProjZ.z - lgProjZ.x);
}

// The cell of a pixel (its integer coordinate) at a view depth.
uint LightGridCellIndex(uint2 pixel, float viewDepth)
{
    const uint2 xy = min(pixel / lgGrid.w, lgGrid.xy - 1u);
    return (LightGridSlice(viewDepth) * lgGrid.y + xy.y) * lgGrid.x + xy.x;
}

// A cell as its header says: where its list starts and how many points and spots it holds -- or, marked
// LIGHT_GRID_WALK_ALL (its list did not fit, or the one-cell grid), every lamp.
struct LightGridCell
{
    uint start;
    uint points;
    uint spots;
    bool walkAll;
};

LightGridCell LightGridReadCell(uint2 header)
{
    LightGridCell c;
    c.walkAll = header.y == LIGHT_GRID_WALK_ALL;
    c.start = c.walkAll ? 0u : header.x;
    c.points = c.walkAll ? lgCounts.x : (header.y & 0xFFFFu);
    c.spots = c.walkAll ? lgCounts.y : (header.y >> 16);
    return c;
}

// The one-cell grid (a view without its own grid; lights.grid 0): a fact of the constants, the same for every pixel. A
// consumer walks every lamp by lgCounts there -- a loop bound and lamp loads the whole wave shares, as its loop over
// every lamp had before the grid; through a header the compiler sees them per lane (glass: +0.05 ms, L2).
bool LightGridIsOneCell()
{
    return lgGrid.x * lgGrid.y * lgGrid.z == 1u;
}

// The k-th point lamp of a cell (k < c.points) and the k-th spot (k < c.spots): an index into LightManager's buffers.
// Ascending within a type, so a consumer adds them in the order the old loop did.
uint LightGridPointAt(StructuredBuffer<uint> list, LightGridCell c, uint k)
{
    return c.walkAll ? k : list[c.start + k];
}

uint LightGridSpotAt(StructuredBuffer<uint> list, LightGridCell c, uint k)
{
    return c.walkAll ? k : list[c.start + c.points + k];
}

// The view-space box of a block of cells, `lo` to `hi` (each inclusive): their pixels' rays through the JITTERED
// projection the readers rebuild a position with, between the first slice's near depth and the last's far one, each
// widened by lgMargin.z so a pixel that rounds into the next slice still finds its lamps. The first slice starts at the
// camera. x = slope * depth is linear in both, so the box's corners are the extremes -- and a block's box holds every box
// of its cells (the build's cull of a thread group, light_grid_cs.hlsl).
void LightGridRangeBox(uint3 lo, uint3 hi, out float3 boxMin, out float3 boxMax)
{
    const float2 px0 = float2(lo.xy * lgGrid.w);
    const float2 px1 = min(float2((hi.xy + 1u) * lgGrid.w), lgScreen.xy);
    // NDC: x to the right, y up -- a pixel row grows down.
    const float2 ndcLo = float2(px0.x * lgScreen.z * 2.0f - 1.0f, 1.0f - px1.y * lgScreen.w * 2.0f);
    const float2 ndcHi = float2(px1.x * lgScreen.z * 2.0f - 1.0f, 1.0f - px0.y * lgScreen.w * 2.0f);
    const float2 slopeLo = (ndcLo - lgProj.zw) / lgProj.xy;
    const float2 slopeHi = (ndcHi - lgProj.zw) / lgProj.xy;
    const float nearDepth = lo.z == 0u ? 0.0f : FogDepthFromSlice(lgZParams.xyz, (float)lo.z) * (1.0f - lgMargin.z);
    const float farDepth = FogDepthFromSlice(lgZParams.xyz, (float)(hi.z + 1u)) * (1.0f + lgMargin.z);
    boxMin = float3(min(slopeLo * nearDepth, slopeLo * farDepth), nearDepth);
    boxMax = float3(max(slopeHi * nearDepth, slopeHi * farDepth), farDepth);
}

// The view-space box of one cell (the block of one).
void LightGridCellBox(uint3 cell, out float3 boxMin, out float3 boxMax)
{
    LightGridRangeBox(cell, cell, boxMin, boxMax);
}

// Does a lamp's reach (a sphere about its view-space centre) touch a box? With the fog masks' margin, r x 1.001 + 1 mm
// (fog_scatter_cs.hlsl FogSphereTouchesTile): a lamp exactly on a cell's face lands in both cells. A lamp switched off
// (reach 0: by day, occluded, before it comes on) touches nothing.
bool LightGridTouches(float3 boxMin, float3 boxMax, float3 centerView, float reach)
{
    if (!(reach > 0.0f)) { return false; }
    const float r = reach * lgMargin.x + lgMargin.y;
    const float3 d = max(max(boxMin - centerView, centerView - boxMax), 0.0f);
    return dot(d, d) < r * r;
}

#endif
