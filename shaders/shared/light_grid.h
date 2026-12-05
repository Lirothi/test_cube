// The light grid's layout ONCE (docs/light_grid_plan.md, architecture plan R5.3): the constant buffer as a field list --
// HLSL's `cbuffer LightGridCB` (light_grid.hlsli) and C++'s LightGridConstants (rendering/lighting/LightGrid.cpp) spell
// LIGHT_GRID_FIELDS -- and the numbers both sides index by: a cell's header, the counters' slots. TC_INIT is the C++
// mirror's initial value (nothing in HLSL). Comments are /* */ (a // inside a continued line would swallow the next
// field). Include shared/shader_types.h first. New fields are APPENDED.
//
// The grid is UE's LightGridInjection: froxels of the camera, `pixels` a side by `slices` in depth (UE's slice
// distribution, its last slice past the furthest lit lamp), each a list of the lamps whose reach touches it. A cell's
// header is two uints: the first entry of its list; the point lamps' count (low 16 bits) and the spots' (high 16). The
// list holds uint indices into LightManager's buffers -- the points, then the spots, each ascending. A cell whose list
// did not fit the budget is marked LIGHT_GRID_WALK_ALL: its reader walks every lamp, as the one-cell grid of a view
// without its own grid does.
#ifndef TC_SHADERS_SHARED_LIGHT_GRID_H
#define TC_SHADERS_SHARED_LIGHT_GRID_H

#define LIGHT_GRID_FIELDS \
    float4x4 lgView;    /* world -> view (the camera's; the jitter is in the projection only) */                      \
    float4x4 lgInvView; /* view -> world: the verify pass's points, in the space the consumers test their lamps */    \
    /* the JITTERED projection the consumers rebuild a pixel's position with: _11, _22, _31, _32 -- view (x, y) / z */ \
    /* = (ndc - (_31, _32)) / (_11, _22) */                                                                           \
    float4 lgProj;                                                                                                    \
    float4 lgProjZ;     /* _33, _43, _34, _44: a device depth <-> its view depth (reverse Z) */                       \
    float4 lgZParams;   /* xyz the slices' (B, O, S), UE's CalculateGridZParams; w far (m): the furthest lit reach */ \
    uint4 lgGrid;       /* x, y cells across, down; z slices; w pixels a cell side */                                 \
    uint4 lgCounts;     /* x point lamps, y spot lamps, z the list's capacity (entries), w the heat map's mode */      \
    float4 lgScreen;    /* xy the render size (px), zw 1 / it */                                                      \
    /* x the reach's scale (1.001), y + metres (0.001) -- the fog masks' margin; z a cell's depth range widened */    \
    /* by this share each way; w the heat map's count at full red */                                                  \
    float4 lgMargin;                                                                                                  \
    /* the self-test's arm (--light-grid-selftest): x 0 none, 1 drop the lamp y, 2 add the lamp y to every cell; */   \
    /* y a lamp id (the points first, then the spots: points + spot index); z the verify pass's frame index (its */   \
    /* sample depths move with it); w 0 */                                                                            \
    uint4 lgSelfTest;                                                                                                 \
    /* x the heat map's colour scale: 1 over the pre-exposed frame, else 1 / the tonemap's exposure (the selection */ \
    /* outline's rule); yzw 0 */                                                                                      \
    float4 lgDebug;

// A cell's header .y when its list did not fit: walk every lamp.
#define LIGHT_GRID_WALK_ALL 0xFFFFFFFFu
// The self-test's arms (lgSelfTest.x).
#define LIGHT_GRID_ARM_NONE 0u
#define LIGHT_GRID_ARM_DROP 1u
#define LIGHT_GRID_ARM_EXTRA 2u

// The counters' slots (uints of one raw buffer; the build, the verify pass and, later, the consumers add into them;
// Main_LightGridCounters copies them to the readback and zeroes them).
#define LIGHT_GRID_COUNTER_ENTRIES 0u        /* entries the cells asked for (past the capacity too) */
#define LIGHT_GRID_COUNTER_OVERFLOW 1u       /* cells whose list did not fit: marked LIGHT_GRID_WALK_ALL */
#define LIGHT_GRID_COUNTER_MAX_IN_CELL 2u    /* the longest list */
#define LIGHT_GRID_COUNTER_MISS_SCREEN 3u    /* lamps the verify pass found reaching a point but missing from its cell */
#define LIGHT_GRID_COUNTER_MISS_RT 4u        /* ...the RT reflection trace's (L8) */
#define LIGHT_GRID_COUNTER_MISS_GLASS 5u     /* ...the glass reflections' (L8) */
#define LIGHT_GRID_COUNTER_MISS_GI 6u        /* ...the GI trace's (L8) */
#define LIGHT_GRID_COUNTER_VERIFY_POINTS 7u  /* the verify pass's points (a pixel at a depth) */
#define LIGHT_GRID_COUNTER_VERIFY_HITS 8u    /* ...and the (point, lamp) pairs it found reaching each other */
#define LIGHT_GRID_COUNTER_FIRST_MISS 9u     /* 9..12: the first screen miss -- pixel x | y << 16, cell, lamp, depth (float bits) */
#define LIGHT_GRID_COUNTER_COUNT 16u

#endif
