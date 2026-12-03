#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "rendering/streaming/StreamingBounds.h"

class GBufferRenderable;
class RenderableObject;
class RenderableObjectBase;

namespace streaming {

// The frame's object list (SceneFrameData::objects) as texture streaming's bounds builder walks it: an object that is a
// GBufferRenderable and a RenderableObject, its world box, layer, scale, material slots and mesh. R24: the core's
// streaming reads this interface, not the renderables; SceneRenderer hands one over each frame.
class FrameBoundsSource final : public BoundsObjectSource
{
public:
    explicit FrameBoundsSource(const std::vector<std::unique_ptr<RenderableObjectBase>>* objects) : objects_(objects) {}
    const void* ListKey() const override;
    std::size_t Count() const override;
    bool Describe(std::size_t i, BoundsObject& out) const override;
    BoundsSlot Slot(std::size_t s) const override;

private:
    const std::vector<std::unique_ptr<RenderableObjectBase>>* objects_ = nullptr;
    mutable const GBufferRenderable* gb_ = nullptr; // the object Describe last returned true for
    mutable const RenderableObject* ro_ = nullptr;
};

} // namespace streaming
