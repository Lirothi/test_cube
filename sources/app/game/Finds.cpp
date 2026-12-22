#include "app/game/Finds.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <iterator>
#include <utility>

#include "app/game/Profile.h"
#include "core/logging/Log.h"
#include "core/vfs/Vfs.h" // Widen: a set's name may be any UTF-8
#include "third_party/json/json.hpp"

namespace game
{
namespace
{
constexpr double kLineSeconds = 4.0; // "STARFISH 3/16" stays on screen (the wall's s, as a status)

double SteadySeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

bool FindAtHand::InReach(Scene& /*scene*/, const Math::float3& feet, RenderableObject*& target) const
{
    target = nullptr;
    reached_ = finds_.Nearest(feet);
    return reached_ >= 0;
}

bool FindAtHand::Use(Scene& /*scene*/, RenderableObject* /*target*/) { return finds_.Collect(std::exchange(reached_, -1)); }

void FindsSystem::Begin(const LevelGameData& data)
{
    inSession_ = true;
    finds_.clear();
    sets_.clear();
    atHand_.Forget();
    lineUntil_ = 0.0;
    for (const LevelFind& find : data.finds)
    {
        if (find.id == 0)
        {
            // Nothing to know its object by, in the world or in the profile.
            LOG_WARNING(logging::LogCategory::App, "finds: '{}' (collect \"{}\") has no id in the level's file: it is not picked up -- save the level in the editor once", find.name, find.set);
            continue;
        }
        finds_.push_back({ find, ObjectKeyOf(data.course.level, find.id, find.name), false });
    }
    Refresh();
    if (!finds_.empty())
    {
        std::string text;
        for (const Set& set : sets_) { text += (text.empty() ? "" : ", ") + set.name + " " + std::to_string(set.found) + "/" + std::to_string(set.total); }
        LOG_INFO(logging::LogCategory::App, "finds: {}", text);
    }
}

void FindsSystem::End()
{
    inSession_ = false;
    ordersDue_ = !hidden_.empty(); // every find back in the level's sight at the next hand-over
    atHand_.Forget();
    lineUntil_ = 0.0;
}

void FindsSystem::OnLevelGone()
{
    // Its objects went, the hidden ones with them.
    finds_.clear();
    sets_.clear();
    hidden_.clear();
    ordersDue_ = false;
    atHand_.Forget();
}

void FindsSystem::Tick()
{
    atHand_.Forget(); // InReach says again, on foot
    // Finds only come into the profile, or all go (profile.reset): their number tells.
    if (inSession_ && profile_.Data().collected.size() != seen_) { Refresh(); }
}

void FindsSystem::Refresh()
{
    const std::set<std::string>& collected = profile_.Data().collected;
    seen_ = collected.size();
    sets_.clear();
    for (Item& item : finds_)
    {
        item.taken = collected.count(item.key) != 0;
        auto set = std::find_if(sets_.begin(), sets_.end(), [&](const Set& one) { return one.name == item.find.set; });
        if (set == sets_.end()) { set = sets_.insert(sets_.end(), Set{ item.find.set }); }
        ++set->total;
        set->found += item.taken ? 1 : 0;
    }
    ordersDue_ = true;
}

int FindsSystem::Nearest(const Math::float3& feet) const
{
    if (!inSession_) { return -1; }
    int nearest = -1;
    float nearestSq = kFindReach * kFindReach;
    for (std::size_t i = 0; i < finds_.size(); ++i)
    {
        const Math::float3& at = finds_[i].find.position;
        const float dx = at.x - feet.x;
        const float dz = at.z - feet.z;
        const float distanceSq = dx * dx + dz * dz;
        if (finds_[i].taken || distanceSq > nearestSq || std::fabs(at.y - feet.y) > kFindReach) { continue; }
        nearest = static_cast<int>(i);
        nearestSq = distanceSq;
    }
    return nearest;
}

bool FindsSystem::Collect(int index)
{
    if (!inSession_ || !profile_.IsOpen() || index < 0 || index >= static_cast<int>(finds_.size()) || finds_[static_cast<std::size_t>(index)].taken) { return false; }
    const LevelFind find = finds_[static_cast<std::size_t>(index)].find;
    ProfileData& data = profile_.Edit();
    data.collected.insert(finds_[static_cast<std::size_t>(index)].key);
    Refresh();
    const Set& set = *std::find_if(sets_.begin(), sets_.end(), [&](const Set& one) { return one.name == find.set; });
    const bool whole = set.found == set.total;
    const int coins = kFindCoins + (whole ? kFindCoins * set.total : 0);
    data.coins += coins;
    const bool saved = profile_.Save();
    LOG_INFO(logging::LogCategory::App, "finds: '{}' picked up -- {} {}/{}, {} coin(s){}{}", find.name, set.name, set.found, set.total, coins,
             whole ? ", the set is whole" : "", saved ? "" : " (the profile was NOT written)");
    line_ = vfs::Widen(set.name);
    for (wchar_t& c : line_) { c = static_cast<wchar_t>(std::towupper(c)); }
    line_ += L" " + std::to_wstring(set.found) + L"/" + std::to_wstring(set.total) + (whole ? L" ALL FOUND" : L"") + L"   +" + std::to_wstring(coins) + L" COINS";
    lineUntil_ = SteadySeconds() + kLineSeconds;
    return true;
}

FindsSystem::Orders FindsSystem::TakeOrders()
{
    Orders orders;
    if (!std::exchange(ordersDue_, false)) { return orders; }
    std::set<std::uint64_t> want;
    if (inSession_)
    {
        for (const Item& item : finds_)
        {
            if (item.taken) { want.insert(item.find.id); }
        }
    }
    std::set_difference(want.begin(), want.end(), hidden_.begin(), hidden_.end(), std::back_inserter(orders.hide));
    std::set_difference(hidden_.begin(), hidden_.end(), want.begin(), want.end(), std::back_inserter(orders.show));
    hidden_ = std::move(want);
    return orders;
}

std::wstring FindsSystem::HudLine() const
{
    return inSession_ && SteadySeconds() < lineUntil_ ? line_ : std::wstring();
}

std::string FindsSystem::ReadoutJson() const
{
    nlohmann::json block = { { "session", inSession_ }, { "sets", nlohmann::json::array() }, { "hidden", hidden_.size() }, { "atHand", nullptr } };
    for (const Set& set : sets_) { block["sets"].push_back({ { "name", set.name }, { "found", set.found }, { "total", set.total } }); }
    const int reached = atHand_.Reached();
    if (reached >= 0 && reached < static_cast<int>(finds_.size())) { block["atHand"] = finds_[static_cast<std::size_t>(reached)].find.name; }
    return ",\"finds\":" + block.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
} // namespace game
