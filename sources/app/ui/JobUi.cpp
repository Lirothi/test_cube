// docs/gameplay_activities_plan.md J2: the job board and a job's result -- windows of the play session (ImGui, the
// frame's), JobSystem's members as the race's windows are Race's (app/ui/RaceUi.cpp; R18.4: the game calls no ImGui).
// Enter or Close closes either (Enter is the UI library's for the whole frame: with the race's results up too, one
// Enter closes both).
#include "app/game/Cargo.h"    // J6: CargoSystem::DrawArrow
#include "app/game/JobSystem.h"
#include "app/game/Race.h"
#include "app/game/RaceText.h" // LapText
#include "imgui.h"
#include "rendering/view/Camera.h"

#include <DirectXMath.h>
#include <cfloat>
#include <cstdio>

#include <cmath>

namespace game
{
// J5: the board's Lights tab -- each purchase, its lamps, its price, Buy or why not.
void JobSystem::DrawLightsForSale()
{
    if (!ImGui::BeginTable("lights", 5, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) { return; }
    ImGui::TableSetupColumn("#");
    ImGui::TableSetupColumn("Lights");
    ImGui::TableSetupColumn("Lamps");
    ImGui::TableSetupColumn("Price");
    ImGui::TableSetupColumn("");
    ImGui::TableHeadersRow();
    for (std::size_t i = 0; i < jobs_.size(); ++i)
    {
        const Job& job = jobs_[i];
        if (job.kind != JobKind::Purchase) { continue; }
        std::string why;
        const bool available = Available(i, &why);
        const bool bought = Bought(job);
        ImGui::PushID(static_cast<int>(i));
        ImGui::TableNextRow();
        if (bought) { ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.45f, 0.38f, 0.15f, 0.55f))); }
        ImGui::TableNextColumn();
        ImGui::Text("%zu", i + 1);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(job.Title().c_str());
        ImGui::TableNextColumn();
        if (LampsOf(i) >= 0) { ImGui::Text("%d", LampsOf(i)); }
        else { ImGui::TextDisabled("-"); }
        ImGui::TableNextColumn();
        ImGui::Text("%d", job.price);
        ImGui::TableNextColumn();
        if (bought) { ImGui::TextUnformatted("lit"); }
        else if (available)
        {
            if (ImGui::Button("Buy")) { Accept(static_cast<int>(i) + 1); }
        }
        else { ImGui::TextDisabled("%s", why.c_str()); }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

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
            if (!bought_.empty())
            {
                ImGui::SameLine();
                ImGui::TextDisabled("   bought: %s", bought_.c_str());
            }
            ImGui::Separator();
            std::size_t sales = 0;
            for (const Job& job : jobs_) { sales += job.kind == JobKind::Purchase ? 1u : 0u; }
            const std::size_t errands = jobs_.size() - sales;
            // J5: the jobs, and the lights for sale on a tab of their own -- tabs only when the board has both (a board
            // that only sells shows its lights).
            bool showJobs = errands > 0 || sales == 0;
            bool showLights = !showJobs;
            const bool tabs = sales > 0 && errands > 0 && ImGui::BeginTabBar("board");
            if (tabs)
            {
                showJobs = ImGui::BeginTabItem("Jobs");
                if (showJobs) { ImGui::EndTabItem(); }
                showLights = ImGui::BeginTabItem("Lights");
                if (showLights) { ImGui::EndTabItem(); }
                ImGui::EndTabBar();
            }
            if (showLights) { DrawLightsForSale(); }
            if (showJobs && errands == 0) { ImGui::TextDisabled("No jobs on this level."); }
            else if (showJobs && ImGui::BeginTable("jobs", 7, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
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
                    if (job.kind == JobKind::Purchase) { continue; } // the Lights tab's
                    const JobRecord record = RecordOf(job);
                    std::string why;
                    const bool available = Available(i, &why);
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::TableNextRow();
                    if (taken == &job) { ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.25f, 0.45f, 0.25f, 0.65f))); }
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", i + 1);
                    ImGui::TableNextColumn();
                    // One that cannot be taken now -- its hours, a job before it -- grey, the reason in its last column.
                    if (available || taken == &job) { ImGui::TextUnformatted(job.Title().c_str()); }
                    else { ImGui::TextDisabled("%s", job.Title().c_str()); }
                    if (job.hoursFrom >= 0.0f)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s-%s", ClockText(job.hoursFrom).c_str(), ClockText(job.hoursTo).c_str());
                    }
                    if (record.done)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("done");
                    }
                    ImGui::TableNextColumn();
                    if (job.kind == JobKind::Unknown) { ImGui::TextDisabled("%s", job.kindName.c_str()); }
                    else if (IsCargoJob(job.kind))
                    {
                        ImGui::Text("%s, %d box%s", JobKindTitle(job.kind), job.cargo, job.cargo == 1 ? "" : "es");
                        if (job.timeLimit > 0.0f)
                        {
                            ImGui::SameLine();
                            ImGui::TextDisabled("%d:%02d", static_cast<int>(job.timeLimit) / 60, static_cast<int>(job.timeLimit) % 60);
                        }
                    }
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
            ImGui::TextDisabled(showLights ? "Enter. Bought lights burn from now on, every time you play."
                                           : "Enter. A race or a time trial runs from its course's start zone, at a boat's helm; a delivery loads in its zone, "
                                             "a boat at the helm lying still; a salvage's boxes are taken up lying still by each. J twice drops the job taken.");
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
            if (IsCargoJob(o.kind))
            {
                const int seconds = static_cast<int>(std::lround(o.time));
                if (!o.inTime) { ImGui::TextUnformatted("Out of time."); }
                else { ImGui::Text("%d of %d box%s handed over in %d:%02d on %s", o.delivered, o.cargo, o.cargo == 1 ? "" : "es", seconds / 60, seconds % 60, o.boat.c_str()); }
                if (o.shed > 0)
                {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%d shed on the way)", o.shed);
                }
            }
            else if (o.finished)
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

namespace
{
// A mark over a place of the world when it is on screen, else an arrow at the screen's edge toward it; its label, and how far
// it lies from `from`.
void MarkPlace(const Camera& camera, const Math::float3& target, const Math::float3& from, const char* label, ImU32 colour)
{
    const float metres = std::hypot(target.x - from.x, target.z - from.z);
    DirectX::XMFLOAT4 clip{};
    DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(DirectX::XMVectorSet(target.x, target.y, target.z, 1.0f), camera.GetViewProjMatrixNoJitter().xm()));
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 half(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
    const float w = std::fabs(clip.w) > 1.0e-4f ? std::fabs(clip.w) : 1.0e-4f;
    float x = clip.x / w;
    float y = -clip.y / w; // screen y grows down
    const bool behind = clip.w <= 0.05f;
    // What lies behind is pointed to along the bottom edge, on its own side: w is taken absolute, so clip.x's sign is already
    // the side (mirrored, a zone behind on the right was pointed to on the left, and a chase camera's pitch put it on the top
    // edge, over the HUD's lines: 2026-12-11).
    if (behind) { y = std::max(1.0f, std::fabs(x)); }
    ImDrawList* list = ImGui::GetForegroundDrawList();
    char text[64];
    std::snprintf(text, sizeof(text), "%s %.0f m", label, metres);
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 1.3f;
    const ImVec2 textSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    constexpr float kMargin = 0.88f;
    if (!behind && std::fabs(x) <= kMargin && std::fabs(y) <= kMargin)
    {
        const ImVec2 at(half.x + x * half.x, half.y + y * half.y);
        list->AddTriangleFilled(ImVec2(at.x - 12.0f, at.y - 22.0f), ImVec2(at.x + 12.0f, at.y - 22.0f), ImVec2(at.x, at.y - 4.0f), colour);
        list->AddText(font, size, ImVec2(at.x - 0.5f * textSize.x, at.y - 26.0f - textSize.y), colour, text);
        return;
    }
    const float reach = std::max(std::fabs(x), std::fabs(y)) / kMargin;
    const ImVec2 edge(half.x + x / reach * half.x, half.y + y / reach * half.y);
    const float length = std::sqrt(x * x + y * y);
    const ImVec2 d(x / length, y / length);
    const ImVec2 n(-d.y, d.x);
    list->AddTriangleFilled(ImVec2(edge.x + d.x * 26.0f, edge.y + d.y * 26.0f), ImVec2(edge.x + n.x * 14.0f, edge.y + n.y * 14.0f),
                            ImVec2(edge.x - n.x * 14.0f, edge.y - n.y * 14.0f), colour);
    list->AddText(font, size, ImVec2(edge.x - d.x * (0.5f * textSize.x + 20.0f) - 0.5f * textSize.x, edge.y - d.y * (0.5f * textSize.y + 20.0f) - 0.5f * textSize.y),
                  colour, text);
}
} // namespace

void CargoSystem::DrawArrow(const Camera& camera) const
{
    // §3.5: where the cargo's next thing is, from the boat at the helm (the camera without one) -- the zone its boxes wait in;
    // then the nearest box afloat while there is a slot for it, and the zone the ones aboard go to.
    const bool waiting = status_.phase == CargoStatus::Phase::Waiting;
    if (!waiting && status_.phase != CargoStatus::Phase::Loaded) { return; }
    const Math::float3 from = helmKnown_ ? helmAt_ : camera.GetPosition();
    const Math::float3 over(0.0f, 2.0f, 0.0f);
    if (waiting)
    {
        if (!status_.inZone) { MarkPlace(camera, from_.centre + over, from, status_.salvage ? "SALVAGE" : "LOAD", IM_COL32(90, 240, 120, 235)); }
        return;
    }
    const Math::float3* nearest = nullptr;
    float nearestAway = 0.0f;
    for (const Math::float3& box : status_.afloatAt)
    {
        const float away = std::hypot(box.x - from.x, box.z - from.z);
        if (!nearest || away < nearestAway)
        {
            nearest = &box;
            nearestAway = away;
        }
    }
    if (nearest && status_.held < status_.slots) { MarkPlace(camera, *nearest + Math::float3(0.0f, 0.6f, 0.0f), from, "BOX", IM_COL32(255, 230, 90, 235)); }
    if (status_.held > 0 && !status_.inZone) { MarkPlace(camera, to_.centre + over, from, "DELIVER", IM_COL32(255, 150, 50, 235)); }
}
} // namespace game
