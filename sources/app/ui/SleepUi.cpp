// docs/gameplay_activities_plan.md J5: the tent's "Sleep until" -- a window of the play session (ImGui, the frame's),
// SleepSystem's member as the job board is JobSystem's (app/ui/JobUi.cpp; R18.4: the game calls no ImGui). A choice
// sleeps (the clock is set on the next frame); Enter or Close closes it.
#include "app/game/Sleep.h"
#include "app/game/Job.h" // ClockText

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "imgui.h"

namespace game
{
void SleepSystem::OnDrawUi(const SessionFrame& /*frame*/)
{
    if (!inSession_ || !windowOpen_) { return; }
    const ImGuiIO& io = ImGui::GetIO();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.42f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (windowFresh_)
    {
        ImGui::SetNextWindowFocus(); // Enter is the window's
        windowFresh_ = false;
    }
    bool close = false;
    if (ImGui::Begin("Sleep until", nullptr, flags))
    {
        if (!hasClock_) { ImGui::TextDisabled("This place has no time of day: nothing to sleep through."); }
        else
        {
            ImGui::Text("Now %s", ClockText(hoursNow_).c_str());
            ImGui::Separator();
            static const char* const kTitles[] = { "Dawn", "Noon", "Dusk", "Midnight" };
            char labels[std::size(kSleepChoices)][48];
            float width = 0.0f; // one width, the widest label's (a fixed 160 px clipped "Midnight  00:00")
            for (const SleepUntil until : kSleepChoices)
            {
                const int i = static_cast<int>(until);
                std::snprintf(labels[i], sizeof(labels[i]), "%s  %s", kTitles[i], ClockText(choices_[i]).c_str());
                width = std::max(width, ImGui::CalcTextSize(labels[i]).x + 2.0f * ImGui::GetStyle().FramePadding.x);
            }
            for (const SleepUntil until : kSleepChoices)
            {
                const int i = static_cast<int>(until);
                if (ImGui::Button(labels[i], ImVec2(width, 0.0f))) { Sleep(until); } // closes the window
                if (i % 2 == 0) { ImGui::SameLine(); }
            }
        }
        ImGui::Separator();
        close = ImGui::Button("Close") || enter;
        ImGui::SameLine();
        ImGui::TextDisabled("Enter. Stop puts the level's time back.");
    }
    ImGui::End();
    if (close) { windowOpen_ = false; }
}
} // namespace game
