#pragma once

#include "third_party/json/json.hpp"

#include "core/schema/KeyTable.h" // R22.c: the keys' table
#include "rendering/lighting/DirectionalLight.h"

// The ONE mapping between a directional light's JSON properties and DirectionalLight, for the level
// reader, the editor's runtime apply and the time of day's sun (`timeOfDay.sun` carries the same keys
// as `directionalLight`, so T3 moves an old section across unchanged). It used to be written out twice,
// in JsonLevel and EnvironmentRuntime, each commented "mirrors the other exactly". The DIRECTION is the
// caller's: the two readers default it differently and the time of day computes it.
namespace DirectionalLightJson
{

namespace detail
{
inline float Number(const nlohmann::json& j, const char* key, float def)
{
    const auto it = j.find(key);
    return (it != j.end() && it->is_number()) ? it->get<float>() : def;
}

inline bool Flag(const nlohmann::json& j, const char* key, bool def)
{
    const auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

inline Math::float3 Vector(const nlohmann::json& j, const char* key, const Math::float3& def)
{
    const auto it = j.find(key);
    if (it != j.end() && it->is_array() && it->size() >= 3 && (*it)[0].is_number() && (*it)[1].is_number() &&
        (*it)[2].is_number())
    {
        return Math::float3((*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>());
    }
    return def;
}
} // namespace detail

// Architecture plan R22.c: the light's keys as the file holds them -- the struct of its table of keys (a
// DirectionalLight keeps them behind setters). An initializer is what an ABSENT key reads as; Defaults() puts the
// light's own value where an absent key leaves the light as it is.
struct DirectionalLightValues
{
    bool enabled = true;
    Math::float3 color = Math::float3(1.0f, 1.0f, 1.0f);
    float ambient = 0.05f;
    float sunIlluminanceLux = 100000.0f;
    float skyFillIntensity = 1.0f;
    Math::float3 groundAlbedo = Math::float3(0.0f, 0.0f, 0.0f);
    bool useSunTemperature = false;
    float sunTemperatureK = 6500.0f;
    bool lightShaftsEnabled = false;
    float lightShaftBloomScale = 0.0f;
    float lightShaftBloomThreshold = 0.0f;
    float lightShaftBloomMaxBrightness = 0.0f;
    Math::float3 lightShaftBloomTint = Math::float3(1.0f, 1.0f, 1.0f);
    float lightShaftOcclusionDepthRange = 0.0f;
    float lightShaftSmoothing = 0.0f;
    float lightShaftLength = 0.0f;
    float lightSourceAngle = 0.0f;
    float lightSourceSoftAngle = 0.0f;
};

// Every key Tolerant: a value of another type is skipped as if absent (Number / Flag / Vector above), never a throw --
// in the level loader too. The intensity's older keys (`sunIntensity`, `exposure`) are not rows: ApplyOverrides
// migrates them where `sunIlluminanceLux` is absent, and nothing writes them.
inline const schema::Table<DirectionalLightValues>& Keys()
{
    using S = DirectionalLightValues;
    static const schema::Table<S> table{ {
        schema::Field("enabled", &S::enabled).Tolerant(),
        schema::Field("color", &S::color).Tolerant(),
        schema::Field("ambient", &S::ambient).Tolerant(),
        // P16.2: lux outside the atmosphere; read only when present (ApplyOverrides' chain).
        schema::Field("sunIlluminanceLux", &S::sunIlluminanceLux).Tolerant(),
        schema::Field("skyFillIntensity", &S::skyFillIntensity).Tolerant(),
        // P16.12: the ground's diffuse reflectance.
        schema::Field("groundAlbedo", &S::groundAlbedo).Tolerant(),
        schema::Field("useSunTemperature", &S::useSunTemperature).Tolerant(),
        schema::Field("sunTemperatureK", &S::sunTemperatureK).Tolerant(),
        // Plan A7 light shafts: the light's own bloom properties (UE ULightComponent fields).
        schema::Field("lightShaftsEnabled", &S::lightShaftsEnabled).Tolerant(),
        schema::Field("lightShaftBloomScale", &S::lightShaftBloomScale).Tolerant(),
        schema::Field("lightShaftBloomThreshold", &S::lightShaftBloomThreshold).Tolerant(),
        schema::Field("lightShaftBloomMaxBrightness", &S::lightShaftBloomMaxBrightness).Tolerant(),
        schema::Field("lightShaftBloomTint", &S::lightShaftBloomTint).Tolerant(),
        schema::Field("lightShaftOcclusionDepthRange", &S::lightShaftOcclusionDepthRange).Tolerant(),
        schema::Field("lightShaftSmoothing", &S::lightShaftSmoothing).Tolerant(),
        schema::Field("lightShaftLength", &S::lightShaftLength).Tolerant(),
        // The angular diameter in degrees (UE LightSourceAngle); drives the drawn disc and the specular floor.
        schema::Field("lightSourceAngle", &S::lightSourceAngle).Tolerant(),
        // UE LightSourceSoftAngle (degrees, apex): softens the specular glint's edge; 0 = UE's default.
        schema::Field("lightSourceSoftAngle", &S::lightSourceSoftAngle).Tolerant().Clamp(0.0f, 20.0f),
    } };
    return table;
}

// What a read starts from: the initializers, and the light's own value for the keys an absent key leaves to the light.
inline DirectionalLightValues Defaults(const DirectionalLight& dl)
{
    DirectionalLightValues v;
    v.groundAlbedo = dl.GetGroundAlbedo();
    v.lightShaftsEnabled = dl.GetLightShaftsEnabled();
    v.lightShaftBloomScale = dl.GetLightShaftBloomScale();
    v.lightShaftBloomThreshold = dl.GetLightShaftBloomThreshold();
    v.lightShaftBloomMaxBrightness = dl.GetLightShaftBloomMaxBrightness();
    v.lightShaftBloomTint = dl.GetLightShaftBloomTint();
    v.lightShaftOcclusionDepthRange = dl.GetLightShaftOcclusionDepthRange();
    v.lightShaftSmoothing = dl.GetLightShaftSmoothingSec();
    v.lightShaftLength = dl.GetLightShaftLength();
    v.lightSourceAngle = dl.GetLightSourceAngleDegrees();
    v.lightSourceSoftAngle = dl.GetLightSourceSoftAngleDegrees();
    return v;
}

// What the light holds, as a light that is on -- what the time of day's ToJson writes.
inline DirectionalLightValues Of(const DirectionalLight& dl)
{
    DirectionalLightValues v = Defaults(dl);
    v.color = dl.GetColor();
    v.ambient = dl.GetAmbient();
    v.sunIlluminanceLux = dl.GetSunIlluminanceLux();
    v.skyFillIntensity = dl.GetSkyFillIntensity();
    v.useSunTemperature = dl.GetUseSunTemperature();
    v.sunTemperatureK = dl.GetSunTemperatureK();
    return v;
}

inline void ApplyOverrides(const nlohmann::json& j, DirectionalLight& dl)
{
    DirectionalLightValues v = Defaults(dl);
    // A section that is not an object reads as an empty one -- every key absent, its clamp still holding (a light whose
    // soft angle is past 20 comes back to 20), as the reads one by one did.
    static const nlohmann::json kEmpty = nlohmann::json::object();
    Keys().Read(j.is_object() ? j : kEmpty, v);
    // A disabled light contributes nothing: its direct colour and its ambient term are zeroed (the real
    // values stay in the JSON for re-enabling).
    dl.SetColor(v.enabled ? v.color : Math::float3(0.0f, 0.0f, 0.0f));
    dl.SetAmbient(v.enabled ? v.ambient : 0.0f);
    // P16.2: `sunIlluminanceLux` is the field going forward, then P4's `sunIntensity`, then the original
    // whole-scene `exposure` multiplier. Newest present wins, because a level that has been converted
    // should not keep paying for the older semantics, and every step of the chain is LOSSLESS -- P4
    // folded the multiplier into the intensity for an identical product, and P16.2 changed only what
    // the number is called (see DirectionalLight).
    //
    // ONLY the intensity branches. The fill fields below are read UNCONDITIONALLY: they are orthogonal
    // to how the intensity was authored, and gating them on `sunIntensity` made them dead on every
    // existing level -- ticking the boxes in the inspector did nothing at all.
    if (j.contains("sunIlluminanceLux"))
    {
        dl.SetSunIlluminanceLux(v.sunIlluminanceLux);
    }
    else if (j.contains("sunIntensity"))
    {
        dl.MigrateLegacySunIntensity(detail::Number(j, "sunIntensity", 1.0f));
    }
    else
    {
        dl.MigrateLegacyExposure(detail::Number(j, "exposure", 1.0f));
    }
    dl.SetSkyFillIntensity(v.skyFillIntensity);
    // P16.12: NOT gated on `enabled`: a disabled sun still has a lit sky, and the term scales itself down
    // through the illuminance it reads.
    dl.SetGroundAlbedo(v.groundAlbedo);
    dl.SetUseSunTemperature(v.useSunTemperature);
    dl.SetSunTemperatureK(v.sunTemperatureK);
    dl.SetLightShaftsEnabled(v.lightShaftsEnabled);
    dl.SetLightShaftBloomScale(v.lightShaftBloomScale);
    dl.SetLightShaftBloomThreshold(v.lightShaftBloomThreshold);
    dl.SetLightShaftBloomMaxBrightness(v.lightShaftBloomMaxBrightness);
    dl.SetLightShaftBloomTint(v.lightShaftBloomTint);
    dl.SetLightShaftOcclusionDepthRange(v.lightShaftOcclusionDepthRange);
    dl.SetLightShaftSmoothingSec(v.lightShaftSmoothing);
    dl.SetLightShaftLength(v.lightShaftLength);
    dl.SetLightSourceAngleDegrees(v.lightSourceAngle);
    dl.SetLightSourceSoftAngleDegrees(v.lightSourceSoftAngle);
}

inline Math::float3 Direction(const nlohmann::json& j, const Math::float3& def)
{
    return detail::Vector(j, "direction", def).Normalized();
}

} // namespace DirectionalLightJson
