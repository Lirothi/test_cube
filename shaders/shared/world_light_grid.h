// The world light grid's layout ONCE (docs/light_grid_plan.md, step L8; architecture plan R5.3): the fields its consumers
// APPEND to their cbuffers -- WORLD_LIGHT_GRID_FIELDS, spelled by HLSL (rt_reflect.h's Probe, ddgi_constants.h's
// DdgiConstants, rt_debug_cs.hlsl's Probe) and by C++ (rendering/lighting/WorldLightGrid.cpp's WorldLightGridConstants,
// the consumers' mirrors) -- and the numbers both sides index by: a cell's header, the verify counters' slots. Comments
// are /* */ (a // inside a continued line would swallow the next field). Include shared/shader_types.h first. New fields
// are APPENDED.
//
// The grid is UE's ray tracing light grid (RayTracingLightCullingCommon.ush), one of its three: flat cells over XZ of
// the box of every lamp's reach (Y in the box too -- a point above or below every lamp gets an empty list without
// reading a cell), built by the CPU when the lamps change (rendering/lighting/WorldLightGrid.h) and read by the ray hits
// the screen grid cannot see: the RT reflection trace, the glass reflections, the GI probe trace
// (shaders/world_light_grid.hlsli). A cell's header is two uints: the first entry of its list; the point lamps' count
// (low 16 bits) and the spots' (high 16). The list holds uint indices into LightManager's buffers -- the points, then
// the spots, each ascending. No cell walks every lamp: past lights.worldGridMaxEntries the CPU doubles the cell. Walking
// every lamp is the whole grid's state (wlgGrid.z): lights.worldGrid 0, or no grid for this frame's lamps.
#ifndef TC_SHADERS_SHARED_WORLD_LIGHT_GRID_H
#define TC_SHADERS_SHARED_WORLD_LIGHT_GRID_H

#define WORLD_LIGHT_GRID_FIELDS \
    float4 wlgBoxMin; /* xyz the lamps' box (world, m; every reach x 1.001 + 1 mm in); w a cell's side (m) */         \
    float4 wlgBoxMax; /* xyz its far corner; w 1 / a cell's side */                                                    \
    /* x cells along X, y along Z; z 1 = walk every lamp (no grid this frame); w 1 = count the misses (gridVerify) */  \
    uint4 wlgGrid;                                                                                                     \
    /* x the cells' headers (a heap index), y the list's, z the verify counters' (a raw UAV); w the RT debug view's */ \
    /* mode (lights.worldGridDebug: 1 the lamps of the pixel's cell, 2 of its reflection hit's) */                    \
    uint4 wlgIndex;

// The verify counters' slots (uints of one raw buffer a consumer: the walk adds into them, Main_LightGridCounters copies
// them back and zeroes them).
#define WORLD_LIGHT_GRID_COUNTER_MISSES 0u     /* lamps that reach a point by the consumer's own test but are not in its cell */
#define WORLD_LIGHT_GRID_COUNTER_HITS 1u       /* (point, lamp) pairs within reach the verify walk found */
#define WORLD_LIGHT_GRID_COUNTER_POINTS 2u     /* points verified */
#define WORLD_LIGHT_GRID_COUNTER_FIRST_MISS 3u /* 3..6: the first miss -- the lamp (a spot | WORLD_LIGHT_GRID_SPOT_BIT), the point's x, y, z (float bits) */
#define WORLD_LIGHT_GRID_COUNTER_COUNT 8u
#define WORLD_LIGHT_GRID_SPOT_BIT 0x80000000u

#endif
