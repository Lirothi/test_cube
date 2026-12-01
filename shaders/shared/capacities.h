// The capacities C++ and HLSL both size by -- one record each (architecture plan R18.9, review 10.7.4). They used to be
// a `#define` in a shader and a constexpr in C++ that had to agree by hand; one changed alone is silent (a UAV written
// past its end, a cbuffer array laid out differently, a loop that stops short -- AGENTS.md's VSM.PageVisibleList).
// HLSL includes "shared/capacities.h", C++ "shaders/shared/capacities.h". Plain int literals, as the shaders had them (a u
// suffix would turn a signed compare into an unsigned one); C++ takes them into its unsigned constants.
#ifndef TC_SHADERS_SHARED_CAPACITIES_H
#define TC_SHADERS_SHARED_CAPACITIES_H

// bloom_fft_cs.hlsl's longest line (a group of LENGTH / 2 threads); BloomRenderer dispatches that many.
#define TC_BLOOM_FFT_MAX_LENGTH 2048
// ocean_surf_sim_cs.hlsl's spawner slots; OceanSurfSim::kMaxSpawners.
#define TC_OCEAN_SURF_MAX_SPAWNERS 8
// ocean_wake_cs.hlsl's hulls, bow fronts and points a front; OceanWake::kMaxHulls / kMaxFronts / kMaxFrontPoints.
#define TC_OCEAN_WAKE_MAX_HULLS 16
#define TC_OCEAN_WAKE_MAX_FRONTS 8
#define TC_OCEAN_WAKE_MAX_FRONT_POINTS 128
#define TC_OCEAN_WAKE_FRONT_PIECE 16 // points a piece of a front, each with its own box; OceanWake::kFrontPiece
// The hulls the ocean surface keeps the water out of (ocean_surface_surf_sim.hlsli); ocean::kWaterMaskMaxHulls.
#define TC_WATER_MASK_MAX_HULLS 4
// vsm_page_setup_cs.hlsl's per-thread group tables; vsm::kMaxMeshGroups caps the shadow path's mesh groups by it.
#define TC_VSM_MAX_SETUP_GROUPS 64
// The per-draw instance array of gbuffer_common.hlsli; kMaxInstancesPerDraw splits longer runs.
#define TC_GBUFFER_MAX_INSTANCES 256
// SDSM's partitions (sdsm_partitions.hlsli); render::sdsm::kMaxPartitions.
#define TC_SDSM_MAX_PARTITIONS 4
// The clouds' scattering octaves: single scattering plus msOctaves extra (cloud_common.hlsli CloudMedia's arrays);
// C++ clamps msOctaves to TC_CLOUD_MS_COUNT - 1.
#define TC_CLOUD_MS_COUNT 3

#endif
