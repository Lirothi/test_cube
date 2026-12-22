// Architecture plan R18.4 (review 10.3.6): the race's drawing -- the labels over the boats, the bots' cards, the
// results window -- moved verbatim out of app/game/Race.cpp, so the game calls no ImGui. They stay Race's members.
#include "app/game/Race.h"
#include "app/game/RaceText.h" // LapText
#include "app/ui/PlaceMark.h"
#include "app/scene/VesselSystem.h" // R14.3b: the boats
#include "core/vfs/Vfs.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <DirectXMath.h>
#include "rendering/view/Camera.h"
#include "core/logging/Log.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "rendering/debug/DebugDraw.h"
#include "rendering/renderables/RenderableObject.h"
#include "imgui.h"

namespace game
{
    namespace
    {
        constexpr float kLabelSeconds = 8.0f; // into the race the boats still wear who they are
    }

    void Race::DrawLabels(const Camera& camera) const
    {
        if (!active_ || racers_.empty() || chase_) { return; } // a chase has its own mark (DrawChaseMark)
        if (phase_ != Phase::Countdown && !(phase_ == Phase::Racing && clock_ < kLabelSeconds)) { return; }
        ImDrawList* list = ImGui::GetForegroundDrawList();
        const ImGuiIO& io = ImGui::GetIO();
        ImFont* font = ImGui::GetFont();
        const float big = ImGui::GetFontSize() * 1.7f;
        const float fine = ImGui::GetFontSize();
        for (const Racer& racer : racers_)
        {
            const physics::VesselHull* hull = HullOf(racer.vessel);
            if (!hull) { continue; }
            const Math::float3 over(hull->position.x, hull->position.y + 0.3f * hull->halfLength + 2.2f, hull->position.z);
            DirectX::XMFLOAT4 clip{};
            DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(DirectX::XMVectorSet(over.x, over.y, over.z, 1.0f), camera.GetViewProjMatrixNoJitter().xm()));
            if (clip.w <= 0.05f) { continue; }
            const ImVec2 at((clip.x / clip.w * 0.5f + 0.5f) * io.DisplaySize.x, (0.5f - clip.y / clip.w * 0.5f) * io.DisplaySize.y);
            if (at.x < 0.0f || at.x > io.DisplaySize.x || at.y < 0.0f || at.y > io.DisplaySize.y) { continue; }
            const char* level = racer.difficulty < 0 ? "YOU" : (racer.difficulty == 0 ? "EASY" : (racer.difficulty == 1 ? "MEDIUM" : "HARD"));
            const ImU32 colour = racer.difficulty < 0 ? IM_COL32(255, 255, 255, 255)
                                 : (racer.difficulty == 0 ? IM_COL32(110, 230, 120, 255) : (racer.difficulty == 1 ? IM_COL32(250, 215, 70, 255) : IM_COL32(255, 95, 80, 255)));
            const ImVec2 levelSize = font->CalcTextSizeA(big, FLT_MAX, 0.0f, level);
            const ImVec2 nameSize = font->CalcTextSizeA(fine, FLT_MAX, 0.0f, racer.name.c_str());
            const float width = std::max(levelSize.x, nameSize.x) + 16.0f;
            const float height = levelSize.y + nameSize.y + 10.0f;
            const ImVec2 corner(at.x - 0.5f * width, at.y - height);
            list->AddRectFilled(corner, ImVec2(corner.x + width, corner.y + height), IM_COL32(20, 30, 40, 170), 4.0f);
            list->AddText(font, big, ImVec2(at.x - 0.5f * levelSize.x, corner.y + 4.0f), colour, level);
            list->AddText(font, fine, ImVec2(at.x - 0.5f * nameSize.x, corner.y + 5.0f + levelSize.y), IM_COL32(225, 230, 235, 255), racer.name.c_str());
        }
    }

    void Race::DrawChaseMark(const Camera& camera) const
    {
        const Racer* runaway = Runaway();
        const Racer* player = PlayerRacer();
        if (!runaway || !player || (phase_ != Phase::Countdown && phase_ != Phase::Racing)) { return; }
        const physics::VesselHull* away = HullOf(runaway->vessel);
        const physics::VesselHull* mine = HullOf(player->vessel);
        if (!away || !mine) { return; }
        const Math::float3 over(away->position.x, away->position.y + 0.3f * away->halfLength + 2.2f, away->position.z);
        const bool held = chaseHeld_ > 0.0f;
        const bool goingBy = !held && phase_ == Phase::Racing && chaseDistance_ <= ChaseRuleRef().range; // in reach, too slow for it
        MarkPlace(camera, over, mine->position, held ? "HOLD IT" : goingBy ? "KEEP UP" : "CATCH IT", held ? IM_COL32(110, 240, 120, 240) : IM_COL32(255, 95, 80, 240));
    }

    void Race::DrawBotCards(const Camera& camera) const
    {
        if (!active_ || BotSettingsRef().debug < 0.5f) { return; }
        ImDrawList* list = ImGui::GetForegroundDrawList();
        const ImGuiIO& io = ImGui::GetIO();
        ImFont* font = ImGui::GetFont();
        const float size = ImGui::GetFontSize();
        const float line = size + 2.0f;
        const auto slowedText = [](char by) {
            switch (by)
            {
            case 'c': return "its cap";
            case 'p': return "its plan";
            case 'l': return "its line";
            case 'a': return "the turn it needs";
            case 'r': return "coming round";
            case 'j': return "joining";
            default: return "";
            }
        };
        const RenderableObject* watched = WatchedVessel();
        const auto card = [&](const RaceBot& bot, const physics::VesselHull& hull, const std::string& name, bool docked)
        {
            const RaceBot::Status& s = bot.GetStatus();
            const Math::float3 over(hull.position.x, hull.position.y + 0.3f * hull.halfLength + 4.0f, hull.position.z);
            DirectX::XMFLOAT4 clip{};
            DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(DirectX::XMVectorSet(over.x, over.y, over.z, 1.0f), camera.GetViewProjMatrixNoJitter().xm()));
            if (clip.w <= 0.05f) { return; }
            ImVec2 at((clip.x / clip.w * 0.5f + 0.5f) * io.DisplaySize.x, (0.5f - clip.y / clip.w * 0.5f) * io.DisplaySize.y);
            char text[7][128];
            int lines = 0;
            std::snprintf(text[lines++], 128, "%s  gate %d  lap %d", name.c_str(), s.nextGate, s.lap);
            std::snprintf(text[lines++], 128, "%.1f m/s -> %.1f  (%s)", s.speed, s.target, slowedText(s.slowedBy));
            std::snprintf(text[lines++], 128, "throttle %+.2f  %s", s.order.throttle, s.throttleBy);
            std::snprintf(text[lines++], 128, "rudder %+.2f  %s", s.order.rudder, s.rudderBy);
            std::snprintf(text[lines++], 128, "grip %.2f  wash to grip %.2f  off line %+.1f m", s.gripSeen, s.washThrottle, s.crossTrack);
            if (s.planned) { std::snprintf(text[lines++], 128, "plan %.1f s + %.1f s it cannot do, gate at %+.1f m", s.planSeconds, s.planPenalty, s.planOffset); }
            const char* alarm = s.state == RaceBot::State::Reversing ? "ASTERN" : (s.recovering ? "COMING ROUND" : (s.shoal ? "SHOAL AHEAD" : nullptr));
            if (alarm) { std::snprintf(text[lines++], 128, "%s", alarm); }
            float width = 0.0f;
            for (int i = 0; i < lines; ++i) { width = std::max(width, font->CalcTextSizeA(size, FLT_MAX, 0.0f, text[i]).x); }
            width += 16.0f;
            const float height = line * static_cast<float>(lines) + 30.0f;
            // The watched bot's in the bottom-left corner (the chase camera has its boat in the middle, where the card would
            // cover the water ahead); the others' over their boats, under the HUD's lines.
            if (docked) { at = ImVec2(0.5f * width + 12.0f, io.DisplaySize.y - 12.0f); }
            at.x = std::clamp(at.x, 0.5f * width + 4.0f, io.DisplaySize.x - 0.5f * width - 4.0f);
            at.y = std::clamp(at.y, height + 130.0f, io.DisplaySize.y - 4.0f);
            const ImVec2 corner(at.x - 0.5f * width, at.y - height);
            list->AddRectFilled(corner, ImVec2(corner.x + width, corner.y + height), IM_COL32(15, 22, 30, 185), 4.0f);
            for (int i = 0; i < lines; ++i)
            {
                const bool isAlarm = alarm && i == lines - 1;
                const ImU32 colour = i == 0 ? IM_COL32(255, 255, 255, 255) : (isAlarm ? IM_COL32(255, 150, 60, 255) : IM_COL32(215, 225, 235, 255));
                list->AddText(font, size, ImVec2(corner.x + 8.0f, corner.y + 4.0f + line * static_cast<float>(i)), colour, text[i]);
            }
            // Two bars: the throttle (green ahead, red astern) and the rudder (port left, starboard right), from the middle.
            const float barY = corner.y + 8.0f + line * static_cast<float>(lines);
            const float mid = corner.x + 0.5f * width;
            const float half = 0.5f * width - 12.0f;
            list->AddRectFilled(ImVec2(corner.x + 12.0f, barY), ImVec2(corner.x + width - 12.0f, barY + 6.0f), IM_COL32(60, 70, 80, 220));
            const float t = std::clamp(s.order.throttle, -1.0f, 1.0f);
            list->AddRectFilled(ImVec2(std::min(mid, mid + t * half), barY), ImVec2(std::max(mid, mid + t * half), barY + 6.0f),
                                t >= 0.0f ? IM_COL32(90, 220, 110, 255) : IM_COL32(240, 80, 70, 255));
            list->AddRectFilled(ImVec2(corner.x + 12.0f, barY + 10.0f), ImVec2(corner.x + width - 12.0f, barY + 16.0f), IM_COL32(60, 70, 80, 220));
            const float rd = std::clamp(s.order.rudder, -1.0f, 1.0f);
            list->AddRectFilled(ImVec2(std::min(mid, mid + rd * half), barY + 10.0f), ImVec2(std::max(mid, mid + rd * half), barY + 16.0f), IM_COL32(250, 210, 80, 255));
            list->AddLine(ImVec2(mid, barY - 2.0f), ImVec2(mid, barY + 18.0f), IM_COL32(255, 255, 255, 200));
        };
        // The race's own: a boat that waits at its mooring (race.solo, or not on the grid) has nothing to decide.
        for (const Racer& racer : racers_)
        {
            if (!racer.bot || racer.bot->GetStatus().state == RaceBot::State::Idle) { continue; } // a hand at its helm decides for it
            if (const physics::VesselHull* hull = HullOf(racer.vessel)) { card(*racer.bot, *hull, racer.name, racer.vessel == watched); }
        }
    }

    void Race::DrawResults()
    {
        if (!resultsOpen_) { return; }
        const ImGuiIO& io = ImGui::GetIO();
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.45f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (resultsFresh_)
        {
            ImGui::SetNextWindowFocus(); // Enter is the window's
            resultsFresh_ = false;
        }
        if (const Racer* runaway = Runaway()) // J9: a chase has no standing
        {
            if (ImGui::Begin("Chase", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
            {
                if (chaseCaught_) { ImGui::Text("The %s is caught: %s on '%s'.", runaway->name.c_str(), LapText(result_.time).c_str(), TrackDisplayName(trackName_).c_str()); }
                else { ImGui::Text("The %s got away: it ran its %d lap%s of '%s'.", runaway->name.c_str(), laps_, laps_ == 1 ? "" : "s", TrackDisplayName(trackName_).c_str()); }
                ImGui::Separator();
                const bool close = ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
                ImGui::SameLine();
                ImGui::TextDisabled("Enter. The next start: drive out of the start zone and back into it.");
                if (close) { CloseResults(); }
            }
            ImGui::End();
            return;
        }
        const RaceSettings& settings = RaceSettingsRef();
        if (ImGui::Begin("Race results", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
        {
            ImGui::Text("Course '%s': %d laps, %d gates a lap. A gate missed at its mark costs %.0f s, further off more: up to %.0f s.",
                        TrackDisplayName(trackName_).c_str(), laps_, static_cast<int>(track_.Gates().size()), settings.missPenalty,
                        settings.missPenalty * kMissWidthsMost);
            ImGui::Separator();
            const int columns = 6 + laps_;
            if (ImGui::BeginTable("standing", columns, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
            {
                ImGui::TableSetupColumn("#");
                ImGui::TableSetupColumn("Boat");
                ImGui::TableSetupColumn("Time");
                ImGui::TableSetupColumn("Gap");
                for (int lap = 0; lap < laps_; ++lap) { ImGui::TableSetupColumn(("Lap " + std::to_string(lap + 1)).c_str()); }
                ImGui::TableSetupColumn("Best lap");
                ImGui::TableSetupColumn("Missed");
                ImGui::TableHeadersRow();
                const std::vector<const Racer*> order = Standing();
                const float best = order.empty() ? -1.0f : TimeOf(*order.front());
                for (std::size_t i = 0; i < order.size(); ++i)
                {
                    const Racer& racer = *order[i];
                    const float time = TimeOf(racer);
                    ImGui::TableNextRow();
                    if (racer.player) { ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImVec4(0.25f, 0.45f, 0.25f, 0.65f))); }
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", static_cast<int>(i) + 1);
                    ImGui::TableNextColumn();
                    ImGui::Text("%s%s", racer.name.c_str(), racer.player ? "  (you)" : "");
                    if (racer.difficulty >= 0)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", BotDifficultyName(static_cast<BotDifficulty>(racer.difficulty)));
                    }
                    ImGui::TableNextColumn();
                    if (time >= 0.0f) { ImGui::TextUnformatted(LapText(time).c_str()); }
                    else if (!WindowOpen()) { ImGui::TextDisabled("did not finish"); }
                    else { ImGui::TextDisabled("on lap %d", std::min(static_cast<int>(racer.laps.size()) + 1, laps_)); }
                    ImGui::TableNextColumn();
                    if (time >= 0.0f && i > 0 && best >= 0.0f) { ImGui::Text("+%.1f", time - best); }
                    float bestLap = -1.0f;
                    for (int lap = 0; lap < laps_; ++lap)
                    {
                        ImGui::TableNextColumn();
                        if (lap < static_cast<int>(racer.laps.size()))
                        {
                            ImGui::TextUnformatted(LapText(racer.laps[static_cast<std::size_t>(lap)]).c_str());
                            bestLap = bestLap < 0.0f ? racer.laps[static_cast<std::size_t>(lap)] : std::min(bestLap, racer.laps[static_cast<std::size_t>(lap)]);
                        }
                    }
                    ImGui::TableNextColumn();
                    if (bestLap >= 0.0f) { ImGui::TextUnformatted(LapText(bestLap).c_str()); }
                    ImGui::TableNextColumn();
                    if (racer.missed > 0) { ImGui::Text("%d  (+%.1f s)", racer.missed, settings.missPenalty * racer.missedWidths); }
                    else { ImGui::TextUnformatted("0"); }
                    if (racer.resets > 0)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("put back x%d (+%.0f s)", racer.resets, settings.resetPenalty * static_cast<float>(racer.resets));
                    }
                }
                ImGui::EndTable();
            }
            ImGui::Separator();
            const bool close = ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
            ImGui::SameLine();
            ImGui::TextDisabled("Enter. The next race: drive out of the start zone and back into it.");
            if (close) { CloseResults(); }
        }
        ImGui::End();
    }
} // namespace game
