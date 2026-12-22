#pragma once
// docs/gameplay_activities_plan.md §3.6, J8: the finds -- any object of the level with "collect": "<set>" (the shells and
// the starfish on the beaches). E within 1.5 m picks the nearest up: it is gone from the level, its key goes into the
// profile, kFindCoins are paid; the last of a set pays the set's worth once more. What the profile holds is out of the level
// from the first frame of every later session; Stop shows them all again -- the editor shows the level, not a profile.
//
// A find is hidden by the object's own visibility (World::ShowLevelObjects at the hand-over, the render half parked): it is
// drawn in no view and by no ray, casts nothing, and has no body (R7.2c: a hidden object has none).
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "app/game/Control.h"
#include "app/game/GameSystem.h"
#include "app/game/Job.h" // LevelFind

namespace game
{
class FindsSystem;
class Profile;

inline constexpr int kFindCoins = 5; // a find: about the game's 1 coin a second (§3.4) -- the 80 shells are 1 km of walking and the search

// The find by the player's feet, as the interact key sees it: its key picks it up.
class FindAtHand final : public Interactable
{
public:
    explicit FindAtHand(FindsSystem& finds) : finds_(finds) {}
    const char* Name() const override { return "find"; }
    bool InReach(Scene& scene, const Math::float3& feet, RenderableObject*& target) const override;
    const wchar_t* Prompt() const override { return L"E PICK UP"; }
    Controllable* Controls() override { return nullptr; }
    bool Use(Scene& scene, RenderableObject* target) override;
    // The find InReach found last, an index into FindsSystem::Finds; -1: none.
    int Reached() const { return reached_; }
    void Forget() { reached_ = -1; }

private:
    FindsSystem& finds_;
    mutable int reached_ = -1; // InReach's answer, for the Use of the same frame (a find's object is not looked up for it)
};

class FindsSystem final : public GameSystem
{
public:
    explicit FindsSystem(Profile& profile) : atHand_(*this), profile_(profile) {}
    FindsSystem(const FindsSystem&) = delete;
    FindsSystem& operator=(const FindsSystem&) = delete;

    const char* Name() const override { return "finds"; }
    void OnSessionBegin(Scene& /*scene*/, const LevelGameData& data) override { Begin(data); }
    void OnSessionEnd(Scene& /*scene*/) override { End(); }
    void OnFrame(Scene& /*scene*/, float /*deltaTime*/) override { Tick(); }
    // PlayWorld.cpp (Scene.h's reach): the finds taken out of the level's sight, or back into it.
    void OnHandOver(Scene& scene, Renderer* renderer, RuntimeObjects& objects) override;
    void OnLevelGone() override;
    std::wstring HudLine() const override; // "STARFISH 3/16   +5 COINS", a few seconds after a find

    // The hooks' bodies, for a check that has no scene. Begin: the level's finds against the open profile.
    void Begin(const LevelGameData& data);
    void End();
    void Tick(); // the profile was emptied under the session (profile.reset): its finds lie where they lay again

    struct Item
    {
        LevelFind find;
        std::string key;    // the profile's (ObjectKeyOf)
        bool taken = false; // the profile holds it
    };
    struct Set
    {
        std::string name;
        int found = 0;
        int total = 0;
    };
    // The nearest find not yet taken within kFindReach of the feet; -1: none.
    int Nearest(const Math::float3& feet) const;
    // Picked up: into the profile (written at once), its coins paid. False: no such find, taken already, no session.
    bool Collect(int index);

    // The level objects (their ids) to hide and to show for the world to be as the session has it -- given once.
    struct Orders
    {
        std::vector<std::uint64_t> hide;
        std::vector<std::uint64_t> show;
    };
    Orders TakeOrders();

    Interactable& AtHand() { return atHand_; }
    const std::vector<Item>& Finds() const { return finds_; }
    const std::vector<Set>& Sets() const { return sets_; }
    // get_readouts' "finds" block.
    std::string ReadoutJson() const;

private:
    void Refresh(); // `taken` and the sets' counts, off the profile

    FindAtHand atHand_;
    Profile& profile_;
    std::vector<Item> finds_;
    std::vector<Set> sets_;           // in the level's order
    std::set<std::uint64_t> hidden_;  // the ids hidden in the world now: outlives a session until the hand-over after it
    std::size_t seen_ = 0;            // how many finds the profile held when `taken` was read off it
    bool inSession_ = false;
    bool ordersDue_ = false;
    std::wstring line_;
    double lineUntil_ = 0.0;          // the steady clock's s the line stays on screen until
};
} // namespace game
