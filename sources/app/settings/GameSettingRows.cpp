#include "app/Systems.h"
#include "app/game/PlayWorld.h" // R6.2a
#include "app/game/Cargo.h"     // J6: job.cargo*
#include "app/game/JobSystem.h" // J2: job.*
#include "app/game/Sleep.h"     // J5: job.tent, job.sleep
#include "app/game/PlayerStart.h"
#include "app/game/Profile.h"
#include "app/game/Race.h"
#include "app/game/RaceBot.h"
#include "app/game/VesselCamera.h"
#include "app/scene/Scene.h"
#include "app/settings/SettingContext.h"
#include "core/logging/Log.h"
#include "core/settings/SettingsRegistry.h"
#include "input/InputActions.h"
#include "input/InputManager.h"
#include "ocean/OceanRenderable.h" // J6: player.testPlace, the water it floats on
#include "physics/CollisionJson.h"
#include "physics/PhysicsWorld.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

// --set / --sweep / MCP set_settings names race.*, bot.*, player.*, vessel.* (the game's numbers, docs/play_mode_plan.md),
// architecture plan R2.2. Each owner's key table is the one record of its knobs (game::RaceKeys, game::BotKeys,
// game::PlayerKeys, physics::VesselKeys); a family is the registry's way to it, as App.cpp's prefix blocks were. The
// keys that are not knobs -- a script's race start, what a script says in place of the player's keys -- are rows.
namespace settings
{
namespace
{
// J6 (docs/gameplay_activities_plan.md): where a script puts the boat at the helm -- player.testPlaceX / Z (m, the
// world's) and testPlaceHeading (deg: 0 = +z, 90 = +x), then player.testPlace:1. As a race's grid puts its boats
// (VesselSystem::PlaceVessel): at rest, its keel its draft under the sea. Refused off a helm.
struct ScriptPlace
{
    float x = 0.0f;
    float z = 0.0f;
    float headingDeg = 0.0f;
};
ScriptPlace g_scriptPlace;

bool PlaceHelmVessel(Scene& scene)
{
    const physics::HelmState& helm = scene.Vessels().GetHelm();
    if (!helm.exists || !helm.object)
    {
        LOG_WARNING(logging::LogCategory::App, "player.testPlace: no boat at the helm -- refused");
        return false;
    }
    const OceanRenderable* ocean = scene.FindOceanRenderable();
    const float sea = ocean ? ocean->GetWaterLevel() : 0.0f;
    const float draft = helm.settings ? helm.settings->draft * helm.scale.y : 0.4f;
    const float heading = g_scriptPlace.headingDeg * 0.0174532925f;
    if (!scene.Vessels().PlaceVessel(helm.object, Math::float3(g_scriptPlace.x, sea - draft, g_scriptPlace.z), heading))
    {
        LOG_WARNING(logging::LogCategory::App, "player.testPlace: the boat at the helm could not be placed");
        return false;
    }
    LOG_INFO(logging::LogCategory::App, "player.testPlace: the boat at the helm put at ({:.1f}, {:.1f}), heading {:.0f} deg", g_scriptPlace.x,
             g_scriptPlace.z, g_scriptPlace.headingDeg);
    return true;
}

const SettingDesc kGameRows[] = {
    // The race (game::Race): a script's start and the results away.
    TC_SETTING("race.start", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld(); // R6.2a: the session's race
                   if (value != 0.0f && play) { play->race.RequestStart(); }
                   return true;
               },
               nullptr),
    TC_SETTING("race.close", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld();
                   if (value != 0.0f && play) { play->race.CloseResults(); }
                   return true;
               },
               nullptr),
    // The level's jobs (game::JobSystem, docs/gameplay_activities_plan.md §3.7): the board's window, its n-th job taken
    // (1-based, the board's order), the job taken dropped, the windows away. Outside a session each refuses.
    TC_SETTING("job.board", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld();
                   return value == 0.0f || (play && play->Jobs().OpenBoard());
               },
               nullptr),
    TC_SETTING_RANGE("job.accept", Int, SettingTransient | SettingAction, 0.0f, 99.0f,
                     [](SettingContext&, float value) {
                         game::PlayWorld* play = game::ActivePlayWorld();
                         return value == 0.0f || (play && play->Jobs().Accept(static_cast<int>(value)));
                     },
                     nullptr),
    TC_SETTING("job.abandon", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld();
                   return value == 0.0f || (play && play->Jobs().Abandon("job.abandon"));
               },
               nullptr),
    TC_SETTING("job.close", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld();
                   if (value != 0.0f && play)
                   {
                       play->Jobs().CloseWindows();
                       play->Sleeping().CloseWindow();
                   }
                   return true;
               },
               nullptr),
    // J5 (game::SleepSystem): the tent's window, and a sleep as its buttons give it -- 1 dawn, 2 noon, 3 dusk, 4 midnight
    // (the clock set on the next frame; Stop puts the level's back). Outside a session, or a level without a time of day,
    // each refuses.
    TC_SETTING("job.tent", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   game::PlayWorld* play = game::ActivePlayWorld();
                   return value == 0.0f || (play && play->Sleeping().OpenWindow());
               },
               nullptr),
    // J6 (§3.5, the owner's В6): the cargo's loss rule -- a fresh uncapped slam on the plane from this share of the boat's weight, or
    // the deck past cargoTilt degrees for cargoTiltSeconds, sheds a box. Careful is below the hump.
    TC_SETTING_RANGE("job.cargoSlam", Float, SettingTransient, 0.05f, 20.0f,
                     [](SettingContext&, float value) { game::CargoRuleRef().slam = value; return true; },
                     [](SettingContext&, float& out) { out = game::CargoRuleRef().slam; return true; }),
    TC_SETTING_RANGE("job.cargoTilt", Float, SettingTransient, 5.0f, 90.0f,
                     [](SettingContext&, float value) { game::CargoRuleRef().tiltDeg = value; return true; },
                     [](SettingContext&, float& out) { out = game::CargoRuleRef().tiltDeg; return true; }),
    TC_SETTING_RANGE("job.cargoTiltSeconds", Float, SettingTransient, 0.05f, 10.0f,
                     [](SettingContext&, float value) { game::CargoRuleRef().tiltSeconds = value; return true; },
                     [](SettingContext&, float& out) { out = game::CargoRuleRef().tiltSeconds; return true; }),
    // J7: a box in the water farther than this (m) from where it went in is put back there.
    TC_SETTING_RANGE("job.cargoStray", Float, SettingTransient, 1.0f, 5000.0f,
                     [](SettingContext&, float value) { game::CargoRuleRef().stray = value; return true; },
                     [](SettingContext&, float& out) { out = game::CargoRuleRef().stray; return true; }),
    // J9 (game::ChaseRule): a chase's runaway is caught within catchRange (m, middle to middle) by a chaser going at
    // catchKeepUp of its speed or more (lying still as it goes by is no catch) for catchSeconds on end; it leaves chaseLead s before the player's helm answers (its countdown).
    TC_SETTING_RANGE("job.catchRange", Float, SettingTransient, 5.0f, 200.0f,
                     [](SettingContext&, float value) { game::ChaseRuleRef().range = value; return true; },
                     [](SettingContext&, float& out) { out = game::ChaseRuleRef().range; return true; }),
    TC_SETTING_RANGE("job.catchKeepUp", Float, SettingTransient, 0.0f, 1.0f,
                     [](SettingContext&, float value) { game::ChaseRuleRef().keepUp = value; return true; },
                     [](SettingContext&, float& out) { out = game::ChaseRuleRef().keepUp; return true; }),
    TC_SETTING_RANGE("job.catchSeconds", Float, SettingTransient, 0.1f, 60.0f,
                     [](SettingContext&, float value) { game::ChaseRuleRef().seconds = value; return true; },
                     [](SettingContext&, float& out) { out = game::ChaseRuleRef().seconds; return true; }),
    TC_SETTING_RANGE("job.chaseLead", Float, SettingTransient, 0.0f, 60.0f,
                     [](SettingContext&, float value) { game::ChaseRuleRef().lead = value; return true; },
                     [](SettingContext&, float& out) { out = game::ChaseRuleRef().lead; return true; }),
    TC_SETTING_RANGE("job.sleep", Int, SettingTransient | SettingAction, 0.0f, 4.0f,
                     [](SettingContext&, float value) {
                         game::PlayWorld* play = game::ActivePlayWorld();
                         const int choice = static_cast<int>(value);
                         return choice == 0 || (play && choice >= 1 && choice <= 4 && play->Sleeping().Sleep(game::kSleepChoices[choice - 1]));
                     },
                     nullptr),
    // The player's profile (game::Profile, docs/gameplay_activities_plan.md §3.7). profile.slot: the file the next session
    // opens (0 = the player's data/save/player.json, 1-9 = a check's tmp_<n>.json); a session keeps the slot it began
    // with, so reset_settings putting back 0 in the middle of one changes no file. reset / grant refuse on slot 0 (Error).
    TC_SETTING_RANGE("profile.slot", Int, SettingTransient | SettingBeforePlay, 0.0f, 9.0f,
                     [](SettingContext&, float value) {
                         const game::PlayWorld* play = game::ActivePlayWorld();
                         game::RequestProfileSlot(static_cast<int>(value), play ? &play->PlayerProfile() : nullptr);
                         return true;
                     },
                     [](SettingContext&, float& out) { out = static_cast<float>(game::RequestedProfileSlot()); return true; }),
    TC_SETTING("profile.reset", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) {
                   if (value == 0.0f) { return true; }
                   game::PlayWorld* play = game::ActivePlayWorld();
                   return game::ResetProfile(play && play->PlayerProfile().IsOpen() ? &play->PlayerProfile() : nullptr);
               },
               nullptr),
#if !TC_SHIPPING
    // Coins for a check (J5's purchases without playing the jobs first): a session's, never on slot 0.
    TC_SETTING_RANGE("profile.grant", Int, SettingTransient | SettingAction, -100000.0f, 100000.0f,
                     [](SettingContext&, float value) {
                         game::PlayWorld* play = game::ActivePlayWorld();
                         return game::GrantProfileCoins(play && play->PlayerProfile().IsOpen() ? &play->PlayerProfile() : nullptr, static_cast<std::int64_t>(value));
                     },
                     nullptr),
#endif
    // What a script says in place of the keys goes into the keys' own channel (architecture plan R12.3): a press is the
    // next frame's press, held / axis values stay until 0. testMoveX / Z are the WORLD's axes (actions::kMoveWorldX / Z);
    // testThrottle / testRudder / testSprint have actions of their own that only the helm and the player read
    // (kHelmThrottle / kHelmRudder / kScriptSprint): the free camera reads W S / A D, Shift.
    TC_SETTING_RANGE("player.testMoveX", Float, SettingTransient, -1.0f, 1.0f,
                     [](SettingContext&, float value) { Systems::GetInput().InjectAxis(actions::kMoveWorldX, value); return true; },
                     nullptr),
    TC_SETTING_RANGE("player.testMoveZ", Float, SettingTransient, -1.0f, 1.0f,
                     [](SettingContext&, float value) { Systems::GetInput().InjectAxis(actions::kMoveWorldZ, value); return true; },
                     nullptr),
    TC_SETTING_RANGE("player.testThrottle", Float, SettingTransient, -1.0f, 1.0f,
                     [](SettingContext&, float value) { Systems::GetInput().InjectAxis(actions::kHelmThrottle, value); return true; },
                     nullptr),
    TC_SETTING_RANGE("player.testRudder", Float, SettingTransient, -1.0f, 1.0f,
                     [](SettingContext&, float value) { Systems::GetInput().InjectAxis(actions::kHelmRudder, value); return true; },
                     nullptr),
    TC_SETTING("player.testCrouch", Bool, SettingTransient,
               [](SettingContext&, float value) { Systems::GetInput().InjectHeld(actions::kCrouch, value != 0.0f); return true; },
               nullptr),
    TC_SETTING("player.testSprint", Bool, SettingTransient,
               [](SettingContext&, float value) { Systems::GetInput().InjectHeld(actions::kScriptSprint, value != 0.0f); return true; },
               nullptr),
    TC_SETTING("player.testJump", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) { if (value != 0.0f) { Systems::GetInput().InjectPress(actions::kJump); } return true; },
               nullptr),
    TC_SETTING("player.testInteract", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) { if (value != 0.0f) { Systems::GetInput().InjectPress(actions::kInteract); } return true; },
               nullptr),
    TC_SETTING("player.testView", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) { if (value != 0.0f) { Systems::GetInput().InjectPress(actions::kToggleView); } return true; },
               nullptr),
    TC_SETTING("player.testAnchor", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) { if (value != 0.0f) { Systems::GetInput().InjectPress(actions::kAnchor); } return true; },
               nullptr),
    TC_SETTING("player.testAutopilot", Bool, SettingTransient | SettingAction,
               [](SettingContext&, float value) { if (value != 0.0f) { Systems::GetInput().InjectPress(actions::kAutopilot); } return true; },
               nullptr),
    // Not keys: where a script holds the boat's camera (game::ScriptCamera).
    TC_SETTING("player.testOrbit", Float, SettingTransient,
               [](SettingContext&, float value) { game::ScriptCamera().orbit = value; return true; },
               nullptr),
    TC_SETTING("player.testOrbitPitch", Float, SettingTransient,
               [](SettingContext&, float value) { game::ScriptCamera().orbitPitch = value; return true; },
               nullptr),
    TC_SETTING_RANGE("player.testPlaceX", Float, SettingTransient, -20000.0f, 20000.0f,
                     [](SettingContext&, float value) { g_scriptPlace.x = value; return true; },
                     nullptr),
    TC_SETTING_RANGE("player.testPlaceZ", Float, SettingTransient, -20000.0f, 20000.0f,
                     [](SettingContext&, float value) { g_scriptPlace.z = value; return true; },
                     nullptr),
    TC_SETTING_RANGE("player.testPlaceHeading", Float, SettingTransient, -360.0f, 360.0f,
                     [](SettingContext&, float value) { g_scriptPlace.headingDeg = value; return true; },
                     nullptr),
    TC_SETTING("player.testPlace", Bool, SettingTransient | SettingAction,
               [](SettingContext& c, float value) { return value == 0.0f || PlaceHelmVessel(c.scene); },
               nullptr),
    TC_SETTING("player.testFreeCamera", Bool, SettingTransient,
               [](SettingContext&, float value) { game::ScriptCamera().free = value != 0.0f; return true; },
               nullptr),
};
TC_SETTINGS(kGameRows);

const SettingFamily kGameFamilies[] = {
    // The race's numbers by one table (game::RaceKeys).
    TC_SETTING_FAMILY("race.", "game::RaceKeys", Float, SettingTransient,
                      [](std::string_view key) { return game::FindRaceKey(key) != nullptr; },
                      [](SettingContext&, std::string_view key, float value)
                      {
                          const game::RaceKey* entry = game::FindRaceKey(key);
                          game::RaceSettingsRef().*(entry->member) = std::clamp(value, entry->lo, entry->hi);
                          return true;
                      },
                      [](SettingContext&, std::string_view key, float& out)
                      {
                          out = AsFloat(game::RaceSettingsRef().*(game::FindRaceKey(key)->member));
                          return true;
                      },
                      [](std::vector<std::string>& out) { for (const game::RaceKey& k : game::RaceKeys()) { out.emplace_back(k.key); } }),
    // The race's bots (game::RaceBot): one table.
    TC_SETTING_FAMILY("bot.", "game::BotKeys", Float, SettingTransient,
                      [](std::string_view key) { return game::FindBotKey(key) != nullptr; },
                      [](SettingContext&, std::string_view key, float value)
                      {
                          const game::BotKey* entry = game::FindBotKey(key);
                          game::BotSettingsRef().*(entry->member) = std::clamp(value, entry->lo, entry->hi);
                          return true;
                      },
                      [](SettingContext&, std::string_view key, float& out)
                      {
                          out = AsFloat(game::BotSettingsRef().*(game::FindBotKey(key)->member));
                          return true;
                      },
                      [](std::vector<std::string>& out) { for (const game::BotKey& k : game::BotKeys()) { out.emplace_back(k.key); } }),
    // The player (docs/play_mode_plan.md): its numbers by one table.
    TC_SETTING_FAMILY("player.", "game::PlayerKeys", Float, SettingTransient,
                      [](std::string_view key) { return game::FindPlayerKey(key) != nullptr; },
                      [](SettingContext&, std::string_view key, float value)
                      {
                          const game::PlayerKey* entry = game::FindPlayerKey(key);
                          physics::GameSettings().player.*(entry->member) = std::clamp(value, entry->lo, entry->hi);
                          return true;
                      },
                      [](SettingContext&, std::string_view key, float& out)
                      {
                          out = AsFloat(physics::GameSettings().player.*(game::FindPlayerKey(key)->member));
                          return true;
                      },
                      [](std::vector<std::string>& out) { for (const game::PlayerKey& k : game::PlayerKeys()) { out.emplace_back(k.key); } }),
    // The boats (docs/play_mode_plan.md): every vessel in the world, transient. An asset's own numbers are its mesh.json
    // "vessel". No reader: each boat holds its own.
    TC_SETTING_FAMILY("vessel.", "physics::VesselKeys", Float, SettingTransient,
                      [](std::string_view key)
                      {
                          for (const physics::VesselKey& k : physics::VesselKeys())
                          {
                              if (key == k.key) { return true; }
                          }
                          return false;
                      },
                      [](SettingContext& c, std::string_view key, float value) { return c.scene.Vessels().TuneVessels(std::string(key), value); },
                      nullptr,
                      [](std::vector<std::string>& out) { for (const physics::VesselKey& k : physics::VesselKeys()) { out.emplace_back(k.key); } }),
};
TC_SETTING_FAMILIES(kGameFamilies);
}
}
