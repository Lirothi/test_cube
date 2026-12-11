#include "rendering/lighting/NightLamps.h"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace
{
    std::vector<GBufferRenderable*>& Registry()
    {
        static std::vector<GBufferRenderable*> objects;
        return objects;
    }

    // The labels' names (J5), by LampLabel - 1. A level load and the editor's apply intern them; the readouts name them.
    std::vector<std::string>& LabelNames()
    {
        static std::vector<std::string> names;
        return names;
    }
    std::mutex& LabelMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::uint32_t Hash(std::uint32_t v)
    {
        v ^= v >> 16; v *= 0x7feb352du;
        v ^= v >> 15; v *= 0x846ca68bu;
        v ^= v >> 16;
        return v;
    }

    float Lattice(int x, int y, int z)
    {
        const std::uint32_t h = Hash(static_cast<std::uint32_t>(x) * 0x8da6b343u ^ static_cast<std::uint32_t>(y) * 0xd8163841u ^
                                     static_cast<std::uint32_t>(z) * 0xcb1ab31fu);
        return static_cast<float>(h & 0x00ffffffu) / 16777215.0f;
    }

    float Smooth(float t) { return t * t * (3.0f - 2.0f * t); }

    // Value noise in [0, 1], trilinear over a unit lattice with smoothstep weights: continuous, so two things a
    // few decimetres apart read almost the same value.
    float ValueNoise3(float x, float y, float z)
    {
        const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
        const int ix = static_cast<int>(fx), iy = static_cast<int>(fy), iz = static_cast<int>(fz);
        const float tx = Smooth(x - fx), ty = Smooth(y - fy), tz = Smooth(z - fz);
        float c[2][2];
        for (int dz = 0; dz < 2; ++dz)
        {
            for (int dy = 0; dy < 2; ++dy)
            {
                const float a = Lattice(ix, iy + dy, iz + dz), b = Lattice(ix + 1, iy + dy, iz + dz);
                c[dz][dy] = a + (b - a) * tx;
            }
        }
        const float front = c[0][0] + (c[0][1] - c[0][0]) * ty, back = c[1][0] + (c[1][1] - c[1][0]) * ty;
        return front + (back - front) * tz;
    }

    // 1-D value noise in [0, 1] (UDS's warm-up flicker is a PerlinNoise1D of time).
    float ValueNoise1(float x)
    {
        const float f = std::floor(x);
        const int i = static_cast<int>(f);
        const float a = Lattice(i, 0x51, 0x7c), b = Lattice(i + 1, 0x51, 0x7c);
        return a + (b - a) * Smooth(x - f);
    }

    constexpr float kDelayCellMetres = 10.0f; // a street's lamps 20 m apart differ; a lamp and its bulb do not
    constexpr float kFlickerHz = 12.0f;
}

LampSwitch LampSwitchFromName(std::string_view name)
{
    const auto is = [&name](std::string_view word) {
        if (name.size() != word.size()) { return false; }
        for (std::size_t i = 0; i < word.size(); ++i)
        {
            const char c = name[i] >= 'A' && name[i] <= 'Z' ? static_cast<char>(name[i] - 'A' + 'a') : name[i];
            if (c != word[i]) { return false; }
        }
        return true;
    };
    if (is("night")) { return LampSwitch::Night; }
    if (is("day")) { return LampSwitch::Day; }
    return LampSwitch::Always;
}

const char* LampSwitchName(LampSwitch lampSwitch)
{
    switch (lampSwitch)
    {
    case LampSwitch::Night: return "night";
    case LampSwitch::Day: return "day";
    case LampSwitch::Always: break;
    }
    return "always";
}

bool NightLamps::Tick(double deltaSeconds, float sunElevationDeg, bool clockSetByHand, const Params& params)
{
    params_ = params;
    clock_ += std::max(deltaSeconds, 0.0);
    const bool night = sunElevationDeg < params.sunElevationDeg;
    if (started_ && night == night_) { return false; }
    // The first frame, and any clock set by hand, settle at once: a level opens with its lamps already as the time
    // says, and dragging the time slider does not start a warm-up at every frame.
    switchedAt_ = (!started_ || clockSetByHand) ? -1.0e30 : clock_;
    night_ = night;
    started_ = true;
    return true;
}

LampLabel LampLabelOf(std::string_view name)
{
    if (name.empty()) { return 0; }
    std::lock_guard<std::mutex> lock(LabelMutex());
    std::vector<std::string>& names = LabelNames();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        if (names[i] == name) { return static_cast<LampLabel>(i + 1); }
    }
    if (names.size() >= 0xfffeu) { return 0; } // never: a level names a handful
    names.emplace_back(name);
    return static_cast<LampLabel>(names.size());
}

std::string LampLabelName(LampLabel label)
{
    if (label == 0) { return {}; }
    std::lock_guard<std::mutex> lock(LabelMutex());
    const std::vector<std::string>& names = LabelNames();
    return label <= names.size() ? names[label - 1u] : std::string();
}

void NightLamps::HoldLabels(bool held)
{
    labelsHeld_ = held;
    labels_.clear(); // held: all dark until switched on; released: none read
}

void NightLamps::SetLabel(LampLabel label, bool on, bool instant)
{
    if (label == 0) { return; }
    if (labels_.size() <= label) { labels_.resize(static_cast<std::size_t>(label) + 1u); }
    LabelState& state = labels_[label];
    if (state.on == on) { return; }
    state.on = on;
    state.switchedAt = on && !instant ? clock_ : -1.0e30;
}

bool NightLamps::LabelOn(LampLabel label) const
{
    if (!labelsHeld_ || label == 0) { return true; }
    return label < labels_.size() && labels_[label].on;
}

float NightLamps::LabelLevel(LampLabel label, const Math::float3& position) const
{
    if (!labelsHeld_ || label == 0) { return 1.0f; }
    if (label >= labels_.size() || !labels_[label].on) { return 0.0f; } // goes out at once, as a night lamp at sunrise
    return WarmUp(clock_ - labels_[label].switchedAt, position);
}

float NightLamps::Level(LampSwitch lampSwitch, const Math::float3& position) const
{
    if (lampSwitch == LampSwitch::Always) { return 1.0f; }
    const bool on = (lampSwitch == LampSwitch::Night) == night_;
    if (on) { return WarmUp(clock_ - switchedAt_, position); }
    const float delay = std::max(params_.randomDelaySec, 0.0f) *
                        ValueNoise3(position.x / kDelayCellMetres, position.y / kDelayCellMetres, position.z / kDelayCellMetres);
    return clock_ - switchedAt_ - delay < 0.0 ? 1.0f : 0.0f;
}

float NightLamps::WarmUp(double sinceSwitch, const Math::float3& position) const
{
    const float delay = std::max(params_.randomDelaySec, 0.0f) *
                        ValueNoise3(position.x / kDelayCellMetres, position.y / kDelayCellMetres, position.z / kDelayCellMetres);
    const double t = sinceSwitch - delay;
    if (t < 0.0) { return 0.0f; }
    if (params_.turnOnSec <= 0.0f || t >= params_.turnOnSec) { return 1.0f; }
    const float a = static_cast<float>(t / params_.turnOnSec);
    float level = std::pow(a, std::max(params_.turnOnExponent, 0.01f));
    if (params_.turnOnFlicker > 0.0f)
    {
        // A function of the time since THIS item came on: a lamp and its bulb, starting together, flicker together.
        level *= 1.0f - std::min(params_.turnOnFlicker, 1.0f) * ValueNoise1(static_cast<float>(t) * kFlickerHz) * (1.0f - a);
    }
    return std::clamp(level, 0.0f, 1.0f);
}

void NightLamps::Register(GBufferRenderable* object)
{
    std::vector<GBufferRenderable*>& objects = Registry();
    if (object && std::find(objects.begin(), objects.end(), object) == objects.end()) { objects.push_back(object); }
}

void NightLamps::Unregister(GBufferRenderable* object)
{
    std::vector<GBufferRenderable*>& objects = Registry();
    objects.erase(std::remove(objects.begin(), objects.end(), object), objects.end());
}

const std::vector<GBufferRenderable*>& NightLamps::Registered()
{
    return Registry();
}
