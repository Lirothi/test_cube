#pragma once

#include "core/math/Math.h"

struct OceanRenderConfig;

// A water type: the sea's colours by one number, its chlorophyll content in mg/m3 (Case 1 water -- the open sea,
// where the colour follows the plankton): 0.03 the clearest gyres, 0.1 the open tropical ocean, 0.3 the open
// temperate ocean, 1 a productive coast, 3 a bloom. The model is tools/water_color.py's, formula for formula
// (docs/agents/lighting.md "The Water Body's Colour"); the tool prints the table, this sets a config.
namespace ocean
{
inline constexpr float kWaterChlorophyllMin = 0.01f;
inline constexpr float kWaterChlorophyllMax = 10.0f;

// The config's colours set to the water's at `chlorophyll`, which it then names (waterChlorophyll): deepScatterColor
// (pi x Rrs, the body's diffuse reflectance), diffuseColor (0), sssColor (what 4 m of this water let through) and
// every key of absorptionColors (what the path at the key's own position lets through, over the config's own
// absorptionDepthScale). Nothing else: the murk (fogDensity) and the strengths stay the level's.
void ApplyWaterType(OceanRenderConfig& render, float chlorophyll);

// Whether those colours are still the water type's the config names -- false once one was changed by hand.
bool MatchesWaterType(const OceanRenderConfig& render);

// The body's colour as the water shows it: deepScatterColor x bodyBrightness, the art knob beside the water type.
inline constexpr float kBodyBrightnessMax = 10.0f;
Math::float4 BodyColour(const OceanRenderConfig& render);
}
