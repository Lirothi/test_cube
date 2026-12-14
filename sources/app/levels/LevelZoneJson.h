#pragma once
// A zone object's JSON (the level file's object, the editor document's properties) to its footprint: beside LevelZone.h
// and not in it, as game::JobJson.h is beside Job.h.
#include "app/levels/LevelZone.h"
#include "third_party/json/json.hpp"

namespace levelzone
{
// A zone object's shape and size from its properties ("shape", "radius", "halfX", "halfZ"; none throws), placed by its
// transform. A key of another type is its default.
Footprint Read(const nlohmann::json& properties, const Math::float3& position, float yawDeg, const Math::float3& scale);
} // namespace levelzone
