#pragma once
#include "core/math/Math.h"

class Camera;

namespace game
{
// Drawn into this frame's ImGui, over the scene: a triangle and "<label> <metres> m" over `target` when it is on screen, else
// an arrow at the screen's edge toward it; the metres are from `from`, over the water. `colour` is an IM_COL32.
void MarkPlace(const Camera& camera, const Math::float3& target, const Math::float3& from, const char* label, unsigned int colour);
} // namespace game
