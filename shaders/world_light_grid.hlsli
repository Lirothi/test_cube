// The world light grid's reader (docs/light_grid_plan.md, L8; shared/world_light_grid.h): which cell a world point is
// in, the lamps of its list, the verify walk that looks every lamp reaching the point up in that list, and the debug
// view's colour. One function a question, so the consumers -- the RT reflection trace and the glass reflections
// (rt_reflect_common.hlsli), the GI probe trace (ddgi_trace_cs.hlsl) -- and the RT debug view find a cell the same way,
// and the same way the CPU that built it does (rendering/lighting/WorldLightGrid.cpp, CellOf).
//
// The including file declares WORLD_LIGHT_GRID_FIELDS in its cbuffer (after shared/shader_types.h and
// shared/world_light_grid.h) and includes rt_lights.hlsli. A consumer asks WorldLightGridWalksAll() first -- a fact of
// the constants, the same for every lane -- and walks every lamp by its own counts there, the loop it had before the
// grid: through a header the compiler would see the bound per lane (L2: glass +0.05 ms).
#ifndef WORLD_LIGHT_GRID_HLSLI
#define WORLD_LIGHT_GRID_HLSLI

struct WorldLightGridCell
{
    uint start;  // the first entry of its list
    uint points; // its point lamps (the list's first run), then
    uint spots;  // its spots
};

// No grid this frame (lights.worldGrid 0, or none for the lamps the consumer walks): walk every lamp.
bool WorldLightGridWalksAll()
{
    return wlgGrid.z != 0u;
}

// The box holds the point, on every axis (a NaN point is outside: no lamp reaches it either).
bool WorldLightGridInBox(float3 p)
{
    return all(p >= wlgBoxMin.xyz) && all(p <= wlgBoxMax.xyz);
}

// The column of a point in the box: (x, z) -- the float arithmetic the CPU's build uses, clamped to the last cell.
uint2 WorldLightGridColumn(float3 p)
{
    return min(uint2((p.xz - wlgBoxMin.xz) * wlgBoxMax.w), wlgGrid.xy - 1u);
}

// A point's cell: an empty one outside the box -- no lamp reaches there.
WorldLightGridCell WorldLightGridCellAt(float3 p)
{
    WorldLightGridCell c;
    c.start = 0u;
    c.points = 0u;
    c.spots = 0u;
    if (!WorldLightGridInBox(p)) { return c; }
    StructuredBuffer<uint2> headers = ResourceDescriptorHeap[wlgIndex.x];
    const uint2 xz = WorldLightGridColumn(p);
    const uint2 h = headers[xz.y * wlgGrid.x + xz.x];
    c.start = h.x;
    c.points = h.y & 0xFFFFu;
    c.spots = h.y >> 16;
    return c;
}

// The k-th point lamp of a cell (k < c.points) and the k-th spot (k < c.spots): an index into LightManager's buffers,
// ascending within a type -- a consumer adds them in the order its walk over every lamp did.
uint WorldLightGridPointAt(WorldLightGridCell c, uint k)
{
    StructuredBuffer<uint> list = ResourceDescriptorHeap[wlgIndex.y];
    return list[c.start + k];
}

uint WorldLightGridSpotAt(WorldLightGridCell c, uint k)
{
    StructuredBuffer<uint> list = ResourceDescriptorHeap[wlgIndex.y];
    return list[c.start + c.points + k];
}

// Does a run of the list (ascending) hold lamp `id`: a binary search.
bool WorldLightGridRunHolds(uint first, uint count, uint id)
{
    StructuredBuffer<uint> list = ResourceDescriptorHeap[wlgIndex.y];
    uint lo = 0u;
    uint hi = count;
    while (lo < hi)
    {
        const uint mid = (lo + hi) >> 1;
        const uint v = list[first + mid];
        if (v == id) { return true; }
        if (v < id) { lo = mid + 1u; } else { hi = mid; }
    }
    return false;
}

void WorldLightGridCountMiss(RWByteAddressBuffer counters, uint lamp, float3 p)
{
    uint before;
    counters.InterlockedAdd(WORLD_LIGHT_GRID_COUNTER_MISSES * 4u, 1u, before);
    if (before == 0u)
    {
        counters.Store4(WORLD_LIGHT_GRID_COUNTER_FIRST_MISS * 4u, uint4(lamp, asuint(p.x), asuint(p.y), asuint(p.z)));
    }
}

// lights.gridVerify (wlgGrid.w): every lamp that reaches `p` by the consumer's own test (RtPointInReach /
// RtSpotInReach, the tests RtEval* open with) looked up in `c`, the cell the consumer walked; one missing is a miss into
// the consumer's counters. The points and the hits are added a wave at a time.
void WorldLightGridVerify(WorldLightGridCell c, float3 p, StructuredBuffer<PointLightData> points, uint pointCount,
                          StructuredBuffer<SpotLightData> spots, uint spotCount)
{
    RWByteAddressBuffer counters = ResourceDescriptorHeap[wlgIndex.z];
    uint hits = 0u;
    for (uint i = 0u; i < pointCount; ++i)
    {
        float d;
        if (!RtPointInReach(points[i], p, d)) { continue; }
        ++hits;
        if (!WorldLightGridRunHolds(c.start, c.points, i)) { WorldLightGridCountMiss(counters, i, p); }
    }
    for (uint j = 0u; j < spotCount; ++j)
    {
        float d;
        if (!RtSpotInReach(spots[j], p, d)) { continue; }
        ++hits;
        if (!WorldLightGridRunHolds(c.start + c.points, c.spots, j))
        {
            WorldLightGridCountMiss(counters, j | WORLD_LIGHT_GRID_SPOT_BIT, p);
        }
    }
    const uint wavePoints = WaveActiveCountBits(true);
    const uint waveHits = WaveActiveSum(hits);
    if (WaveIsFirstLane())
    {
        counters.InterlockedAdd(WORLD_LIGHT_GRID_COUNTER_POINTS * 4u, wavePoints);
        counters.InterlockedAdd(WORLD_LIGHT_GRID_COUNTER_HITS * 4u, waveHits);
    }
}

// lights.worldGridDebug: a point's cell as a colour (UE's light grid Visualize) -- blue one lamp, red 16 or more, a
// darker shade every other cell (the cells' edges); dark grey a cell of the box with no lamp, black outside the box,
// magenta no grid (every lamp walked).
float3 WorldLightGridHeat(float3 p)
{
    if (WorldLightGridWalksAll()) { return float3(1.0f, 0.0f, 1.0f); }
    if (!WorldLightGridInBox(p)) { return float3(0.0f, 0.0f, 0.0f); }
    const WorldLightGridCell c = WorldLightGridCellAt(p);
    const uint2 xz = WorldLightGridColumn(p);
    const float shade = ((xz.x + xz.y) & 1u) != 0u ? 0.7f : 1.0f;
    const uint n = c.points + c.spots;
    if (n == 0u) { return float3(0.08f, 0.08f, 0.08f) * shade; }
    const float t = saturate((float(n) - 1.0f) / 15.0f);
    return lerp(float3(0.0f, 0.25f, 1.0f), float3(1.0f, 0.0f, 0.0f), t) * shade;
}

#endif
