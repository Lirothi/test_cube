// The camera's froxel slices (docs/light_grid_plan.md §3): the depth distribution of UE's grids -- the volumetric fog's
// and the light grid's -- transcribed from UE (Common.ush:2379-2388 ComputeZSliceFromDepth / ComputeDepthFromZSlice).
// GridZParams = (B, O, S): slice = log2(depth * B + O) * S, depth = (exp2(slice / S) - O) / B -- UE's
// CalculateGridZParams (RenderUtils.h), solved on the CPU (scene_internal::FogGridZParams). `depth` is VIEW-space depth
// (distance along the view axis), as UE's SceneDepth. Moved here verbatim from fog_common.hlsli, which includes it.
#ifndef FROXEL_COMMON_HLSLI
#define FROXEL_COMMON_HLSLI

// UE ComputeZSliceFromDepth / ComputeDepthFromZSlice.
float FogSliceFromDepth(float3 zParams, float viewDepth)
{
    return log2(viewDepth * zParams.x + zParams.y) * zParams.z;
}

float FogDepthFromSlice(float3 zParams, float slice)
{
    return (exp2(slice / zParams.z) - zParams.y) / zParams.x;
}

#endif
