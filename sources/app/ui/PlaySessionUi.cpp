// Architecture plan R18.4 (review 10.3.6): the boat card on foot beside a boat -- moved verbatim out of
// app/game/PlaySession.cpp, so the game calls no ImGui. It stays PlaySession's member.
#include "app/game/PlaySession.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <vector>
#include <DirectXMath.h>
#include <utility>
#include "rendering/view/Camera.h"
#include "app/game/Race.h"
#include "app/game/RaceBot.h"
#include "app/game/VesselCamera.h"
#include "app/game/VesselStats.h"
#include "app/scene/Scene.h"
#include "core/logging/Log.h"
#include "input/InputManager.h"
#include "input/InputActions.h"
#include "rendering/core/Renderer.h"
#include "imgui.h"

void PlaySession::DrawBoatCard(Scene& scene)
{
    if (!playing_ || controlled_ || !possessed_ || world_.race.WatchedVessel()) { return; }
    const physics::PlayerState onFoot = scene.Player().State();
    if (!onFoot.exists) { return; }
    constexpr float kCardReach = 16.0f; // m from the hull: nearer than this its card is up
    std::vector<physics::VesselHull> hulls;
    scene.Vessels().CollectHulls(hulls);
    RenderableObject* nearest = scene.Vessels().FindVessel(onFoot.feet, 3.0f); // the one E would take
    int card = 0;
    for (const physics::VesselHull& one : hulls)
    {
        const physics::VesselHull* hull = &one;
        RenderableObject* vessel = one.object;
        if (!hull->settings || !vessel) { continue; }
        // To the rectangle of its hull on the water (World::FindVessel's distance): a boat is long.
        const float dx = onFoot.feet.x - hull->position.x;
        const float dz = onFoot.feet.z - hull->position.z;
        const float pastEnds = std::max(std::fabs(dx * hull->forward.x + dz * hull->forward.z) - hull->halfLength, 0.0f);
        const float pastSides = std::max(std::fabs(dx * hull->forward.z - dz * hull->forward.x) - hull->halfBeam, 0.0f);
        if (pastEnds * pastEnds + pastSides * pastSides > kCardReach * kCardReach) { continue; }

    // Over the boat: a point above its middle, through the frame's camera. One out of the frame has no card.
    const Camera& camera = scene.CameraRef();
    const Math::float3 over(hull->position.x, hull->position.y + 0.3f * hull->halfLength + 1.8f, hull->position.z);
    DirectX::XMFLOAT4 clip{};
    DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(DirectX::XMVectorSet(over.x, over.y, over.z, 1.0f), camera.GetViewProjMatrixNoJitter().xm()));
    if (clip.w <= 0.05f) { continue; } // behind the eye
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 at((clip.x / clip.w * 0.5f + 0.5f) * io.DisplaySize.x, (0.5f - clip.y / clip.w * 0.5f) * io.DisplaySize.y);
    if (at.x < 0.0f || at.x > io.DisplaySize.x) { continue; }

    // "models/fast_boat_13/fast_boat_13.mesh.json" -> "Fast Boat 13"
    std::string name = vessel->GetGeometryPath();
    const std::size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) { name = name.substr(slash + 1); }
    const std::size_t dot = name.find('.');
    if (dot != std::string::npos) { name = name.substr(0, dot); }
    bool start = true;
    for (char& c : name)
    {
        if (c == '_') { c = ' '; start = true; continue; }
        if (start && c >= 'a' && c <= 'z') { c = static_cast<char>(c - 'a' + 'A'); }
        start = false;
    }

    const game::VesselStats stats = game::StatsOf(*hull->settings, hull->halfLength, hull->rudderLever);
    // Its bottom edge on that point, and the whole of it under the HUD's lines: a boat at arm's reach fills the frame.
    const float cardHeight = ImGui::GetFrameHeightWithSpacing() * 4.0f + ImGui::GetTextLineHeightWithSpacing() * 2.0f + 40.0f;
    ImGui::SetNextWindowPos(ImVec2(at.x, std::max(at.y, cardHeight + 110.0f)), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.78f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    char window[32];
    std::snprintf(window, sizeof(window), "##boat card %d", card++);
    if (ImGui::Begin(window, nullptr, flags))
    {
        ImGui::TextUnformatted(name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%.1f m, %.1f t, %.0f kN", stats.length, stats.mass * 0.001f, stats.thrust * 0.001f);
        ImGui::Separator();
        // A bar each, on one scale for every boat: what is longer is better.
        const float labels = ImGui::CalcTextSize("Acceleration").x + ImGui::GetStyle().ItemSpacing.x * 2.0f;
        const float bar = ImGui::CalcTextSize("Acceleration").x * 1.6f;
        const auto row = [labels, bar](const char* label, float share, const char* value)
        {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            ImGui::SameLine(labels);
            ImGui::ProgressBar(std::clamp(share, 0.02f, 1.0f), ImVec2(bar, 0.0f), "");
            ImGui::SameLine();
            ImGui::TextUnformatted(value);
        };
        char value[64];
        std::snprintf(value, sizeof(value), "%.0f kn", stats.topSpeed * 1.94384f);
        row("Top speed", game::TopSpeedBar(stats.topSpeed), value);
        std::snprintf(value, sizeof(value), "20 kn in %.1f s", stats.toPlane);
        row("Acceleration", game::AccelerationBar(stats.toPlane), value);
        std::snprintf(value, sizeof(value), "a %.0f m circle flat out", 2.0f * stats.turnRadius);
        row("Handling", game::HandlingBar(2.0f * stats.turnRadius), value);
        // In a sea: how deep it sits and how heavy it is, half each. A hull is out of the water -- no keel, no rudder --
        // when a wave has dropped away by about its draft (wind_test's open leg: 0.71 m is out 1-11 % of the time, 0.38-0.39 m
        // 17-22 %), and a wave throws a light hull further (its roll there: 1.9 t 15 degrees, past 15 a third of the time;
        // 5.5 and 7.5 t 9 degrees, 6-8 %). By the draft alone the light boat's bar was the yacht's.
        const float draft = stats.draft * hull->scale.y;
        std::snprintf(value, sizeof(value), "%.1f t, %.2f m deep", stats.mass * 0.001f, draft);
        row("Sea keeping", game::SeaKeeping(stats.mass, draft), value);
        ImGui::Separator();
        if (vessel == nearest) { ImGui::TextUnformatted("E   take the helm"); }
        else { ImGui::TextDisabled("Come alongside for the helm (E)"); }
    }
    ImGui::End();
    }
}
