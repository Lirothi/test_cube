#pragma once
#include <DirectXMath.h>

// The material's SurfaceParams cbuffer as C++ writes it (MaterialData::FillGBufferSurfaceParams) and the instance
// slots carry it (InstanceTypes.h InstanceSlotParams). R24: it stood in rendering/renderables/InstanceTypes.h, so
// materials/ reached sideways into the renderables for it; moved verbatim on 2026-12-03.
namespace render
{
// CPU mirror of the material-static SurfaceParams cbuffer used by all GBuffer variants.
// Kept separate from InstancePerObject so adding foliage controls does not grow the (now 224-byte)
// per-instance payload shared with shadow paths.
struct alignas(16) MaterialSurfaceParamsGpu
{
    DirectX::XMFLOAT3 subsurfaceColor;       // 0
    float             transmissionStrength; // 12
    float             ambientOcclusion;     // 16
    float             indirectSpecularScale;// 20
    float             transmissionAlbedoPower; // 24
    float             transmissionNormalWeight;// 28
    DirectX::XMFLOAT4  terrainTiling;        // 32: zone size, rotation radians, scale variance, blend
    DirectX::XMFLOAT4  terrainEdgeParams;    // 48: breakup, detail, reserved, reserved
    // A6: albedo / MR / normal slots in the shared bindless heap (MaterialData::GatherGBufferIndices),
    // read by the GBUFFER_BINDLESS permutations through ResourceDescriptorHeap[]; w spare.
    DirectX::XMUINT4   texIndices;           // 64
};                                           // 80
static_assert(sizeof(MaterialSurfaceParamsGpu) == 80,
    "MaterialSurfaceParamsGpu must match the HLSL SurfaceParams layout (80 bytes)");
} // namespace render
