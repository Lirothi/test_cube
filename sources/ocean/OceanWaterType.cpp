#include "ocean/OceanWaterType.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "ocean/OceanSimulationConfig.h"

// tools/water_color.py in C++ (its header names every number's source): Case 1 water's absorption and backscatter by
// its chlorophyll, Lee's QAA for the light it sends back up, Beer-Lambert for what a path lets through, the CIE 1931
// fit for the colour. inspector_regression holds the two to one another (TestAWaterTypeIsTheToolsColours).
namespace ocean
{
namespace
{
constexpr int kBands = 31;         // 400 .. 700 nm by 10
constexpr int kFine = 301;         // ... by 1: the colour integral's step
constexpr double kPi = 3.14159265358979323846;
constexpr double kCrestPath = 4.0; // metres: sssColor is the light through a crest at the mean level

// Pure water's absorption, 1/cm (Pope & Fry 1997).
constexpr double kWaterAbsorption[kBands] = {
    0.0000663, 0.0000473, 0.0000454, 0.0000495, 0.0000635, 0.0000922, 0.0000979, 0.000106,
    0.000127,  0.00015,   0.000204,  0.000325,  0.000409,  0.000434,  0.000474,  0.000565,
    0.000619,  0.000695,  0.000896,  0.001351,  0.002224,  0.002644,  0.002755,  0.002916,
    0.003108,  0.0034,    0.0041,    0.00439,   0.00465,   0.00516,   0.00624 };
// Chlorophyll's absorption, normalised at 440 nm (Prieur & Sathyendranath 1981).
constexpr double kChlorophyllShape[kBands] = {
    0.687, 0.828, 0.913, 0.973, 1.000, 0.944, 0.917, 0.870, 0.798, 0.750, 0.668, 0.618, 0.528, 0.474, 0.416, 0.357,
    0.294, 0.276, 0.291, 0.282, 0.236, 0.252, 0.276, 0.317, 0.334, 0.356, 0.441, 0.595, 0.502, 0.329, 0.215 };

using Spectrum = std::array<double, kBands>;
using Rgb = std::array<double, 3>;

double Lobe(double wavelength, double centre, double below, double above)
{
    const double t = (wavelength - centre) * (wavelength < centre ? below : above);
    return std::exp(-0.5 * t * t);
}

// Each nanometre's weight in linear sRGB -- the multi-lobe fit of the CIE 1931 colour matching functions (Wyman,
// Sloan, Shirley 2013) through XYZ -> sRGB -- and the three sums: a flat spectrum is white.
struct ColourWeights
{
    std::array<Rgb, kFine> at;
    Rgb white;
};

const ColourWeights& Weights()
{
    static const ColourWeights weights = []
    {
        constexpr double kXyzToSrgb[3][3] = {
            { 3.2406, -1.5372, -0.4986 }, { -0.9689, 1.8758, 0.0415 }, { 0.0557, -0.2040, 1.0570 } };
        ColourWeights w{};
        for (int i = 0; i < kFine; ++i)
        {
            const double l = 400.0 + i;
            const double xyz[3] = {
                1.056 * Lobe(l, 599.8, 0.0264, 0.0323) + 0.362 * Lobe(l, 442.0, 0.0624, 0.0374)
                    - 0.065 * Lobe(l, 501.1, 0.0490, 0.0382),
                0.821 * Lobe(l, 568.8, 0.0213, 0.0247) + 0.286 * Lobe(l, 530.9, 0.0613, 0.0322),
                1.217 * Lobe(l, 437.0, 0.0845, 0.0278) + 0.681 * Lobe(l, 459.0, 0.0385, 0.0725) };
            for (int c = 0; c < 3; ++c)
            {
                w.at[i][c] = kXyzToSrgb[c][0] * xyz[0] + kXyzToSrgb[c][1] * xyz[1] + kXyzToSrgb[c][2] * xyz[2];
                w.white[c] += w.at[i][c];
            }
        }
        return w;
    }();
    return weights;
}

// A reflectance or a transmittance on the bands -> linear sRGB, white = (1, 1, 1), nothing below 0.
Rgb ToRgb(const Spectrum& spectrum)
{
    const ColourWeights& w = Weights();
    Rgb sum{};
    for (int i = 0; i < kFine; ++i)
    {
        const int band = std::min(i / 10, kBands - 2);
        const double t = (i - band * 10) / 10.0;
        const double value = spectrum[band] + (spectrum[band + 1] - spectrum[band]) * t;
        for (int c = 0; c < 3; ++c)
        {
            sum[c] += w.at[i][c] * value;
        }
    }
    return { std::max(sum[0] / w.white[0], 0.0), std::max(sum[1] / w.white[1], 0.0), std::max(sum[2] / w.white[2], 0.0) };
}

// The water at a chlorophyll content: its absorption and its backscatter, 1/m (the Ocean Optics Web Book's classic
// IOP model for Case 1 water; pure sea water's scatter by Morel 1974, half of it backwards; the particles' backward
// share by Ulloa et al. 1994).
struct Water
{
    Spectrum absorption;
    Spectrum backscatter;

    explicit Water(double chlorophyll)
    {
        const double pigment = 0.06 * std::pow(chlorophyll, 0.65);
        const double particles = 0.30 * std::pow(chlorophyll, 0.62);
        const double backward = 0.01 * (0.78 - 0.42 * std::log10(chlorophyll));
        for (int band = 0; band < kBands; ++band)
        {
            const double l = 400.0 + 10.0 * band;
            absorption[band] = 100.0 * kWaterAbsorption[band] + pigment * kChlorophyllShape[band]
                             + 0.2 * pigment * std::exp(-0.014 * (l - 440.0));
            backscatter[band] = 0.5 * 0.00288 * std::pow(l / 500.0, -4.32) + backward * particles * (550.0 / l);
        }
    }

    // pi x the remote-sensing reflectance above the surface (Lee et al., QAA v6): the body's diffuse reflectance.
    Rgb Body() const
    {
        Spectrum reflectance;
        for (int band = 0; band < kBands; ++band)
        {
            const double u = backscatter[band] / (absorption[band] + backscatter[band]);
            const double below = 0.089 * u + 0.1245 * u * u;
            reflectance[band] = kPi * 0.52 * below / (1.0 - 1.7 * below);
        }
        return ToRgb(reflectance);
    }

    // What a path of so many metres lets through.
    Rgb Through(double metres) const
    {
        Spectrum transmittance;
        for (int band = 0; band < kBands; ++band)
        {
            transmittance[band] = std::exp(-(absorption[band] + backscatter[band]) * metres);
        }
        return ToRgb(transmittance);
    }

    // An absorption gradient's key: the shader reads the gradient at exp(-path / depthScale), so a key at `position`
    // stands for the path -depthScale x ln(position). Position 0 is an endless path: black, no bed through it.
    Rgb AtGradient(double position, double depthScale) const
    {
        if (!(position > 0.0))
        {
            return { 0.0, 0.0, 0.0 };
        }
        return Through(-depthScale * std::log(std::min(position, 1.0)));
    }
};

float Chlorophyll(const OceanRenderConfig& render)
{
    return std::clamp(render.waterChlorophyll, kWaterChlorophyllMin, kWaterChlorophyllMax);
}

void SetRgb(Math::float4& colour, const Rgb& rgb)
{
    colour.x = static_cast<float>(rgb[0]);
    colour.y = static_cast<float>(rgb[1]);
    colour.z = static_cast<float>(rgb[2]);
}

// A level's colours went through a file and the tool's rounding: two parts in a thousand, and a floor for a zero.
bool Near(float value, double model)
{
    const double v = value;
    return std::abs(v - model) <= 2.0e-3 * std::max(std::abs(v), std::abs(model)) + 2.0e-6;
}

bool SameRgb(const Math::float4& colour, const Rgb& rgb)
{
    return Near(colour.x, rgb[0]) && Near(colour.y, rgb[1]) && Near(colour.z, rgb[2]);
}
} // namespace

void ApplyWaterType(OceanRenderConfig& render, float chlorophyll)
{
    render.waterChlorophyll = std::clamp(chlorophyll, kWaterChlorophyllMin, kWaterChlorophyllMax);
    const Water water(render.waterChlorophyll);
    SetRgb(render.deepScatterColor, water.Body());
    SetRgb(render.diffuseColor, { 0.0, 0.0, 0.0 });
    SetRgb(render.sssColor, water.Through(kCrestPath));
    for (Math::float4& key : render.absorptionColors)
    {
        SetRgb(key, water.AtGradient(key.w, render.absorptionDepthScale));
    }
}

bool MatchesWaterType(const OceanRenderConfig& render)
{
    const Water water(Chlorophyll(render));
    if (!SameRgb(render.deepScatterColor, water.Body()) || !SameRgb(render.diffuseColor, { 0.0, 0.0, 0.0 })
        || !SameRgb(render.sssColor, water.Through(kCrestPath)))
    {
        return false;
    }
    for (const Math::float4& key : render.absorptionColors)
    {
        if (!SameRgb(key, water.AtGradient(key.w, render.absorptionDepthScale)))
        {
            return false;
        }
    }
    return true;
}

Math::float4 BodyColour(const OceanRenderConfig& render)
{
    const Math::float4& tint = render.deepScatterColor;
    const float brightness = render.bodyBrightness;
    return Math::float4(tint.x * brightness, tint.y * brightness, tint.z * brightness, tint.w);
}
} // namespace ocean
