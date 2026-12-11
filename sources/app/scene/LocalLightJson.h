#pragma once
// Architecture plan R22.c: a level's local lights -- a spot's and a point light's keys as tables of keys
// (core/schema/KeyTable.h), read by levelenv::ReadSpotLight / ReadPointLight (the level loader, strict under its scope;
// the editor's runtime apply, which keeps a member for a key of another type) and giving the Inspector its ranges. A
// key the desc does not hold as the file does -- a position or a colour (an array of three or more, an element of
// another type keeping its component), the cone in degrees, the lumens with their legacy `intensity`, the lamp
// switch by name, the flicker -- is a Custom row with the hand code's read (R9.4, levelenv).
#include <cstdint>
#include <string>

#include <DirectXMath.h>

#include "third_party/json/json.hpp"

#include "core/JsonField.h"
#include "core/schema/KeyTable.h"
#include "rendering/core/PhotographicSettings.h" // P16.5: LumensFromLegacyIntensity
#include "rendering/lighting/NightLamps.h"
#include "rendering/lighting/PointLight.h"
#include "rendering/lighting/SpotLight.h"

namespace LocalLightJson
{
namespace detail
{
// R9.6b: value()'s read, the fallback where it would throw -- except under the level loader's StrictScope.
inline float Number(const nlohmann::json& j, const char* key, float def)
{
    return jsonfield::Value(j, key, def);
}

// Not an array of three (or more) = the default; an element of another type keeps its component.
inline Math::float3 Vector(const nlohmann::json& j, const char* key, const Math::float3& def)
{
    const auto it = j.find(key);
    if (it != j.end() && it->is_array() && it->size() >= 3)
    {
        return Math::float3(jsonfield::As((*it)[0], def.x), jsonfield::As((*it)[1], def.y),
                            jsonfield::As((*it)[2], def.z));
    }
    return def;
}

inline nlohmann::json Three(const Math::float3& v) { return nlohmann::json::array({ v.x, v.y, v.z }); }

// Plan L: "night" / "day"; absent or anything else is Always -- not what the light had.
template <class S>
void ReadOnAt(const nlohmann::json& j, S& s)
{
    s.onAt = LampSwitchFromName(jsonfield::Value(j, "onAt", std::string()));
}
template <class S>
void WriteOnAt(nlohmann::json& j, const S& s)
{
    j["onAt"] = LampSwitchName(s.onAt);
}

// J5: the label the player buys the lamp by; absent, empty or not text = none -- not what the light had.
template <class S>
void ReadUnlock(const nlohmann::json& j, S& s)
{
    s.unlock = LampLabelOf(jsonfield::Value(j, "unlock", std::string()));
}
template <class S>
void WriteUnlock(nlohmann::json& j, const S& s)
{
    if (s.unlock != 0) { j["unlock"] = LampLabelName(s.unlock); }
    else { j.erase("unlock"); }
}
} // namespace detail

inline const schema::Table<SpotLightDesc>& SpotKeys()
{
    using S = SpotLightDesc;
    using J = nlohmann::json;
    static const schema::Table<S> table{ {
        schema::Custom<S>("position", [](const J& j, S& s) { s.position = detail::Vector(j, "position", s.position); },
                          [](J& j, const S& s) { j["position"] = detail::Three(s.position); }),
        schema::Custom<S>("direction",
                          [](const J& j, S& s) { s.direction = detail::Vector(j, "direction", s.direction).Normalized(); },
                          [](J& j, const S& s) { j["direction"] = detail::Three(s.direction); }),
        schema::Field("range", &S::range),
        // The cone in degrees: an absent angle is 15 / 25 degrees, not what the light had.
        schema::Custom<S>("innerAngleDeg",
                          [](const J& j, S& s) {
                              s.innerAngle = DirectX::XMConvertToRadians(detail::Number(j, "innerAngleDeg", 15.0f));
                          },
                          [](J& j, const S& s) { j["innerAngleDeg"] = DirectX::XMConvertToDegrees(s.innerAngle); }),
        schema::Custom<S>("outerAngleDeg",
                          [](const J& j, S& s) {
                              s.outerAngle = DirectX::XMConvertToRadians(detail::Number(j, "outerAngleDeg", 25.0f));
                          },
                          [](J& j, const S& s) { j["outerAngleDeg"] = DirectX::XMConvertToDegrees(s.outerAngle); }),
        schema::Custom<S>("color", [](const J& j, S& s) { s.color = detail::Vector(j, "color", s.color); },
                          [](J& j, const S& s) { j["color"] = detail::Three(s.color); }),
        // P16.5: `luminousFluxLm` is the field going forward; `intensity` is the pre-P16.5 number, converted by the r/2
        // rule (PhotographicSettings.h) over the range read above. NOT lossless -- the falloff shape changed with the
        // unit -- so an existing level keeps its lights roughly where they were rather than exactly.
        schema::Custom<S>("luminousFluxLm",
                          [](const J& j, S& s) {
                              s.luminousFluxLm = j.contains("luminousFluxLm")
                                  ? detail::Number(j, "luminousFluxLm", s.luminousFluxLm)
                                  : render::LumensFromLegacyIntensity(detail::Number(j, "intensity", 5.0f), s.range);
                          },
                          [](J& j, const S& s) { j["luminousFluxLm"] = s.luminousFluxLm; }),
        schema::Field("shadowNormalBias", &S::shadowNormalBias),
        schema::Field("volumetricIntensity", &S::volumetricIntensity), // plan A4d
        schema::Field("shadowDepthBias", &S::shadowDepthBias),
        schema::Field("shadowsEnabled", &S::shadowsEnabled),
        schema::Custom<S>("onAt", &detail::ReadOnAt<S>, &detail::WriteOnAt<S>), // plan L
        schema::Custom<S>("unlock", &detail::ReadUnlock<S>, &detail::WriteUnlock<S>), // J5
        schema::Field("dayBrightness", &S::dayBrightness).AtLeast(0.0f),
        schema::Field("shadowBias", &S::shadowBias), // local-light shadows S1 (UE's)
        schema::Field("shadowSlopeBias", &S::shadowSlopeBias),
        schema::Field("shadowSharpen", &S::shadowSharpen), // S2
        schema::Field("sourceRadius", &S::sourceRadius).AtLeast(0.0f),
        schema::Field("shadowNear", &S::nearPlane), // S8: the shadow projection's near
    } };
    return table;
}

inline const schema::Table<PointLightDesc>& PointKeys()
{
    using S = PointLightDesc;
    using J = nlohmann::json;
    static const schema::Table<S> table{ {
        schema::Custom<S>("position", [](const J& j, S& s) { s.position = detail::Vector(j, "position", s.position); },
                          [](J& j, const S& s) { j["position"] = detail::Three(s.position); }),
        schema::Field("radius", &S::radius),
        schema::Custom<S>("color", [](const J& j, S& s) { s.color = detail::Vector(j, "color", s.color); },
                          [](J& j, const S& s) { j["color"] = detail::Three(s.color); }),
        // P16.5, as the spot's: the legacy `intensity` over the radius read above.
        schema::Custom<S>("luminousFluxLm",
                          [](const J& j, S& s) {
                              s.luminousFluxLm = j.contains("luminousFluxLm")
                                  ? detail::Number(j, "luminousFluxLm", s.luminousFluxLm)
                                  : render::LumensFromLegacyIntensity(detail::Number(j, "intensity", 1.0f), s.radius);
                          },
                          [](J& j, const S& s) { j["luminousFluxLm"] = s.luminousFluxLm; }),
        schema::Field("shadowsEnabled", &S::shadowsEnabled),
        schema::Field("volumetricIntensity", &S::volumetricIntensity), // plan A4d
        // The flicker: an object or nothing; its seed only as a whole number, a negative one 0. A light that does not
        // flicker has no object (the Inspector's toggle).
        schema::Custom<S>("flicker",
                          [](const J& j, S& s) {
                              const auto it = j.find("flicker");
                              if (it == j.end() || !it->is_object()) { return; }
                              s.flicker.amplitude = detail::Number(*it, "amplitude", s.flicker.amplitude);
                              s.flicker.frequencyHz = detail::Number(*it, "frequencyHz", s.flicker.frequencyHz);
                              const auto seedIt = it->find("seed");
                              if (seedIt != it->end() && seedIt->is_number_integer())
                              {
                                  const std::int64_t seed = seedIt->get<std::int64_t>();
                                  s.flicker.seed = seed > 0 ? static_cast<std::uint32_t>(seed) : 0u;
                              }
                          },
                          [](J& j, const S& s) {
                              if (s.flicker.amplitude == 0.0f && s.flicker.frequencyHz == 0.0f) { return; }
                              j["flicker"] = { { "amplitude", s.flicker.amplitude },
                                               { "frequencyHz", s.flicker.frequencyHz },
                                               { "seed", s.flicker.seed } };
                          }),
        schema::Custom<S>("onAt", &detail::ReadOnAt<S>, &detail::WriteOnAt<S>), // plan L
        schema::Custom<S>("unlock", &detail::ReadUnlock<S>, &detail::WriteUnlock<S>), // J5
        schema::Field("dayBrightness", &S::dayBrightness).AtLeast(0.0f),
        schema::Field("shadowBias", &S::shadowBias), // local-light shadows S1 (UE's)
        schema::Field("shadowSlopeBias", &S::shadowSlopeBias),
        schema::Field("shadowSharpen", &S::shadowSharpen), // S2
        schema::Field("sourceRadius", &S::sourceRadius).AtLeast(0.0f),
    } };
    return table;
}
} // namespace LocalLightJson
