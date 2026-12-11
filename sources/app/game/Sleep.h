#pragma once
// docs/gameplay_activities_plan.md §3.6, J5: sleeping in a tent -- any object with "sleep": true. E within 3 m of it (or
// job.sleep) and the player sleeps until dawn, noon, dusk or midnight of the level's day: the clock is SET, as a hand sets
// it (tod.time), so the night lamps switch at once. In Play the clock stands as the level has it (§8, В2) -- only the
// tent moves it; Stop puts back the time the session began with. Only the hour: the date stays (its moon with it).
//
// Dawn and dusk are where the sun crosses the night lamps' switch (TimeOfDaySettings::lampSunElevationDeg) on the level's
// date and place: woken at dawn the lamps are out, at dusk they burn. A level that never crosses it (a polar day) takes
// 6:00 and 18:00. A level without a time of day has nothing to sleep through: the tent says so.
#include <cstdint>
#include <string>
#include <vector>

#include "app/game/Control.h"
#include "app/game/GameSystem.h"
#include "core/math/Math.h"

struct TimeOfDaySettings;

namespace game
{
class SleepSystem;

// A tent as the interact key sees it: a place, its key opens the window.
class Tent final : public Interactable
{
public:
    explicit Tent(SleepSystem& sleep) : sleep_(sleep) {}
    const char* Name() const override { return "tent"; }
    bool InReach(Scene& scene, const Math::float3& feet, RenderableObject*& target) const override;
    const wchar_t* Prompt() const override { return L"E SLEEP"; }
    Controllable* Controls() override { return nullptr; }
    bool Use(Scene& scene, RenderableObject* target) override;

private:
    SleepSystem& sleep_;
};

enum class SleepUntil : std::uint8_t
{
    Dawn,
    Noon,
    Dusk,
    Midnight,
};
inline constexpr SleepUntil kSleepChoices[] = { SleepUntil::Dawn, SleepUntil::Noon, SleepUntil::Dusk, SleepUntil::Midnight };
const char* SleepUntilName(SleepUntil until); // "dawn", "noon", "dusk", "midnight"
// The clock (0..24) each is on the level's day and place.
float SleepHours(const TimeOfDaySettings& settings, SleepUntil until);

class SleepSystem final : public GameSystem
{
public:
    SleepSystem() : tent_(*this) {}
    SleepSystem(const SleepSystem&) = delete;
    SleepSystem& operator=(const SleepSystem&) = delete;

    const char* Name() const override { return "sleep"; }
    // PlayWorld.cpp (Scene.h's reach): the level's clock read as the session begins; put back as it ends, if slept; a
    // sleep asked for is the clock set on the next frame.
    void OnSessionBegin(Scene& scene, const LevelGameData& data) override;
    void OnSessionEnd(Scene& scene) override;
    void OnFrame(Scene& scene, float deltaTime) override;
    void OnLevelGone() override { windowOpen_ = false; }
    void OnDrawUi(const SessionFrame& frame) override; // app/ui/SleepUi.cpp
    void OnDebugDraw(DebugDrawSystem& draw) const override;
    std::wstring BigText() const override;
    bool WantsCursor() const override { return windowOpen_; }

    // The hooks' bodies, for a check that has no scene: the level's tents and its clock (null: none) as a session begins,
    // its end -- the clock to put back, < 0 when nothing is (no sleep, no clock).
    void Begin(const LevelGameData& data, const TimeOfDaySettings* clock);
    float End();

    Interactable& TentRef() { return tent_; }
    const std::vector<Math::float3>& Tents() const { return tents_; }
    bool InSession() const { return inSession_; }
    // The window (E at a tent). False outside a session.
    bool OpenWindow();
    void CloseWindow() { windowOpen_ = false; }
    bool WindowOpen() const { return windowOpen_; }
    // Sleep until a choice of the window, or a clock time (job.sleep:<h>): the next frame sets the clock. False, and why:
    // no session, no time of day in the level.
    bool Sleep(SleepUntil until, std::string* why = nullptr);
    bool SleepAt(float hours, const char* what, std::string* why = nullptr);
    // The clock the frame is to set, taken (< 0: none).
    float TakeWanted();
    // What the window offers: each choice's clock (< 0: no time of day).
    float ChoiceHours(SleepUntil until) const { return choices_[static_cast<int>(until)]; }
    // get_readouts' "sleep" block.
    std::string ReadoutJson() const;

private:
    Tent tent_;
    std::vector<Math::float3> tents_;
    bool inSession_ = false;
    bool hasClock_ = false;
    float levelHours_ = -1.0f;     // the clock the session began with: Stop puts it back
    float hoursNow_ = -1.0f;       // the clock last read
    float choices_[4] = { -1.0f, -1.0f, -1.0f, -1.0f };
    float wanted_ = -1.0f;         // a sleep asked for, not yet the clock's
    bool slept_ = false;
    bool windowOpen_ = false;
    bool windowFresh_ = false;
    std::wstring wokeText_;
    double wokeUntil_ = 0.0;       // the steady clock's s the "woke at" text stays on screen until
};
} // namespace game
