#pragma once
// A named region of the level on the ground: an object of type "zone". The editor draws and edits it
// (editor/scene/EditorZone.h, where a spline lives too); the two shapes a footprint test needs -- a circle (an ellipse
// when scaled unevenly) and a rectangle -- are read and tested here, one floor down, so that the game asks the same
// question the editor's commands do (docs/gameplay_activities_plan.md J6: a delivery's `from` and `to`). A spline's
// curve stays the editor's: here it is only its shape, which nothing tests.
// The reader of a zone object's JSON is LevelZoneJson.h's: what holds a Footprint (the game's LevelGameData) has no
// business with JSON.
#include <cstdint>

#include "core/math/Math.h"

namespace levelzone
{
inline constexpr const char* kTypeName = "zone"; // the level format's object type

enum class Shape : std::uint8_t
{
    Circle,
    Rect,
    Spline,
};
const char* ShapeName(Shape shape); // the file's: "circle", "rect", "spline"

struct Footprint
{
    Shape shape = Shape::Circle;
    // The object's transform: dragging the gizmo moves the zone, its yaw turns a rectangle.
    Math::float3 centre{ 0.0f, 0.0f, 0.0f };
    float yawDeg = 0.0f;
    // Half extents on the zone's own x and z, the object's scale folded in (the scale gizmo resizes it; y is no part of
    // a footprint). A circle with the two unequal is an ellipse.
    float halfX = 25.0f;
    float halfZ = 25.0f;
};

// Is this world position inside a circle or a rectangle? Y is ignored: a zone is a footprint on the ground. A spline is
// never "inside" here -- its curve is the editor's (EditorZone::Contains).
bool Contains(const Footprint& zone, const Math::float3& position);

// A point of the zone's own frame (metres from its centre along its own x and z) in the world, at the zone's height: what
// Contains turns back.
Math::float3 PointOf(const Footprint& zone, float localX, float localZ);
} // namespace levelzone
