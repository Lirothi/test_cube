#pragma once
// Architecture plan R22.c: the level's `wind` section (W2) -- one table of keys for the level reader (JsonLevel::Load,
// over a calm WindState), the editor's runtime apply (EnvironmentRuntime, over the wind as it stands) and the
// Inspector's ranges. A value of another type is value()'s: a throw inside the loader's StrictScope (the load names
// the file), the member kept in the editor's frame (jsonfield::Value).
//
//   "wind": { "directionDeg": 40, "strength": 0.5, "swayFrequency": 0.9, "foliageSwayMeters": 0.35,
//             "gust": { "amplitude": 0.5, "frequencyHz": 0.15, "seed": 3 } }
#include "third_party/json/json.hpp"

#include "core/schema/KeyTable.h"
#include "rendering/wind/WindState.h"

namespace WindJson
{
inline const schema::Table<vfx::WindState>& Keys()
{
    using S = vfx::WindState;
    // W6: the gust envelope.
    static const schema::Table<S> gust{ {
        schema::Field("amplitude", &S::gustAmplitude).AtLeast(0.0f),
        schema::Field("frequencyHz", &S::gustFrequencyHz).AtLeast(0.0f),
        schema::Field("seed", &S::gustSeed),
    } };
    static const schema::Table<S> table{ {
        // The heading the wind blows FROM, degrees; shared with the ocean's waves.
        schema::Field("directionDeg", &S::directionDeg),
        schema::Field("strength", &S::strength).Clamp(0.0f, 1.0f),
        schema::Field("swayFrequency", &S::swayFrequency).AtLeast(0.0f),
        schema::Field("foliageSwayMeters", &S::foliageSwayMeters).AtLeast(0.0f),
        schema::Nested("gust", gust),
    } };
    return table;
}

// The section over `wind` -- an absent key keeps what it holds -- and a level with the section has wind.
inline void ApplyOverrides(const nlohmann::json& j, vfx::WindState& wind)
{
    wind.active = true;
    Keys().Read(j, wind);
}
} // namespace WindJson
