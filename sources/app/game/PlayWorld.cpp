#include "app/game/PlayWorld.h"

// Architecture plan R6.2a: the bodies below were Scene's (app/scene/Scene.cpp: SyncRaceBoats and the helm / spectator
// camera of Scene::Sync), moved verbatim; what they used of the scene goes through its public face now.
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>


#include "app/game/JobJson.h"         // J2: ReadGameKeys -- the race's keys, a job, a board
#include "app/game/JobSystem.h"
#include "app/game/PlayerStartJson.h" // R6.2b: ReadPlayerKeys, kPlayerStartType
#include "app/game/Profile.h"         // J1: the profile the world holds, its system
#include "app/game/RaceBot.h"         // R13.2: the spectator's window switches the bots' vision (BotSettingsRef)
#include "app/game/RaceCourseJson.h"  // ReadRaceKeys
#include "app/game/Sleep.h"           // J5: the tent
#include "app/scene/Scene.h"
#include "app/scene/SceneObjectRegistry.h"
#include "core/logging/Log.h"
#include "ocean/OceanRenderable.h"
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/RuntimeObjects.h" // R13.1
#include "third_party/json/json.hpp"

namespace game
{
namespace
{
PlayWorld* g_activePlayWorld = nullptr;
} // namespace

PlayWorld* ActivePlayWorld() { return g_activePlayWorld; }
void SetActivePlayWorld(PlayWorld* world) { g_activePlayWorld = world; }

PlayWorld::PlayWorld()
    : profile_(std::make_unique<Profile>()), profileSystem_(*profile_), jobSystem_(std::make_unique<JobSystem>(*profile_, race)),
      sleepSystem_(std::make_unique<SleepSystem>()), levelData_(std::make_unique<LevelGameData>()), loading_(std::make_unique<LevelGameData>())
{
}
PlayWorld::~PlayWorld() = default;

std::array<GameSystem*, PlayWorld::kSystems> PlayWorld::Systems()
{
    return { &profileSystem_, &raceSystem_, jobSystem_.get(), sleepSystem_.get(), &helmCameraSystem_, &spectatorSystem_ };
}

std::array<const GameSystem*, PlayWorld::kSystems> PlayWorld::Systems() const
{
    return { &profileSystem_, &raceSystem_, jobSystem_.get(), sleepSystem_.get(), &helmCameraSystem_, &spectatorSystem_ };
}

Interactable& PlayWorld::JobBoard() { return jobSystem_->Board(); }
Interactable& PlayWorld::Tent() { return sleepSystem_->TentRef(); }

// The sleep's hooks that reach the scene's clock (Sleep.cpp holds the rest): the clock as the session begins, a sleep
// set as the clock, the level's time put back at the end. A write of timeHours is a clock set by hand (TimeOfDay): the
// night lamps switch at once.
void SleepSystem::OnSessionBegin(Scene& scene, const LevelGameData& data)
{
    const TimeOfDay& clock = scene.GetTimeOfDay();
    Begin(data, clock.Present() ? &clock.Settings() : nullptr);
}

void SleepSystem::OnFrame(Scene& scene, float /*deltaTime*/)
{
    TimeOfDay& clock = scene.TimeOfDayRef();
    if (!clock.Present()) { return; }
    const float wanted = TakeWanted();
    if (wanted >= 0.0f) { clock.SettingsRef().timeHours = wanted; }
    hoursNow_ = clock.Settings().timeHours;
}

void SleepSystem::OnSessionEnd(Scene& scene)
{
    const float back = End();
    TimeOfDay& clock = scene.TimeOfDayRef();
    if (back >= 0.0f && clock.Present()) { clock.SettingsRef().timeHours = back; }
}

// The jobs' hooks that reach the scene: here for its clock and its lamps (Scene.h reaches its limit of .cpp files;
// JobSystem.cpp holds the rest).
void JobSystem::OnSessionBegin(Scene& scene, const LevelGameData& data)
{
    Begin(data);
    // J5: the lamps as the profile has them -- a labelled lamp dark unless its label was bought, the bought ones lit at
    // once (the island as the player left it, not a dusk). Each purchase's lamps counted: one that lights nothing says so.
    scene.HoldLampUnlocks(true);
    lampsHeld_ = true;
    const std::vector<std::string> bought = BoughtLabels();
    for (const std::string& label : bought) { scene.SetLampUnlock(label, true, true); }
    std::size_t sold = 0;
    for (std::size_t i = 0; i < jobs_.size(); ++i)
    {
        const Job& job = jobs_[i];
        if (job.kind != JobKind::Purchase || job.unlock.empty()) { continue; }
        ++sold;
        lampsOf_[i] = static_cast<int>(scene.CountLampsLabelled(job.unlock));
        if (lampsOf_[i] == 0)
        {
            LOG_WARNING(logging::LogCategory::App, "job: '{}' sells the lamps '{}', but no light or glowing mesh of the level carries that unlock", job.Title(), job.unlock);
        }
    }
    if (sold > 0 || !bought.empty())
    {
        LOG_INFO(logging::LogCategory::App, "jobs: {} lamp label(s) on sale, {} bought (lit at once), the others' lamps dark", sold, bought.size());
    }
}

void JobSystem::OnSessionEnd(Scene& scene)
{
    End();
    scene.HoldLampUnlocks(false); // every lamp as the level says, at once: the editor shows the level, not a profile
    lampsHeld_ = false;
}

void JobSystem::OnFrame(Scene& scene, float deltaTime)
{
    const TimeOfDay& clock = scene.GetTimeOfDay();
    Tick(clock.Present() ? clock.Settings().timeHours : -1.0f, deltaTime);
    for (const LampOrder& order : TakeLampOrders()) { scene.SetLampUnlock(order.label, order.on, order.instant); }
}

void ProfileSystem::Begin()
{
    if (profile_.IsOpen())
    {
        // The session goes on in another level (PlaySession::OnLevelLoaded): its slot is its own (§3.2).
        LOG_INFO(logging::LogCategory::App, "profile: the session goes on in another level; slot {} ({}) stays", profile_.Slot(), profile_.Path());
        return;
    }
    profile_.Open(RequestedProfileSlot());
}

void ProfileSystem::End() { profile_.Close(); }

void PlayWorld::HandOver(Scene& scene, Renderer* renderer, RuntimeObjects& objects)
{
    // R13.2: every system's part, in the list's order -- the race's boats first, then the helm's camera, else the
    // spectator's (R6.2a's bodies, moved verbatim into them).
    for (GameSystem* system : Systems()) { system->OnHandOver(scene, renderer, objects); }
}

bool HelmCameraSystem::Applies() const { return camera_.Active() && !game::ScriptCamera().free; }

void HelmCameraSystem::OnHandOver(Scene& scene, Renderer* /*renderer*/, RuntimeObjects& /*objects*/)
{
    if (!Applies()) { return; }
    // The camera of a boat at the helm, from the very pose this frame draws the hull at, and so before the render half takes the camera's.
    Camera& camera = scene.CameraRef();
    const OceanRenderable* ocean = scene.FindOceanRenderable();
    camera_.Apply(camera, game::PoseOf(scene.Vessels().GetHelm()), ocean ? ocean->GetWaterLevel() : -1.0e6f);
}

void SpectatorSystem::OnHandOver(Scene& scene, Renderer* /*renderer*/, RuntimeObjects& /*objects*/)
{
    if (helm_.Applies()) { return; } // the helm's camera has the frame (the spectator's boat stays as it was)
    Camera& camera = scene.CameraRef();
    if (RenderableObject* watched = !game::ScriptCamera().free ? race_.WatchedVessel() : nullptr)
    {
        // race.watch: a bot's boat, from the pose this frame draws it at -- the helm's chase camera, on another hull. Another
        // boat is a cut.
        std::vector<physics::VesselHull> hulls;
        scene.Vessels().CollectHulls(hulls);
        for (const physics::VesselHull& hull : hulls)
        {
            if (hull.object != watched || !hull.settings) { continue; }
            if (spectated_ != watched)
            {
                camera_.Begin();
                camera.ResetHistory();
                spectated_ = watched;
            }
            camera_.Tick(0.0f, 0.0f, hull.speed, 0.0f, 0.0f, race_.LastDeltaTime());
            const OceanRenderable* ocean = scene.FindOceanRenderable();
            camera_.Apply(camera, game::PoseOf(hull), ocean ? ocean->GetWaterLevel() : -1.0e6f);
            break;
        }
    }
    else { spectated_ = nullptr; }
}

void RaceSystem::OnSessionBegin(Scene& /*scene*/, const LevelGameData& data) { race_.Begin(data.course); }
void RaceSystem::OnSessionEnd(Scene& scene) { race_.End(scene.Vessels()); }

void RaceSystem::OnFrame(Scene& scene, float deltaTime)
{
    race_.Tick(scene.Vessels(), deltaTime); // the bots' orders, and the helm's on autopilot: before the helm reads its keys
    if (race_.TakeCameraCut()) { scene.CameraRef().ResetHistory(); } // the boats were put on the grid: a jump, not a pan
}

void RaceSystem::OnLevelGone()
{
    race_.Forget();       // its boats are
    race_.DropSpawned();  // and the race's own boats, made or asked for
}

void RaceSystem::OnDrawUi(const SessionFrame& frame)
{
    // A race's results (a window of this frame's, the mouse and Enter its own while it is up); on the grid who is who, a
    // bot's level over its boat; bot.debug: what each bot decides and why.
    race_.DrawResults();
    race_.DrawLabels(frame.scene.CameraRef());
    race_.DrawBotCards(frame.scene.CameraRef());
}

void RaceSystem::OnDebugDraw(DebugDrawSystem& draw) const { race_.DebugDraw(draw); } // bot.debug
std::wstring RaceSystem::HudLine() const { return race_.HudLine(); }
std::wstring RaceSystem::BigText() const { return race_.BigText(); }
bool RaceSystem::WantsCursor() const { return race_.ResultsOpen(); }

void PlayWorld::BeginLevel(const std::string& path)
{
    // R6.2b: was JsonLevel's -- the Player Start reset on every load, the course built anew.
    levelPlayerStart.reset();
    *loading_ = LevelGameData{};
    loadingPath_ = path;
}

void PlayWorld::LevelObject(const nlohmann::json& o, bool enabled)
{
    // R6.2b: the loader's own reads of these keys, moved verbatim (under its StrictScope, value() still throws and the
    // load stops with the file named). The race: a mark of a gate ("raceGate"), a boat a bot helms ("raceBot") --
    // whatever the object is.
    const auto toFloat3 = [](const nlohmann::json& j) {
        if (!j.is_array() || j.size() < 3) { return Math::float3(0.0f, 0.0f, 0.0f); }
        return Math::float3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>());
    };
    // J2: and a job, a board -- by the one reader the editor's document goes through too (EditorController::FindGameData).
    if (enabled)
    {
        const auto id = o.find("id");
        const std::uint64_t objectId = id != o.end() && id->is_number_unsigned() ? id->get<std::uint64_t>()
                                     : id != o.end() && id->is_number_integer() && id->get<std::int64_t>() > 0 ? static_cast<std::uint64_t>(id->get<std::int64_t>())
                                                                                                              : 0;
        const auto name = o.find("name");
        const auto type = o.find("type");
        ReadGameKeys(o, type != o.end() && type->is_string() ? type->get<std::string>() : std::string(), objectId,
                     name != o.end() && name->is_string() ? name->get<std::string>() : std::string(), toFloat3(o.value("position", nlohmann::json::array())), *loading_);
    }
    // The Player Start: the first enabled one of the level.
    if (enabled && o.value("type", std::string{}) == kPlayerStartType && !levelPlayerStart)
    {
        const Math::float3 rotationDeg = toFloat3(o.value("rotationDeg", nlohmann::json::array()));
        PlayerStart start;
        start.feet = toFloat3(o.value("position", nlohmann::json::array()));
        start.pitchRad = rotationDeg.x * Math::DEG2RAD;
        start.yawRad = rotationDeg.y * Math::DEG2RAD;
        ReadPlayerKeys(o, start);
        levelPlayerStart = std::move(start);
    }
}

void PlayWorld::EndLevel()
{
    loading_->course.level = loadingPath_;
    *levelData_ = std::move(*loading_);
    *loading_ = LevelGameData{};
}

void PlayWorld::Forget()
{
    for (GameSystem* system : Systems()) { system->OnLevelGone(); } // R13.2: the race's boats were among them
}

void RaceSystem::OnHandOver(Scene& scene, Renderer* renderer, RuntimeObjects& objects)
{
    // PlayWorld::SyncRaceBoats until R13.2, moved verbatim (`race` is the system's race_).
    Race& race = race_;
    std::vector<const RenderableObjectBase*> gone = race.TakeDespawns();
    std::vector<game::RaceSpawn> spawns = race.TakeSpawns();
    if (!renderer)
    {
        for (const game::RaceSpawn& spawn : spawns) { race.OnSpawned(spawn.ticket, nullptr); }
        return;
    }
    // R13.1: in and out of the world by the hand-over's road (RuntimeObjects) -- its one upload batch, sent once the
    // hand-over's objects are made; the grid's own batch and GPU wait before.
    if (!gone.empty())
    {
        const std::size_t removed = objects.Despawn(gone);
        LOG_INFO(logging::LogCategory::Scene, "race: {} of its boat(s) taken out of the world", removed);
    }
    if (spawns.empty()) { return; }
    SceneObjectRegistry registry = SceneObjectRegistry::CreateWithBuiltins();
    for (const game::RaceSpawn& spawn : spawns)
    {
        // A level object as the editor would place it: the asset, where the grid has it. Its bow (the asset's forward, +x for
        // the boats here) toward the heading -- the race puts it on its place exactly once its hull is in the world.
        const float yawDeg = (spawn.headingRad - 1.5707963f) * 57.2957795f;
        const nlohmann::json object = {
            { "type", "staticMesh" },
            { "name", "race boat" },
            { "mesh", spawn.asset },
            { "position", { spawn.position.x, spawn.position.y, spawn.position.z } },
            { "rotationDeg", { 0.0f, yawDeg, 0.0f } },
            { "scale", { 1.0f, 1.0f, 1.0f } },
        };
        SceneObjectRegistry::CreationContext creation{ scene };
        SceneObjectRegistry::ObjectList made = registry.Create("staticMesh", creation, object);
        RenderableObject* vessel = nullptr;
        for (std::unique_ptr<RenderableObjectBase>& one : made)
        {
            if (!one) { continue; }
            RenderableObject* renderable = one->As<RenderableObject>();
            // R13.3: the session's -- the race takes its boats out itself (Race::End), the journal after it if it did not.
            if (objects.Spawn(std::move(one), RuntimeObjects::Lifetime::Session) && !vessel) { vessel = renderable; }
        }
        race.OnSpawned(spawn.ticket, vessel);
        LOG_INFO(logging::LogCategory::Scene, "race: a boat {} for the grid", vessel ? "made" : "NOT made");
    }
}
} // namespace game
