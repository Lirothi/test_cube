// Architecture plan R18.4 (review 10.3.6): the spectator's window -- moved verbatim out of app/game/PlayWorld.cpp,
// so the game calls no ImGui. It stays SpectatorSystem's member.
#include "app/game/PlayWorld.h"
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>
#include "app/game/PlayerStartJson.h" // R6.2b: ReadPlayerKeys, kPlayerStartType
#include "app/game/RaceBot.h"         // R13.2: the spectator's window switches the bots' vision (BotSettingsRef)
#include "app/game/RaceCourseJson.h"  // ReadRaceKeys
#include "app/scene/Scene.h"
#include "app/scene/SceneObjectRegistry.h"
#include "core/logging/Log.h"
#include "ocean/OceanRenderable.h"
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/RuntimeObjects.h" // R13.1
#include "third_party/json/json.hpp"
#include "imgui.h"

namespace game
{
void SpectatorSystem::OnDrawUi(const SessionFrame& frame)
{
    // PlaySession::DrawSpectatorPanel, moved verbatim (R13.2): only in Play, so `playing_` is gone from the test.
    game::Race& race = race_;
    if (frame.atHelm || !race.WatchedVessel()) { return; }
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16.0f, 96.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.72f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    if (!ImGui::Begin("Watching a boat", nullptr, flags))
    {
        ImGui::End();
        return;
    }
    // Which boat: the racers in their places (the bot boats outside a race).
    // A radio row each (four at the most on a grid): no popup, which a frame of Play could take the focus from.
    const std::vector<std::string> names = race.WatchNames();
    const int index = race.WatchIndex();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::RadioButton(names[i].c_str(), static_cast<int>(i) + 1 == index)) { race.SetWatch(static_cast<int>(i) + 1); }
        ImGui::PopID();
    }
    if (ImGui::Button("My camera")) { race.SetWatch(0); }
    ImGui::Separator();

    // The view: behind it, from its cockpit, a director's shots.
    game::VesselCamera& view = camera_;
    const game::VesselCamera::View views[] = { game::VesselCamera::View::Chase, game::VesselCamera::View::Helm, game::VesselCamera::View::Cinema };
    const char* labels[] = { "Behind", "Cockpit", "Cinema" };
    for (int i = 0; i < 3; ++i)
    {
        if (i > 0) { ImGui::SameLine(); }
        if (ImGui::RadioButton(labels[i], view.GetView() == views[i]) && view.GetView() != views[i])
        {
            view.SetView(views[i]);
            frame.scene.CameraRef().ResetHistory();
        }
    }
    bool vision = game::BotSettingsRef().debug >= 0.5f;
    if (ImGui::Checkbox("Bots' vision", &vision)) { game::BotSettingsRef().debug = vision ? 1.0f : 0.0f; }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("bot.debug: each bot's plan coloured by its speed limit, the buoys and boats it plans round, its aim, and a\n"
                          "card over it with its speed, target, throttle and rudder and why.");
    }
    ImGui::TextDisabled("Tab: the next boat   V: the next view   Esc: stop");
    ImGui::End();
}
} // namespace game
