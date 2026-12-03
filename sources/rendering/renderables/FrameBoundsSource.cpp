#include "rendering/renderables/FrameBoundsSource.h"

#include "rendering/RenderLayers.h"
#include "rendering/renderables/GBufferRenderable.h"
#include "rendering/renderables/RenderableObject.h"

namespace streaming {

const void* FrameBoundsSource::ListKey() const
{
    return objects_ ? static_cast<const void*>(objects_->data()) : nullptr;
}

std::size_t FrameBoundsSource::Count() const
{
    return objects_ ? objects_->size() : 0u;
}

bool FrameBoundsSource::Describe(std::size_t i, BoundsObject& out) const
{
    gb_ = nullptr;
    ro_ = nullptr;
    const RenderableObjectBase* base = (*objects_)[i].get();
    if (!base) { return false; }
    const GBufferRenderable* gb = base->As<GBufferRenderable>();
    const RenderableObject* ro = base->As<RenderableObject>();
    if (!gb || !ro) { return false; }
    gb_ = gb;
    ro_ = ro;
    out.key = base;
    out.worldBounds = &base->GetWorldBounds();
    out.terrain = (base->GetRenderLayerMask() & RenderLayerMask(RenderLayer::Terrain)) != 0u;
    out.scale = ro->GetScale();
    out.slotCount = gb->InstanceSlotCount();
    out.mesh = ro->GetMesh();
    out.model = &ro->GetModelMatrix();
    return true;
}

BoundsSlot FrameBoundsSource::Slot(std::size_t s) const
{
    BoundsSlot slot;
    if (!gb_ || !ro_) { return slot; }
    slot.data = gb_->InstanceSlotData(s);
    if (!slot.data) { return slot; }
    slot.params = gb_->InstanceSlotParams(s);
    slot.uvDensity = ro_->UvDensityForSlot(s);
    return slot;
}

} // namespace streaming
