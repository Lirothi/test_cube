// RT bindless hit-attribute debug visualization (S6 + S9).
//
// cs_6_6 inline RayQuery with SM6.6 dynamic resources (ResourceDescriptorHeap[]).
// From each GBuffer surface, trace the reflection ray; on a hit, use the TLAS
// InstanceID to index a bindless geometry table, fetch the hit triangle's vertex
// normals from the raw VB/IB, interpolate by barycentrics, and write the world-
// space hit normal (as color) into the reflection target for inspection (TextureDebug
// Viewer -> Reflection). This proves bindless per-hit geometry access (S9). All
// resources are accessed via ResourceDescriptorHeap; indices arrive in b0.
#define RT_DEBUG_CS_RS \
    "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)," \
    "CBV(b0)," \
    "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP)," \
    "StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP)"

#pragma pack_matrix(row_major)
#include "utils.hlsli"
#include "rt_geometry.hlsli"
#include "rt_lights.hlsli"              // the world light grid reader's verify walk names the lamps' structs
#include "shared/world_light_grid.h"    // WORLD_LIGHT_GRID_FIELDS (docs/light_grid_plan.md, L8)

cbuffer Probe : register(b0)
{
    float4x4 invView;
    float4x4 invProj;
    uint tlasIndex;
    uint gb1Index;
    uint depthIndex;
    uint reflectionUavIndex;
    uint geomInfoIndex;
    uint alphaMode; // mirrors the reflection pass (0 off, 1 first-hit, 2 full)
    uint outWidth;
    uint outHeight;
    uint _pad;
    uint3 _padGrid; // the grid's fields start a row
    // lights.worldGridDebug (wlgIndex.w): 1 the cells of the pixel's own point, 2 of its reflection ray's hit.
    WORLD_LIGHT_GRID_FIELDS
}
#include "world_light_grid.hlsli"

SamplerState gSmp      : register(s0); // linear clamp
SamplerState gSmpPoint : register(s1); // point clamp

[numthreads(8, 8, 1)]
[RootSignature(RT_DEBUG_CS_RS)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= outWidth || dtid.y >= outHeight)
    {
        return;
    }

    RWTexture2D<float4> outTex = ResourceDescriptorHeap[reflectionUavIndex];
    Texture2D depthT = ResourceDescriptorHeap[depthIndex];
    Texture2D gb1    = ResourceDescriptorHeap[gb1Index];

    float2 uv = (float2(dtid.xy) + 0.5f) / float2(outWidth, outHeight);
    float depth = depthT.SampleLevel(gSmpPoint, uv, 0).r;

    float4 result = float4(0.0f, 0.0f, 0.0f, 1.0f); // background / sky: black
    if (depth > 1e-6f)
    {
        float3 N = normalize(gb1.SampleLevel(gSmp, uv, 0).rgb * 2.0f - 1.0f);
        float3 P = ReconstructPosWS(uv, depth, invProj, invView);
        float3 camPos = mul(float4(0.0f, 0.0f, 0.0f, 1.0f), invView).xyz;
        float3 R = reflect(normalize(P - camPos), N);

        RayDesc ray;
        ray.Origin    = P + N * 0.02f;
        ray.Direction = R;
        ray.TMin      = 0.0f;
        ray.TMax      = 1e4f;

        RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[tlasIndex];
        // Part C: same alpha-tested traversal as the reflection ray, so the debug view shows
        // what the real passes see (a solid-quad palm here would misreport a fixed bug).
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(tlas, alphaMode != 2u ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE, 0xFFu, ray);
        StructuredBuffer<GeometryInfo> cgeom = ResourceDescriptorHeap[geomInfoIndex];
        while (q.Proceed())
        {
            if (RtAlphaCandidatePasses(cgeom, gSmp, q.CandidateInstanceID(), q.CandidateGeometryIndex(),
                                       q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }

        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            // Bindless per-hit geometry fetch (S9): InstanceID -> geometry record
            // -> raw VB/IB -> interpolate the hit triangle's vertex normals.
            StructuredBuffer<GeometryInfo> geom = ResourceDescriptorHeap[geomInfoIndex];
            GeometryInfo g = geom[GeometryRecordIndex(q.CommittedInstanceID(), q.CommittedGeometryIndex())];
            ByteAddressBuffer vb = ResourceDescriptorHeap[g.vbIndex];
            ByteAddressBuffer ib = ResourceDescriptorHeap[g.ibIndex];

            uint3 tri = LoadTriangle(ib, g.firstTri + q.CommittedPrimitiveIndex(), g.indexIs32);
            float3 n0 = LoadNormal(vb, tri.x, g.vertexStride);
            float3 n1 = LoadNormal(vb, tri.y, g.vertexStride);
            float3 n2 = LoadNormal(vb, tri.z, g.vertexStride);

            float2 bary = q.CommittedTriangleBarycentrics();
            float  w = 1.0f - bary.x - bary.y;
            float3 nObj = normalize(n0 * w + n1 * bary.x + n2 * bary.y);

            float3x4 o2w = q.CommittedObjectToWorld3x4();
            float3 nWorld = normalize(mul((float3x3)o2w, nObj));

            result = float4(nWorld * 0.5f + 0.5f, 1.0f) * g.baseColor; // hit normal as color
            if (wlgIndex.w == 2u)
            {
                result = float4(WorldLightGridHeat(ray.Origin + R * q.CommittedRayT()), 1.0f);
            }
        }
        else
        {
            result = float4(0.10f, 0.20f, 0.60f, 1.0f); // miss = reflects sky
        }
        if (wlgIndex.w == 1u)
        {
            result = float4(WorldLightGridHeat(P), 1.0f);
        }
    }

    outTex[dtid.xy] = result;
}
