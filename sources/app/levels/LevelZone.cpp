#include "app/levels/LevelZoneJson.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace levelzone
{
namespace
{
float NumberOr(const nlohmann::json& properties, const char* key, float fallback)
{
    const auto it = properties.find(key);
    return it != properties.end() && it->is_number() ? it->get<float>() : fallback;
}
} // namespace

const char* ShapeName(Shape shape)
{
    switch (shape)
    {
    case Shape::Circle: return "circle";
    case Shape::Rect: return "rect";
    case Shape::Spline: return "spline";
    }
    return "circle";
}

Footprint Read(const nlohmann::json& properties, const Math::float3& position, float yawDeg, const Math::float3& scale)
{
    Footprint zone;
    zone.centre = position;
    zone.yawDeg = yawDeg;
    if (!properties.is_object()) { return zone; }
    const auto shapeIt = properties.find("shape");
    const std::string shape = shapeIt != properties.end() && shapeIt->is_string() ? shapeIt->get<std::string>() : "circle";
    zone.shape = shape == "rect" ? Shape::Rect : shape == "spline" ? Shape::Spline : Shape::Circle;
    const float radius = std::max(0.1f, NumberOr(properties, "radius", 25.0f));
    const float halfX = std::max(0.1f, NumberOr(properties, "halfX", radius));
    const float halfZ = std::max(0.1f, NumberOr(properties, "halfZ", radius));
    // Scale folded in here, once, so nothing downstream has to remember to. Y is ignored on purpose: a zone is a
    // footprint, and there is no such thing as a tall one -- letting the Y handle change the shape would be a control
    // that lies.
    zone.halfX = std::max(0.1f, halfX * std::fabs(scale.x));
    zone.halfZ = std::max(0.1f, halfZ * std::fabs(scale.z));
    return zone;
}

bool Contains(const Footprint& zone, const Math::float3& position)
{
    if (zone.shape == Shape::Spline) { return false; }
    const float dx = position.x - zone.centre.x;
    const float dz = position.z - zone.centre.z;
    // Into the zone's own frame, so a rotated one tests as its actual shape rather than as its axis-aligned bounding box.
    const float yaw = zone.yawDeg * 0.017453293f;
    const float c = std::cos(-yaw);
    const float s = std::sin(-yaw);
    const float localX = dx * c - dz * s;
    const float localZ = dx * s + dz * c;
    if (zone.shape == Shape::Circle)
    {
        const float nx = localX / zone.halfX;
        const float nz = localZ / zone.halfZ;
        return nx * nx + nz * nz <= 1.0f;
    }
    return std::fabs(localX) <= zone.halfX && std::fabs(localZ) <= zone.halfZ;
}

Math::float3 PointOf(const Footprint& zone, float localX, float localZ)
{
    const float yaw = zone.yawDeg * 0.017453293f;
    const float c = std::cos(yaw);
    const float s = std::sin(yaw);
    return Math::float3(zone.centre.x + localX * c - localZ * s, zone.centre.y, zone.centre.z + localX * s + localZ * c);
}
} // namespace levelzone
