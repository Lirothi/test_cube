#pragma once
#include <cstdint>
#include "rendering/renderables/InstanceTypes.h"

class Material;
class MaterialData;
struct MaterialParams;

// Optional capability (Step 5c): a renderable that can be drawn instanced exposes this via
// RenderableObjectBase::As<IInstanceable>(). Keeps the instancing surface off the base
// interface — only renderables with a CPU-instanced shader variant implement it. A run of
// objects with the same RenderBatchKey() that all return non-null As<IInstanceable>() collapses
// into one DrawInstanced per pass.
class IInstanceable
{
public:
    // Architecture plan R7.3: As<IInstanceable>() (RenderableObjectBase::QueryCapability) -- TC_RENDERABLE_CAPABILITY's
    // two lines, spelled out: this header does not include the base's (not const, as there: the tag is its address).
    using CapabilityOwner = IInstanceable;
    static inline char kCapabilityTag = 0;

    virtual ~IInstanceable() = default;

    // Instanced (cbuffer-array) material variants of this object's gbuffer + shadow materials.
    virtual Material* InstancedGraphicsMaterial() const = 0;
    virtual Material* InstancedShadowMaterial() const = 0;

    // C1b: per-slot instanced gbuffer PSO (slot defines: sampling swizzles, ALPHA_TEST, cull).
    // Default = the single instanced material (single-slot objects and non-slot renderables).
    virtual Material* InstancedGraphicsMaterialForSlot(size_t /*slot*/) const
    {
        return InstancedGraphicsMaterial();
    }
    // Local-light plan S8: the same for the SHADOW pass of a multi-slot batch -- the slot's instanced shadow PSO, built
    // with INSTCB_SLOT_PARAMS (the slot CB carries its foliage weight and, masked, its cutoff). Default = the single one.
    virtual Material* InstancedShadowMaterialForSlot(size_t /*slot*/) const
    {
        return InstancedShadowMaterial();
    }

    // Write this object's per-instance payload (world/prevWorld + material params).
    virtual void FillInstanceData(render::InstancePerObject& out) const = 0;

    // B2b: material-slot identity for multi-submesh batching. Single-slot objects keep the
    // defaults. RenderBatchKey only carries slot 0, and a multi-slot batch binds slot 1+
    // textures AND all slots' params from the run's LEAD (per-slot CB uploads once per batch,
    // not per instance) — so members whose slot sets or slot params differ must not merge.
    virtual size_t InstanceSlotCount() const { return 1; }
    virtual MaterialData* InstanceSlotData(size_t /*slot*/) const { return nullptr; }
    virtual const MaterialParams* InstanceSlotParams(size_t /*slot*/) const { return nullptr; }
    // Non-zero stable key for the slot identity tested by SameInstanceSlots. Implementations may
    // cache it; the default keeps the exact field-by-field fallback for other renderable types.
    virtual std::uint64_t InstanceSlotsCompatibilityKey() const { return 0; }
    // Plan L: what this object's emissive is multiplied by now (a lamp's bulb at night); part of the slot identity.
    virtual float InstanceEmissiveScale() const { return 1.0f; }

    // True when `other` can join a run led by this object (slot sets + params identical).
    // Single-slot pairs always pass: their params ride the per-instance array instead.
    // Defined in GBufferRenderable.cpp (needs MaterialParams' definition).
    bool SameInstanceSlots(const IInstanceable& other) const;
};
