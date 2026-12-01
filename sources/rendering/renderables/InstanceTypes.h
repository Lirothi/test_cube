#pragma once
#include "shaders/shared/capacities.h" // R18.9: the capacities HLSL sizes by too, one record
#include <DirectXMath.h>
#include <cstdint>
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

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

// CPU mirror of HLSL `InstancePerObject` in shaders/gbuffer_common.hlsli. Field order and
// padding must match the cbuffer layout exactly (constant-buffer packing rules put
// metalRough at offset 144, texOffsScale at 160, and objectId at 192. Filled per
// visible instance and uploaded as a root-CBV array (b0) indexed by SV_InstanceID.
//
// W3 grew this 208 -> 224 to add `windStrength` (the struct was full — the old free `_pad0` had
// become `mrMultiply`). The stride is SHARED with every shadow reader, so this layout MUST stay in
// lockstep with FOUR mirrors: the HLSL `InstancePerObject` in gbuffer_common.hlsli, the `PerObject`
// cbuffer next to it, the copy in shadow_indirect_csm.hlsl, and the one in shadow_gi_scatter_cs.hlsl
// (the GPU scatter — it was missed once and left the GI ids' tail uninitialised, which scrambled
// every GPU-instanced shadow). Miss one and shadow draws silently corrupt (the B3 stride lesson).
//
// Tier 0 wind fit its per-object fields INSIDE the existing 12-byte pad, so the 224-byte stride is
// unchanged and none of the ring/mega-buffer sizing moves. W7.3 then freed one of them again.
struct alignas(16) InstancePerObject
{
    DirectX::XMFLOAT4X4 world;        // 0
    DirectX::XMFLOAT4X4 prevWorld;    // 64
    DirectX::XMFLOAT4   baseColor;    // 128
    DirectX::XMFLOAT2   metalRough;   // 144
    float               alphaCutoff;  // 152 (C1 alpha test; -1 disables)
    float               mrMultiply;   // 156 (0=override, 1=texture*metalRough)
    DirectX::XMFLOAT4   texOffsScale; // 160
    DirectX::XMFLOAT4   texFlags;     // 176
    uint32_t            objectId;     // 192
    DirectX::XMFLOAT3   emissive;     // 196 (D: premultiplied color*strength)
    float               windStrength; // 208 (W3: per-object foliage sway strength; 0 = rigid)
    float               windLeafScale; // 212 (W7.4: WORLD metres of arc that COLOR_0.b == 1 stands for,
                                     // i.e. mesh->GetWindLeafScale() * the object's world scale. The
                                     // shader needs it to bound a leaf's streaming by the leaf's OWN
                                     // length; 0 = unbaked, and the bound is simply skipped.)
    float               windFoliage;   // 216 (PER-SLOT 0..1: 0 = trunk, 1 = leaves)
    float               windTrunkStiff;// 220 (per-object; divides the main bend)
};                                    // 224
static_assert(sizeof(InstancePerObject) == 224,
    "InstancePerObject must match the HLSL cbuffer layout (224 bytes)");

// B2b multi-slot instancing: CPU mirror of HLSL `SlotParams` (b2) in shaders/gbuffer_instcb.hlsl
// (INSTCB_SLOT_PARAMS variant). One upload per material slot per batch — the slot's
// MaterialParams, shared by every instance of the batch (member params are verified equal by
// IInstanceable::SameInstanceSlots before objects merge into a run).
struct alignas(16) InstanceSlotParams
{
    DirectX::XMFLOAT4 baseColor;    // 0
    DirectX::XMFLOAT2 metalRough;   // 16
    float             alphaCutoff;  // 24 (C1 alpha test; -1 disables)
    float             mrMultiply;   // 28 (0=override, 1=texture*metalRough)
    DirectX::XMFLOAT4 texOffsScale; // 32
    DirectX::XMFLOAT4 texFlags;     // 48
    DirectX::XMFLOAT3 emissive;     // 64 (D: premultiplied color*strength)
    float             windFoliage;  // 76 (per-slot foliage weight; the multi-slot instanced VS
                                    //     reads wind foliage from here, everything else from
                                    //     InstancePerObject)
    MaterialSurfaceParamsGpu surface; // 80
};                                  // 160
static_assert(sizeof(InstanceSlotParams) == 160,
    "InstanceSlotParams must match the HLSL SlotParams cbuffer layout (160 bytes)");

// Per-caster world bounds for GPU shadow culling (Rung 0, Step 2). center.xyz = world-space
// AABB center (w = bounding radius, for a cheap sphere pre-test); halfExtents.xyz = world-space
// half-extents (w spare). Matches the positive-vertex AABB test in Frustum::Intersects that the
// Step 4 cull compute will port to HLSL. Maintained per caster id in lockstep with
// InstancePerObject. Unused until Step 4.
struct alignas(16) CasterBounds
{
    DirectX::XMFLOAT4 center;      // xyz world center, w bounding radius
    DirectX::XMFLOAT4 halfExtents; // xyz world half-extents, w unused
};
static_assert(sizeof(CasterBounds) == 32, "CasterBounds must be 32 bytes");

// One shadow view's inward-facing cull planes (unit normal, inside == n·p + d >= 0), the
// per-view input to the Step 4 GPU cull. Mirrors Frustum::planes_ / Frustum::kMaxPlanes and the
// `planes[]` array in shaders/shadow_cull_cs.hlsl. S14: 16, not 6 -- a cascade's caster cull is
// UE's ShadowBoundsAccurate, the camera slice extruded toward the sun (up to 3 faces + 6
// silhouette edges + 2 depth caps + the box's 4 XY faces). A view with fewer planes is padded
// with the accept-all plane (0,0,0,+1); an inactive slot carries the reject-all sentinel
// (0,0,0,-1) in planes[0].
inline constexpr uint32_t kShadowViewPlanes = 16;
struct alignas(16) ShadowViewFrustum
{
    DirectX::XMFLOAT4 planes[kShadowViewPlanes];
};
static_assert(sizeof(ShadowViewFrustum) == 16 * kShadowViewPlanes, "ShadowViewFrustum must be 256 bytes");

// Local-light plan S9e: a spot / point-face view (render::IsLocalShadowView) uses the same 16 slots differently --
// shadow_cull_cs.hlsl reads them by these indices: its own frustum's 6 planes, the light's reach sphere (xyz origin,
// w radius; w < 0 = none), a spot's cone (xyz axis, w cos of the outer angle; > 1 = none), then UE's light + camera
// hull (BuildLightViewFrustumConvexHull, at most 6 planes, accept-all padded), which the S7 cache's static rows skip.
inline constexpr uint32_t kLocalViewFrustumPlanes = 6;
inline constexpr uint32_t kLocalViewSphereSlot = 6;
inline constexpr uint32_t kLocalViewConeSlot = 7;
inline constexpr uint32_t kLocalViewHullFirst = 8;
inline constexpr uint32_t kLocalViewHullPlanes = kShadowViewPlanes - kLocalViewHullFirst;
// What Scene hands ShadowGpuData::UpdateViewFrustums for one local slot, beside its Frustum.
struct LocalViewCull
{
    DirectX::XMFLOAT4 sphere{ 0.0f, 0.0f, 0.0f, -1.0f };
    DirectX::XMFLOAT4 cone{ 0.0f, 0.0f, 0.0f, 2.0f };
    DirectX::XMFLOAT4 hull[kLocalViewHullPlanes] = {};
    uint32_t hullCount = 0;
    // Tessy N7e: the view's eye (the light) and its texels per unit at distance 1 (0.5 x resolution x P[0][0]) -- the
    // lamps' atlases cut the cluster DAG by it (ShadowGpuData's per-view DAG table; w 0 = no cut).
    DirectX::XMFLOAT4 dag{ 0.0f, 0.0f, 0.0f, 0.0f };
    // Tessy: the matrix the atlas draw projects with (view x proj, as BuildShadowViewCB) and its viewport's edge in texels
    // -- the cluster cull drops a cluster that holds no texel centre of it (tessy.clusterCull; 0 = no test).
    DirectX::XMFLOAT4X4 viewProj{};
    float rectTexels = 0.0f;
};

// GBUFFER_MAX_INSTANCES of shaders/gbuffer_common.hlsli: one record, shaders/shared/capacities.h (R18.9). Runs
// larger than this are split across multiple instanced draws.
inline constexpr uint32_t kMaxInstancesPerDraw = TC_GBUFFER_MAX_INSTANCES;

// Minimum visible run length worth instancing; shorter runs stay per-object.
inline constexpr uint32_t kInstancingThreshold = 8;

// Runtime kill-switch for auto-instancing (default on). Useful for A/B debugging and
// before/after measurement; when off, BuildInstancedBatches is a no-op (per-object path).
inline bool g_instancingEnabled = true;
inline bool g_instancingEnabled_game = true;
inline const bool g_instancingEnabled_knob = ::knob::Register(g_instancingEnabled_game, g_instancingEnabled, "render::g_instancingEnabled");

// Shadow-system state lives in rendering/shadows/ShadowSettings.h (mode, indirect toggles,
// the cascade-tint debug view) and in CascadeShadowConfig (per-scene CSM tuning, incl. the
// filter kernel). This header is about instance and draw-submission types; a shadow mode
// only ever sat here because that is where the first toggle happened to be typed.
} // namespace render
