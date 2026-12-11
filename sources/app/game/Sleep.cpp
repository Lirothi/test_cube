#include "app/game/Sleep.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>

#include "app/game/Job.h"            // LevelGameData: the tents, kSleepReach
#include "app/scene/TimeOfDay.h"     // SunElevationAtHours, TimeOfDaySettings
#include "core/logging/Log.h"
#include "rendering/debug/DebugDraw.h"

namespace game
{
namespace
{
constexpr double kWokeSeconds = 2.5; // "06:12 -- DAWN" stays on screen (the wall's s, as a status)

double SteadySeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

const char* SleepUntilName(SleepUntil until)
{
    switch (until)
    {
    case SleepUntil::Dawn: return "dawn";
    case SleepUntil::Noon: return "noon";
    case SleepUntil::Dusk: return "dusk";
    default: return "midnight";
    }
}

float SleepHours(const TimeOfDaySettings& settings, SleepUntil until)
{
    if (until == SleepUntil::Noon) { return 12.0f; }
    if (until == SleepUntil::Midnight) { return 0.0f; }
    // The minute the sun crosses the lamps' switch on the level's day: up for dawn (the lamps out), down for dusk (on).
    const double switchDeg = settings.lampSunElevationDeg;
    const bool up = until == SleepUntil::Dawn;
    bool wasUp = SunElevationAtHours(settings, 0.0) >= switchDeg;
    for (int minute = 1; minute <= 24 * 60; ++minute)
    {
        const double hours = minute / 60.0;
        const bool isUp = SunElevationAtHours(settings, hours) >= switchDeg;
        if (isUp != wasUp && isUp == up) { return static_cast<float>(std::fmod(hours, 24.0)); }
        wasUp = isUp;
    }
    return up ? 6.0f : 18.0f; // a polar day or night: never crosses
}

bool Tent::InReach(Scene& /*scene*/, const Math::float3& feet, RenderableObject*& target) const
{
    target = nullptr; // a tent is a place
    if (!sleep_.InSession()) { return false; }
    for (const Math::float3& tent : sleep_.Tents())
    {
        const float dx = tent.x - feet.x;
        const float dz = tent.z - feet.z;
        if (dx * dx + dz * dz <= kSleepReach * kSleepReach && std::fabs(tent.y - feet.y) <= kSleepReach) { return true; }
    }
    return false;
}

bool Tent::Use(Scene& /*scene*/, RenderableObject* /*target*/) { return sleep_.OpenWindow(); }

void SleepSystem::Begin(const LevelGameData& data, const TimeOfDaySettings* clock)
{
    inSession_ = true;
    tents_ = data.tents;
    hasClock_ = clock && clock->present;
    levelHours_ = hasClock_ ? clock->timeHours : -1.0f;
    hoursNow_ = levelHours_;
    for (const SleepUntil until : kSleepChoices) { choices_[static_cast<int>(until)] = hasClock_ ? SleepHours(*clock, until) : -1.0f; }
    wanted_ = -1.0f;
    slept_ = false;
    windowOpen_ = windowFresh_ = false;
    wokeUntil_ = 0.0;
    if (!tents_.empty())
    {
        LOG_INFO(logging::LogCategory::App, "sleep: {} tent(s); the clock {} (dawn {}, dusk {})", tents_.size(), hasClock_ ? ClockText(levelHours_) : std::string("-- none in the level"),
                 hasClock_ ? ClockText(choices_[0]) : std::string("-"), hasClock_ ? ClockText(choices_[2]) : std::string("-"));
    }
}

float SleepSystem::End()
{
    const float back = slept_ && hasClock_ ? levelHours_ : -1.0f;
    if (back >= 0.0f) { LOG_INFO(logging::LogCategory::App, "sleep: the session ends -- the clock back to the level's {}", ClockText(back)); }
    inSession_ = false;
    slept_ = false;
    wanted_ = -1.0f;
    windowOpen_ = false;
    wokeUntil_ = 0.0;
    return back;
}

bool SleepSystem::OpenWindow()
{
    if (!inSession_) { return false; }
    if (!windowOpen_) { windowFresh_ = true; }
    windowOpen_ = true;
    LOG_INFO(logging::LogCategory::App, "sleep: the tent's window is open (the clock {})", hasClock_ ? ClockText(hoursNow_) : std::string("-- none"));
    return true;
}

bool SleepSystem::Sleep(SleepUntil until, std::string* why)
{
    return SleepAt(choices_[static_cast<int>(until)], SleepUntilName(until), why);
}

bool SleepSystem::SleepAt(float hours, const char* what, std::string* why)
{
    const auto refuse = [&](const char* text) {
        LOG_WARNING(logging::LogCategory::App, "sleep: not slept ({}) -- {}", what, text);
        if (why) { *why = text; }
        return false;
    };
    if (!inSession_) { return refuse("no play session"); }
    if (!hasClock_ || hours < 0.0f) { return refuse("the level has no time of day: nothing to sleep through"); }
    wanted_ = static_cast<float>(std::fmod(std::max(hours, 0.0f), 24.0f));
    windowOpen_ = false;
    LOG_INFO(logging::LogCategory::App, "sleep: {} -> {} ({})", ClockText(hoursNow_), ClockText(wanted_), what);
    wchar_t text[64];
    const std::string clock = ClockText(wanted_);
    std::swprintf(text, sizeof(text) / sizeof(text[0]), L"%hs  --  %hs", clock.c_str(), what);
    wokeText_ = text;
    for (wchar_t& c : wokeText_) { c = static_cast<wchar_t>(std::towupper(c)); }
    wokeUntil_ = SteadySeconds() + kWokeSeconds;
    return true;
}

float SleepSystem::TakeWanted()
{
    const float wanted = wanted_;
    wanted_ = -1.0f;
    if (wanted >= 0.0f)
    {
        slept_ = true;
        hoursNow_ = wanted;
    }
    return wanted;
}

std::wstring SleepSystem::BigText() const
{
    return inSession_ && SteadySeconds() < wokeUntil_ ? wokeText_ : std::wstring();
}

void SleepSystem::OnDebugDraw(DebugDrawSystem& draw) const
{
    if (!inSession_) { return; }
    for (const Math::float3& tent : tents_) // a post at each tent, as at a board
    {
        draw.AddBox(Math::float3(tent.x, tent.y + 3.0f, tent.z), Math::float3(0.12f, 0.6f, 0.12f), Math::quat(), Math::float4(0.6f, 0.7f, 1.0f, 0.5f), false);
    }
}

std::string SleepSystem::ReadoutJson() const
{
    char item[400];
    std::snprintf(item, sizeof(item),
                  ",\"sleep\":{\"session\":%s,\"tents\":%zu,\"window\":%s,\"clock\":%s,\"levelHours\":%.3f,\"hours\":%.3f,\"slept\":%s,"
                  "\"dawn\":%.3f,\"noon\":%.3f,\"dusk\":%.3f,\"midnight\":%.3f}",
                  inSession_ ? "true" : "false", tents_.size(), windowOpen_ ? "true" : "false", hasClock_ ? "true" : "false", levelHours_, hoursNow_,
                  slept_ ? "true" : "false", choices_[0], choices_[1], choices_[2], choices_[3]);
    return item;
}
} // namespace game
