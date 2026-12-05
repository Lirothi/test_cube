#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <array>
#include <memory>
#include <mutex>
#include <vector>

#include "third_party/robin_hood.h"
#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/BindlessHeap.h" // A6: the shared heap this table takes a region of

class Mesh;

namespace rt {

// Per-geometry record consumed by RT shaders (must match the HLSL GeometryInfo).
// vbIndex/ibIndex are absolute indices into the bindless heap (SM6.6
// ResourceDescriptorHeap[]); indexIs32 selects 16- vs 32-bit index decode.
struct GeometryInfoGPU
{
    // Row 0 (16B)
    uint32_t vbIndex = 0;
    uint32_t ibIndex = 0;
    uint32_t indexIs32 = 1;
    uint32_t albedoTexIndex = 0xFFFFFFFFu; // ~0 = no albedo texture (use baseColor)
    // Row 1 (16B) — PBR params so RT hits shade like the base pass. metalRough are
    // the flat fallback; if mrTexIndex != ~0 the shader samples the MR texture instead.
    float    roughness = 1.0f;
    float    metalness = 0.0f;
    uint32_t mrTexIndex = 0xFFFFFFFFu; // ~0 = no MR texture (use flat roughness/metalness)
    uint32_t firstTri = 0u; // B3: this record's first triangle in the IB (submesh indexOffset/3)
    // Row 2 (16B)
    float    baseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f }; // material tint / fallback
    // Row 3 (16B)
    uint32_t mrMultiply = 0u; // 0 = texture overrides values, 1 = texture * values
    // Byte stride of this record's vertex buffer, taken from Mesh::GetVertexStride(). The RT hit
    // shaders fetch normals/UVs out of a raw ByteAddressBuffer, so they need the stride; it used to
    // be a hardcoded 48 in rt_geometry.hlsli, which silently became WRONG the day VertexPNTUV grew
    // to 52 (W7.1's COLOR_0). Every vertex but #0 then decoded at the wrong offset and RT
    // reflections shaded off garbage normals/UVs. Sourcing it from the mesh removes the mirror.
    uint32_t vertexStride = 0u;
    // Part C alpha test: same convention as the raster clip (gbuffer_common.hlsli) — a candidate
    // hit is rejected when baseColor.a * albedo.a < alphaCutoff; negative disables the test. Only
    // meaningful on records whose BLAS geometry was built WITHOUT the OPAQUE flag: an opaque
    // geometry never surfaces as a non-opaque candidate, so its cutoff is never read.
    float    alphaCutoff = -1.0f;
    // RW reuse-deny: bit0 set = this record's RASTER image wind-sways this frame while its RT
    // geometry is rest-pose (no deformed BLAS slot), so the reflection shader must not reuse the
    // on-screen colour for hits on it -- the reflected image would slide inside a static
    // silhouette. Owned by RtSceneAs' post-binding pass, NOT by material state: GetOrUpdateMesh
    // preserves it across material rewrites.
    uint32_t flags = 0u;
};

inline constexpr uint32_t kGeomFlagNoScreenReuse = 1u;
// bit1 = the slot's material renders BOTH faces (MaterialData::doubleSided: `twoSided` or foliage). Material-owned,
// set by GetOrUpdateMesh. A ray that meets such a surface from behind met its other face, not the inside of a solid
// (ddgi_trace_cs.hlsl's probe classification).
inline constexpr uint32_t kGeomFlagTwoSided = 2u;

// Persistent bindless table (S9): a single shader-visible CBV_SRV_UAV heap that
// RT shaders index directly via SM6.6 ResourceDescriptorHeap[] (needs
// ResourceBindingTier 3 + SM >= 6.6). Holds each mesh's VB/IB as raw
// ByteAddressBuffer SRVs plus a geometry-info structured buffer, and reserves a
// small per-frame region the RT pass copies its scene SRVs/UAVs into.
//
//   heap[f]                                      per-frame geometry-info structured SRV
//   heap[kSceneBase + f*kScenePerFrame + i]      per-frame scene descriptor i
//   heap[kGeoBase + kDescPerGeom*d + {0,1,2,3}]  immutable VB/IB/albedo/MR descriptor set d
class BindlessTable
{
public:
    static constexpr UINT kScenePerFrame = 61; // per-frame scene descriptors, partitioned
                                               // across the RT passes (reflections 0-12,
                                               // debug 13-16, glass refl 17-25, sky
                                               // visibility 26-31 + 40-41 + 50-53, GI probe
                                               // trace 32-39 + 42-45 + 54-55, the reflections'
                                               // sky payload / sky visibility 46-49, the world
                                               // light grid 56-60: its cells and list, shared,
                                               // and the RT / glass / GI verify counters, L8)
                                               // so passes in the same frame never alias slots
    static constexpr UINT kDescPerGeom = 4;    // VB raw, IB raw, albedo texture, MR texture
    static constexpr UINT kSceneBase = render::kFrameCount;
    static constexpr UINT kGeoBase = kSceneBase + kScenePerFrame * render::kFrameCount;
    static constexpr UINT kMaxDescriptors = 8192;
    static constexpr uint32_t kInvalidGeometry = 0xFFFFFFFFu;

    // A6: with a ready shared heap this table is the region [base, base + kMaxDescriptors) of it
    // (render::BindlessHeap::kRtRegionBase) and every index above is base-relative; the RT passes
    // then bind the same heap object the raster frame ring lives in. Without one (the shared heap
    // failed) it creates its own heap as before, base 0.
    void Init(ID3D12Device* device, render::BindlessHeap* shared = nullptr);
    void Reset();

    bool Ready() const { return shared_ != nullptr || heap_ != nullptr; }
    bool BuildFailed() const { return buildFailed_; }
    bool FrameReady(UINT frameIndex) const;
    ID3D12DescriptorHeap* Heap() const { return shared_ ? shared_->Heap() : heap_.Get(); }
    UINT Base() const { return base_; }

    // Per-slot material inputs for a multi-submesh registration (mirrors what the single-
    // material overload takes). baseColor4 may be null (white).
    struct SlotMaterial
    {
        D3D12_CPU_DESCRIPTOR_HANDLE albedoSrv{};
        D3D12_CPU_DESCRIPTOR_HANDLE mrSrv{};
        const float* baseColor4 = nullptr;
        float roughness = 1.0f;
        float metalness = 0.0f;
        bool mrMultiply = false;
        // < 0 = opaque slot (no alpha test); >= 0 = masked, tested against baseColor.a * albedo.a.
        float alphaCutoff = -1.0f;
        // Texture streaming A2: Texture2D::GetSrvGeneration of each texture. A swap bumps it, which
        // retires the copied set instead of serving a copy of a released resource.
        uint32_t albedoGen = 0;
        uint32_t mrGen = 0;
        // The material renders both faces (MaterialData::doubleSided) -> kGeomFlagTwoSided. Last, so the positional
        // initialisers above keep their meaning.
        bool twoSided = false;
    };

    // One stable, contiguous record run per owner + mesh (InstanceID + GeometryIndex).
    // Scalar edits update that owner's CPU records in place, never another object's material.
    // Submesh s uses slots[min(s, slotCount-1)]. Descriptor sets are shared separately and are
    // immutable until Reset (which requires GPU idle). Returns kInvalidGeometry on exhaustion.
    uint32_t GetOrUpdateMesh(const void* owner, Mesh* mesh, const SlotMaterial* slots, size_t slotCount);
    uint32_t GetOrUpdateMesh(const void* owner, Mesh* mesh, D3D12_CPU_DESCRIPTOR_HANDLE albedoSrv,
                               D3D12_CPU_DESCRIPTOR_HANDLE mrSrv,
                               const float* baseColor4, float roughness, float metalness,
                               bool mrMultiply, float alphaCutoff = -1.0f,
                               uint32_t albedoGen = 0, uint32_t mrGen = 0);

    // Absolute heap index of per-frame scene descriptor `which` for `frameIndex`.
    UINT SceneIndex(UINT frameIndex, UINT which) const
    {
        return base_ + kSceneBase + frameIndex * kScenePerFrame + which;
    }
    UINT GeomInfoIndex(UINT frameIndex) const { return base_ + frameIndex; }

    // Copy a CPU descriptor (SRV or UAV) into a per-frame scene slot.
    void WriteSceneDescriptor(UINT frameIndex, UINT which, D3D12_CPU_DESCRIPTOR_HANDLE srcCpu);

    // Call only AFTER BeginFrame waited for this frame slot's fence, and before recording RT.
    // Neither the other frame buffers nor their SRVs are overwritten/released by this upload.
    bool UploadGeometryInfo(UINT frameIndex);

    // RW reuse-deny (see GeometryInfoGPU::flags): applies `denied` to the owner's record run
    // [baseRecord, baseRecord + count). Bumps the version only when a bit actually changes, so
    // a steady state does not re-upload the table every frame.
    void SetScreenReuseDenied(uint32_t baseRecord, uint32_t count, bool denied);

    UINT GeometryCount() const { return static_cast<UINT>(geomInfo_.size()); }
    UINT DescriptorSetCount() const { return static_cast<UINT>(descriptorCache_.size()); }
    // Retired descriptor-set slots back on the free list (the deferred-release service returned them). Diagnostics.
    UINT FreeSetCount() const;

private:
    D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(UINT index) const;
    uint32_t GetOrRegisterDescriptors(Mesh* mesh, const SlotMaterial& material);

    ID3D12Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_; // own shader-visible CBV_SRV_UAV heap (fallback only)
    render::BindlessHeap* shared_ = nullptr;             // A6: the shared heap this table is a region of
    UINT base_ = 0;                                      // first absolute index of the region
    UINT incr_ = 0;

    struct GeometryKey
    {
        const void* owner;
        Mesh* mesh;
        bool operator==(const GeometryKey&) const = default;
    };
    struct DescriptorKey
    {
        Mesh* mesh;
        SIZE_T albedo;
        SIZE_T mr;
        uint32_t albedoGen;
        uint32_t mrGen;
        bool operator==(const DescriptorKey&) const = default;
    };
    // The same material regardless of texture generation: what a swap replaces the set of.
    struct MaterialKey
    {
        Mesh* mesh;
        SIZE_T albedo;
        SIZE_T mr;
        bool operator==(const MaterialKey&) const = default;
    };
    struct KeyHash
    {
        size_t operator()(const GeometryKey& key) const;
        size_t operator()(const DescriptorKey& key) const;
        size_t operator()(const MaterialKey& key) const;
    };
    // The free descriptor-set slots. A set a texture swap replaces goes to render::deferred (the second review of wave 1,
    // item 3: it was a retire bin of this table's, kFrameCount frames counted at its own BeginFrame); the service's
    // release step -- on the thread of its boundary -- puts the slot back here, so the pool has a lock, and is shared
    // with the step: a step that runs after this table is gone or Reset finds the pool still there. `generation` moves at
    // every Reset: a slot retired before it is not a slot of the table after it (the numbering starts again).
    struct SetPool
    {
        mutable std::mutex mutex;
        std::vector<UINT> free;
        uint64_t generation = 0;
    };
    struct FrameGeometry
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer; // UPLOAD, structured
        UINT capacity = 0;
        uint64_t version = 0;
    };
    robin_hood::unordered_map<GeometryKey, uint32_t, KeyHash> geomCache_;
    robin_hood::unordered_map<DescriptorKey, uint32_t, KeyHash> descriptorCache_;
    robin_hood::unordered_map<MaterialKey, DescriptorKey, KeyHash> latestSet_; // material -> its live key
    std::shared_ptr<SetPool> setPool_ = std::make_shared<SetPool>();
    UINT setSlotsUsed_ = 0;   // descriptor-set slots ever handed out (free-list reuse does not count)
    std::vector<GeometryInfoGPU> geomInfo_; // latest CPU material state
    std::array<FrameGeometry, render::kFrameCount> frameGeometry_{};
    uint64_t geomVersion_ = 0;
    bool buildFailed_ = false; // sticky until Reset; renderer falls back to SSR
};

} // namespace rt
