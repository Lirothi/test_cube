// The light grid's build (docs/light_grid_plan.md, step L1): UE's LightGridInjection without its linked list -- a thread a
// cell, two walks over the lamps. The first counts the lamps whose reach touches the cell's box (light_grid.hlsli
// LightGridCellBox / LightGridTouches), takes that many entries of the list at once from the shared counter, and the
// second writes their indices: the points, then the spots, each ascending -- the order a consumer's old loop added them
// in. No limit a cell, one budget for the frame: a cell whose list does not fit is marked LIGHT_GRID_WALK_ALL (its
// readers walk every lamp) and counted.
//
// Cost: the lamps are read and moved into view space once a thread group (64 cells), a chunk at a time, and only those
// touching the group's block reach the cells' tests (LoadChunk) -- a thread reading every lamp itself cost 0.10 ms at
// 111 lamps and the editor's 1485 x 835 render (10 752 cells). Runs on the graphics queue at the frame's start
// (Main_LightGrid): it needs the camera and the lamps, not the depth.
#pragma pack_matrix(row_major)
#include "utils.hlsli"
#include "rt_lights.hlsli" // PointLightData / SpotLightData: LightManager's buffers
#include "shared/shader_types.h"
#include "shared/light_grid.h"

#define LIGHT_GRID_BUILD_RS \
    "CBV(b0)," \
    "DescriptorTable(SRV(t0, numDescriptors=2, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))," \
    "DescriptorTable(UAV(u0, numDescriptors=3, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))"

cbuffer LightGridCB : register(b0)
{
    LIGHT_GRID_FIELDS
};
#include "light_grid.hlsli"

StructuredBuffer<PointLightData> PointLights : register(t0);
StructuredBuffer<SpotLightData> SpotLights : register(t1);
RWStructuredBuffer<uint2> CellHeaders : register(u0);
RWStructuredBuffer<uint> CellLights : register(u1);
RWByteAddressBuffer Counters : register(u2); // LIGHT_GRID_COUNTER_*, zeroed by last frame's Main_LightGridCounters

// The self-test's arms (--light-grid-selftest=drop|extra): one lamp left out of every cell, or put into every cell.
bool ArmSays(uint lampId, bool touches)
{
    if (lgSelfTest.y != lampId) { return touches; }
    if (lgSelfTest.x == LIGHT_GRID_ARM_DROP) { return false; }
    if (lgSelfTest.x == LIGHT_GRID_ARM_EXTRA) { return true; }
    return touches;
}

// The lamps a group's cells walk, in groupshared memory: the lamp list (points, then spots: a lamp's id is a point's
// index, or lgCounts.x + a spot's) read a chunk of 64 at a time -- each lamp read and moved into view space once for the
// group -- and kept only if its reach touches the group's block of cells (LightGridRangeBox holds every cell's box, so
// no cell loses a lamp to it). The kept ones are packed in the list's order, so a cell's walk adds its lamps ascending.
// The cache holds 256: a block that keeps more is walked a fill at a time, and its second walk reads the lamps again.
#define LIGHT_GRID_BUILD_THREADS 64u // numthreads(8, 8, 1): one lamp of a chunk a thread
#define LIGHT_GRID_BUILD_CACHE 256u
groupshared float4 gsLamp[LIGHT_GRID_BUILD_CACHE]; // xyz view-space centre, w reach
groupshared uint gsLampId[LIGHT_GRID_BUILD_CACHE];
groupshared uint gsKeptMask[2];
groupshared uint gsKept;

float4 LampInView(uint id)
{
    if (id < lgCounts.x)
    {
        const PointLightData l = PointLights[id];
        return float4(mul(float4(l.position, 1.0f), lgView).xyz, l.radius);
    }
    const float4 pr = SpotLights[id - lgCounts.x].positionRange;
    return float4(mul(float4(pr.xyz, 1.0f), lgView).xyz, pr.w);
}

// Fills the cache from lamp `base`, a chunk at a time while a whole chunk still fits; returns where the next fill starts
// (>= the lamps' count once the list is done). Every thread of the group calls it with the same `base`: gsKept, read
// after a barrier, is the same for all, so are the loop's turns.
uint FillCache(uint base, uint gi, float3 blockMin, float3 blockMax)
{
    const uint lamps = lgCounts.x + lgCounts.y;
    GroupMemoryBarrierWithGroupSync(); // the previous fill's readers are done with it
    if (gi == 0u) { gsKept = 0u; }
    GroupMemoryBarrierWithGroupSync();
    while (base < lamps && gsKept + LIGHT_GRID_BUILD_THREADS <= LIGHT_GRID_BUILD_CACHE)
    {
        if (gi < 2u) { gsKeptMask[gi] = 0u; }
        GroupMemoryBarrierWithGroupSync();
        const uint id = base + gi;
        float4 lamp = float4(0.0f, 0.0f, 0.0f, 0.0f);
        bool keep = false;
        if (id < lamps)
        {
            lamp = LampInView(id);
            keep = ArmSays(id, LightGridTouches(blockMin, blockMax, lamp.xyz, lamp.w));
        }
        if (keep) { InterlockedOr(gsKeptMask[gi >> 5], 1u << (gi & 31u)); }
        GroupMemoryBarrierWithGroupSync();
        const uint offset = gsKept;
        const uint mask0 = gsKeptMask[0];
        const uint mask1 = gsKeptMask[1];
        if (keep)
        {
            const uint slot = offset + (gi < 32u ? countbits(mask0 & ((1u << gi) - 1u))
                                                 : countbits(mask0) + countbits(mask1 & ((1u << (gi - 32u)) - 1u)));
            gsLamp[slot] = lamp;
            gsLampId[slot] = id;
        }
        GroupMemoryBarrierWithGroupSync(); // every thread read gsKept before it grows
        if (gi == 0u) { gsKept = offset + countbits(mask0) + countbits(mask1); }
        GroupMemoryBarrierWithGroupSync();
        base += LIGHT_GRID_BUILD_THREADS;
    }
    return base;
}

// A cached lamp's test against a cell: the consumers' own (distance < reach, the margin's), the arms' word last.
bool CachedTouches(uint s, float3 boxMin, float3 boxMax, out uint lampId)
{
    const float4 l = gsLamp[s];
    lampId = gsLampId[s];
    return ArmSays(lampId, LightGridTouches(boxMin, boxMax, l.xyz, l.w));
}

[numthreads(8, 8, 1)]
[RootSignature(LIGHT_GRID_BUILD_RS)]
void CSBuild(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint gi : SV_GroupIndex)
{
    // x = the cell's column and row (x + y x cells across), y = its slice. A thread past the grid still loads its share of
    // every chunk (the barriers are the group's), it only owns no cell.
    const uint cellsXY = lgGrid.x * lgGrid.y;
    const bool live = id.x < cellsXY && id.y < lgGrid.z;
    const uint3 cell = uint3(id.x % lgGrid.x, id.x / lgGrid.x, id.y);
    const uint cellIndex = id.y * cellsXY + id.x;
    float3 boxMin, boxMax;
    LightGridCellBox(cell, boxMin, boxMax);

    // The group's block: 8 consecutive cells of a row (or the rows they wrap into, whole) by 8 slices.
    const uint firstXY = group.x * 8u;
    const uint lastXY = min(firstXY + 7u, cellsXY - 1u);
    const uint firstRow = firstXY / lgGrid.x;
    const uint lastRow = lastXY / lgGrid.x;
    const uint3 lo = uint3(firstRow == lastRow ? firstXY % lgGrid.x : 0u, firstRow, group.y * 8u);
    const uint3 hi = uint3(firstRow == lastRow ? lastXY % lgGrid.x : lgGrid.x - 1u, lastRow,
                           min(group.y * 8u + 7u, lgGrid.z - 1u));
    float3 blockMin, blockMax;
    LightGridRangeBox(lo, hi, blockMin, blockMax);

    // The first walk counts.
    const uint lamps = lgCounts.x + lgCounts.y;
    uint points = 0u;
    uint spots = 0u;
    uint fills = 0u;
    uint next = 0u;
    while (next < lamps)
    {
        next = FillCache(next, gi, blockMin, blockMax);
        ++fills;
        if (live)
        {
            for (uint s = 0u; s < gsKept; ++s)
            {
                uint lampId;
                if (CachedTouches(s, boxMin, boxMax, lampId))
                {
                    if (lampId < lgCounts.x) { ++points; } else { ++spots; }
                }
            }
        }
    }

    // The cell's entries, taken a wave at a time from the frame's one counter (a lane each would queue 10 000 atomics on
    // one address): the wave's sum once, each lane's start its prefix in it. A list past the budget walks every lamp.
    const uint n = live ? points + spots : 0u;
    const uint waveSum = WaveActiveSum(n);
    const uint waveMax = WaveActiveMax(n);
    uint waveStart = 0u;
    if (WaveIsFirstLane() && waveSum > 0u)
    {
        Counters.InterlockedAdd(LIGHT_GRID_COUNTER_ENTRIES * 4u, waveSum, waveStart);
        uint unusedMax;
        Counters.InterlockedMax(LIGHT_GRID_COUNTER_MAX_IN_CELL * 4u, waveMax, unusedMax);
    }
    const uint start = WaveReadLaneFirst(waveStart) + WavePrefixSum(n);
    const bool overflow = n > 0u && (start + n > lgCounts.z || start + n < start || points > 0xFFFFu || spots > 0xFFFFu);
    const uint waveOverflow = WaveActiveCountBits(overflow);
    if (WaveIsFirstLane() && waveOverflow > 0u)
    {
        uint unusedOverflow;
        Counters.InterlockedAdd(LIGHT_GRID_COUNTER_OVERFLOW * 4u, waveOverflow, unusedOverflow);
    }
    const bool write = n > 0u && !overflow;
    const uint2 header = overflow ? uint2(0u, LIGHT_GRID_WALK_ALL)
                                  : (write ? uint2(start, points | (spots << 16)) : uint2(0u, 0u));

    // The second walk asks the same questions of the same data, so it finds the same lamps in the same order -- points
    // first, ascending, then spots; `end` only keeps a write inside what was taken. One fill held them all (the usual
    // case): the cache still does. Otherwise every thread loads its share again.
    uint k = start;
    const uint end = start + n;
    if (fills == 1u)
    {
        if (write)
        {
            for (uint s = 0u; s < gsKept && k < end; ++s)
            {
                uint lampId;
                if (CachedTouches(s, boxMin, boxMax, lampId)) { CellLights[k++] = lampId < lgCounts.x ? lampId : lampId - lgCounts.x; }
            }
        }
    }
    else
    {
        uint next2 = 0u;
        while (next2 < lamps)
        {
            next2 = FillCache(next2, gi, blockMin, blockMax);
            if (write)
            {
                for (uint s = 0u; s < gsKept && k < end; ++s)
                {
                    uint lampId;
                    if (CachedTouches(s, boxMin, boxMax, lampId)) { CellLights[k++] = lampId < lgCounts.x ? lampId : lampId - lgCounts.x; }
                }
            }
        }
    }
    if (live) { CellHeaders[cellIndex] = header; }
}
