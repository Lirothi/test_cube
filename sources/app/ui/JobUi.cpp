// docs/gameplay_activities_plan.md J2: the job board and a job's result -- windows of the play session (ImGui, the
// frame's), JobSystem's members as the race's windows are Race's (app/ui/RaceUi.cpp; R18.4: the game calls no ImGui).
// Enter or Close closes either (Enter is the UI library's for the whole frame: with the race's results up too, one
// Enter closes both).
#include "app/game/JobSystem.h"
#include "app/game/Race.h"
#include "app/game/RaceText.h" // LapText
#include "imgui.h"

namespace game
{
void JobSystem::OnDrawUi(const SessionFrame& /*frame*/)
{
    if (!inSession_) { return; }
    const ImGuiIO& io = ImGui::GetIO();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    const long long coins = profile_.IsOpen() ? static_cast<long long>(profile_.Data().coins) : 0;

    if (boardOpen_)
    {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.42f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (boardFresh_)
        {
            ImGui::SetNextWindowFocus(); // Enter is the window's
            boardFresh_ = false;
        }
        bool close = false;
        if (ImGui::Begin("Job board", nullptr, flags))
        {
            ImGui::Text("Coins: %lld", coins);
            const Job* taken = Active();
            if (taken)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("   taken: %s", taken->Title().c_str());
            }
            ImGui::Separator();
            if (jobs_.empty()) { ImGui::TextDisabled("No jobs on this level."); }
            else if (ImGui::BeginTable("jobs", 7, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
            {
                ImGui::TableSetupColumn("#");
                ImGui::TableSetupColumn("Job");
                ImGui::TableSetupColumn("Kind");
                ImGui::TableSetupColumn("Reward");
                ImGui::TableSetupColumn("Best");
                ImGui::TableSetupColumn("Medal");
                ImGui::TableSetupColumn("");
                ImGui::TableHeadersRow();
                for (std::size_t i = 0; i < jobs_.size(); ++i)
                {
                    const Job& job = jobs_[i];
                    const JobRecord record = RecordOf(job);
                    std::string why;
                    const bool available = Available(i, &why);
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::TableNextRow();
                    if (taken == &job) { ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.25f, 0.45f, 0.25f, 0.65f))); }
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", i + 1);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(job.Title().c_str());
                    if (record.done)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("done");
                    }
                    ImGui::TableNextColumn();
                    if (job.kind == JobKind::Unknown) { ImGui::TextDisabled("%s", job.kindName.c_str()); }
                    else { ImGui::Text("%s, %d lap%s", JobKindTitle(job.kind), job.laps, job.laps == 1 ? "" : "s"); }
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", job.reward);
                    ImGui::TableNextColumn();
                    if (record.best > 0.0f) { ImGui::TextUnformatted(LapText(record.best).c_str()); }
                    else { ImGui::TextDisabled("-"); }
                    ImGui::TableNextColumn();
                    if (job.kind == JobKind::TimeTrial && record.medal != Medal::None) { ImGui::TextUnformatted(MedalName(record.medal)); }
                    else { ImGui::TextDisabled("-"); }
                    ImGui::TableNextColumn();
                    if (taken == &job)
                    {
                        if (ImGui::Button("Abandon")) { Abandon("the board"); }
                    }
                    else if (taken) { ImGui::TextDisabled("one job at a time"); }
                    else if (available)
                    {
                        if (ImGui::Button("Take")) { Accept(static_cast<int>(i) + 1); } // closes the board
                    }
                    else { ImGui::TextDisabled("%s", why.c_str()); }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::Separator();
            close = ImGui::Button("Close") || enter;
            ImGui::SameLine();
            ImGui::TextDisabled("Enter. A race or a time trial runs from its course's start zone, at a boat's helm. J twice drops the job taken.");
        }
        ImGui::End();
        if (close) { boardOpen_ = false; }
    }

    if (resultOpen_ && outcome_.valid)
    {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.88f), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        if (resultFresh_)
        {
            if (!race_.ResultsOpen()) { ImGui::SetNextWindowFocus(); } // the race's results have it otherwise
            resultFresh_ = false;
        }
        bool close = false;
        if (ImGui::Begin("Job result", nullptr, flags))
        {
            const Outcome& o = outcome_;
            ImGui::Text("'%s' (%s)", o.title.c_str(), JobKindTitle(o.kind));
            if (o.finished)
            {
                if (o.kind == JobKind::Race) { ImGui::Text("P%d of %d, %s", o.place, o.of, LapText(o.time).c_str()); }
                else { ImGui::Text("%s on %s", LapText(o.time).c_str(), o.boat.c_str()); }
                if (o.missed > 0 || o.penalty > 0.0f)
                {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%d gate%s missed, +%.1f s in it)", o.missed, o.missed == 1 ? "" : "s", o.penalty);
                }
                if (o.kind == JobKind::TimeTrial)
                {
                    ImGui::Text("Medal: %s", MedalName(o.pay.medal));
                    ImGui::SameLine();
                    ImGui::TextDisabled("(held before: %s; best before %s)", MedalName(o.medalBefore), LapText(o.bestBefore).c_str());
                }
            }
            else { ImGui::TextUnformatted("Did not finish."); }
            ImGui::Separator();
            if (o.pay.coins > 0) { ImGui::Text("+%lld coins", static_cast<long long>(o.pay.coins)); }
            else { ImGui::TextUnformatted("No coins"); }
            ImGui::SameLine();
            ImGui::TextDisabled("-- %s", o.pay.why.c_str());
            ImGui::Text("Coins: %lld", static_cast<long long>(o.coins));
            ImGui::Separator();
            close = ImGui::Button("Close") || enter;
            ImGui::SameLine();
            ImGui::TextDisabled("Enter. The board has the next job.");
        }
        ImGui::End();
        if (close) { resultOpen_ = false; }
    }
}
} // namespace game
