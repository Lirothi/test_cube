#include "app/game/Job.h"
#include "app/game/JobJson.h"
#include "app/game/RaceCourse.h" // TrackKey: "classic" names the unnamed course
#include "core/StringMatch.h"     // J6: a zone by its name, case aside

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace game
{
namespace
{
constexpr unsigned kCourseJobs = JobKindBit(JobKind::Race) | JobKindBit(JobKind::TimeTrial) | JobKindBit(JobKind::Chase);
constexpr unsigned kCargoJobs = JobKindBit(JobKind::Delivery) | JobKindBit(JobKind::Salvage);
// The jobs that are done somewhere and pay (every kind but a purchase: it is the board's, at once, and costs).
constexpr unsigned kPaidJobs = kJobEveryKind & ~JobKindBit(JobKind::Purchase);

// The keys every level object has (the editor document keeps them apart from its properties), and the job's kind: not
// the table's.
constexpr const char* kObjectKeys[] = { "type", "name", "id", "enabled", "position", "rotationDeg", "scale", "kind" };

std::string Problem(const char* key, const char* what)
{
    return std::string("'") + key + "' " + what;
}

// A number of the object, or `fallback` and a problem when it is there and is not one.
float NumberOf(const nlohmann::json& object, const char* key, float fallback, Job& out)
{
    const auto it = object.find(key);
    if (it == object.end()) { return fallback; }
    if (!it->is_number())
    {
        out.problems.push_back(Problem(key, "is not a number"));
        return fallback;
    }
    return it->get<float>();
}

std::string TextOf(const nlohmann::json& object, const char* key, Job& out)
{
    const auto it = object.find(key);
    if (it == object.end()) { return {}; }
    if (!it->is_string())
    {
        out.problems.push_back(Problem(key, "is not text"));
        return {};
    }
    return it->get<std::string>();
}

int LevelOf(const nlohmann::json& level, Job& out)
{
    if (level.is_number()) { return std::clamp(static_cast<int>(std::lround(level.get<float>())), 0, 2); }
    if (level.is_string())
    {
        const std::string name = level.get<std::string>();
        if (name == "easy") { return 0; }
        if (name == "medium") { return 1; }
        if (name == "hard") { return 2; }
        out.problems.push_back("a rival's level '" + name + "' is none of easy, medium, hard: medium");
        return 1;
    }
    if (!level.is_null()) { out.problems.push_back("a rival's 'level' is neither a name nor a number: medium"); }
    return 1;
}
} // namespace

const char* JobKindName(JobKind kind)
{
    switch (kind)
    {
    case JobKind::Race: return "race";
    case JobKind::TimeTrial: return "timeTrial";
    case JobKind::Purchase: return "purchase";
    case JobKind::Delivery: return "delivery";
    case JobKind::Salvage: return "salvage";
    case JobKind::Chase: return "chase";
    default: return "unknown";
    }
}

std::string JobKindsPlayedText()
{
    std::string text;
    for (const JobKind kind : kJobKindsPlayed) { text += std::string(text.empty() ? "" : ", ") + JobKindName(kind); }
    return text;
}

const char* JobKindTitle(JobKind kind)
{
    switch (kind)
    {
    case JobKind::Race: return "race";
    case JobKind::TimeTrial: return "time trial";
    case JobKind::Purchase: return "lights";
    case JobKind::Delivery: return "delivery";
    case JobKind::Salvage: return "salvage";
    case JobKind::Chase: return "chase";
    default: return "not in this version";
    }
}

JobKind JobKindFromName(std::string_view name)
{
    if (name == "race") { return JobKind::Race; }
    if (name == "timeTrial") { return JobKind::TimeTrial; }
    if (name == "purchase") { return JobKind::Purchase; }
    if (name == "delivery") { return JobKind::Delivery; }
    if (name == "salvage") { return JobKind::Salvage; }
    if (name == "chase") { return JobKind::Chase; }
    return JobKind::Unknown;
}

const std::vector<JobKey>& JobKeys()
{
    static const std::vector<JobKey> keys = {
        { "title", JobKeyType::Text, kJobEveryKind, "the board's name of it; none = the object's name" },
        { "reward", JobKeyType::Int, kPaidJobs, "coins: a race pays them times its place and its rivals' level, a time trial by its medal, a delivery and a salvage by the share of their boxes handed over, a chase whole when the boat is caught", 0.0f, 1.0e6f },
        { "requires", JobKeyType::Names, kJobEveryKind, "the names of the jobs done (or lights bought) before it can be taken" },
        { "hours", JobKeyType::Hours, kPaidJobs, "[from, to]: the clock it can be taken in (to under from: over midnight)", 0.0f, 24.0f },
        { "timeLimit", JobKeyType::Number, kPaidJobs & ~JobKindBit(JobKind::Chase), "s of the world's time to do it in (not a race's: it has its own finish window); a delivery's runs from loading, a salvage's from the boat's coming for its boxes; past it nothing is paid", 0.0f, 86400.0f },
        { kUnlockKey, JobKeyType::Text, JobKindBit(JobKind::Purchase),
          "the label it lights: in Play every light and glowing mesh of the level with this \"unlock\" burns once it is bought" },
        { "price", JobKeyType::Int, JobKindBit(JobKind::Purchase), "coins it costs, taken once", 0.0f, 1.0e6f },
        { "track", JobKeyType::Text, kCourseJobs, "the course it runs on (its marks' raceTrack); none or \"classic\" = the unnamed one" },
        { "laps", JobKeyType::Int, kCourseJobs, "laps of the course, 1-20; a chase's boat has got away once it has run them", 1.0f, 20.0f },
        { "boat", JobKeyType::Text, JobKindBit(JobKind::Chase), "the boat to catch: a kind of the level's race bots (police_boat); none = the fleet's first" },
        { "pace", JobKeyType::Number, JobKindBit(JobKind::Chase), "its share of the speed a hard bot holds in that boat, 0.3-1; none = 0.85", 0.3f, 1.0f },
        { "rivals", JobKeyType::Rivals, JobKindBit(JobKind::Race), "the boats against the player: a kind of the fleet each, at a level (easy, medium, hard)" },
        { "par", JobKeyType::Par, JobKindBit(JobKind::TimeTrial), "s a hard bot takes on the course, by boat", 1.0f, 3600.0f },
        { "medals", JobKeyType::Medals, JobKindBit(JobKind::TimeTrial), "[gold, silver, bronze]: the time each asks, as times par", 1.0f, 3.0f },
        { "from", JobKeyType::Text, JobKindBit(JobKind::Delivery),
          "the zone the boxes are taken on in (a zone's name: a circle or a rectangle): a boat's helm in it, slower than 2 m/s for a second, loads them" },
        { "at", JobKeyType::Text, JobKindBit(JobKind::Salvage),
          "the zone its boxes float in (a zone's name: a circle or a rectangle, on open water): a boat's helm lying still by one for a second takes it up" },
        { "to", JobKeyType::Text, kCargoJobs, "the zone they are handed over in, at a helm slower than 2 m/s for a second: the pay is the share of them that arrives" },
        { "cargo", JobKeyType::Int, kCargoJobs, "its boxes, 1-16: as many of them as the boat has slots go aboard", 1.0f, 16.0f },
    };
    return keys;
}

const std::vector<GameObjectKey>& GameObjectKeys()
{
    static const std::vector<GameObjectKey> keys = {
        { kJobBoardKey, "Job board", "In Play, E within 3 m of it opens the job board: the level's jobs, their pay, the one taken." },
        { kSleepKey, "Sleep here", "A tent: in Play, E within 3 m of it -- sleep until dawn, noon, dusk or midnight (the clock is set; Stop puts "
                                   "the level's time back)." },
        { kUnlockKey, "Unlock", "On a light or a glowing mesh: the label the job board sells it by (a purchase job's 'unlock'). In Play it "
                                "burns only once the player bought it; outside Play as the level says.",
          GameObjectKeyType::Label },
        { kCollectKey, "Find of set", "A find: in Play, E within 1.5 m of it picks it up -- coins, and it is gone from the player's level for good (Stop "
                                      "shows it again). The set's name (\"shells\") is the HUD's: SHELLS 3/80; a whole set pays its worth once more.",
          GameObjectKeyType::Name },
    };
    return keys;
}

std::string ClockText(float hours)
{
    char text[16];
    int minutes = static_cast<int>(std::lround(hours * 60.0f)) % (24 * 60);
    if (minutes < 0) { minutes += 24 * 60; }
    std::snprintf(text, sizeof(text), "%02d:%02d", minutes / 60, minutes % 60);
    return text;
}

const GameZone* FindZone(const LevelGameData& data, const std::string& name, std::string& why)
{
    const GameZone* found = nullptr;
    int count = 0;
    for (const GameZone& zone : data.zones)
    {
        if (textmatch::CompareCaseInsensitive(zone.name, name) != 0) { continue; }
        if (!found) { found = &zone; }
        ++count;
    }
    if (!found)
    {
        why = "no zone called '" + name + "' on the level";
        return nullptr;
    }
    if (count > 1)
    {
        why = std::to_string(count) + " zones are called '" + name + "': name one of them apart";
        return nullptr;
    }
    if (found->footprint.shape == levelzone::Shape::Spline)
    {
        why = "zone '" + found->name + "' (#" + std::to_string(found->id) + ") is a spline: a job's zone is a circle or a rectangle";
        return nullptr;
    }
    return found;
}

std::string UnlockKeyOf(const std::string& levelPath, const std::string& label)
{
    return BoatKindOf(levelPath) + ":" + label; // the stem, as a job's key
}

const GameObjectKey* FindGameObjectKey(std::string_view key)
{
    for (const GameObjectKey& entry : GameObjectKeys())
    {
        if (key == entry.key) { return &entry; }
    }
    return nullptr;
}

bool JobKeyValue(const JobKey& key, const nlohmann::json& value, nlohmann::json& out, std::string& why, std::string* note)
{
    out = nlohmann::json();
    const std::string name = key.key;
    const auto clamped = [&](float v) {
        const float c = std::clamp(v, key.lo, key.hi);
        if (c != v && note)
        {
            char text[96];
            std::snprintf(text, sizeof(text), "%g clamped to %g (%s is %g-%g)", static_cast<double>(v), static_cast<double>(c), key.key,
                          static_cast<double>(key.lo), static_cast<double>(key.hi));
            *note += (note->empty() ? "" : "; ") + std::string(text);
        }
        return c;
    };
    if (value.is_null()) { return true; }
    switch (key.type)
    {
    case JobKeyType::Int:
    case JobKeyType::Number:
        if (!value.is_number())
        {
            why = "'" + name + "' takes a number";
            return false;
        }
        if (key.type == JobKeyType::Int) { out = static_cast<int>(std::lround(clamped(value.get<float>()))); }
        else { out = clamped(value.get<float>()); }
        return true;
    case JobKeyType::Text:
        if (!value.is_string())
        {
            why = "'" + name + "' takes text";
            return false;
        }
    {
        // A course written as the screen calls it: "classic" is the unnamed one, which a job names by no key.
        const std::string text = name == "track" ? TrackKey(value.get<std::string>()) : value.get<std::string>();
        if (!text.empty()) { out = text; }
        return true;
    }
    case JobKeyType::Names:
    {
        nlohmann::json names = nlohmann::json::array();
        if (value.is_string())
        {
            if (!value.get<std::string>().empty()) { names.push_back(value); }
        }
        else if (value.is_array())
        {
            for (const nlohmann::json& one : value)
            {
                if (!one.is_string())
                {
                    why = "'" + name + "' takes names";
                    return false;
                }
                if (!one.get<std::string>().empty()) { names.push_back(one); }
            }
        }
        else
        {
            why = "'" + name + "' takes a name or a list of names";
            return false;
        }
        if (!names.empty()) { out = std::move(names); }
        return true;
    }
    case JobKeyType::Hours:
        if (!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number())
        {
            why = "'" + name + "' takes [from, to], two clock times 0-24";
            return false;
        }
        {
            const float from = clamped(value[0].get<float>());
            const float to = clamped(value[1].get<float>());
            if (from == to)
            {
                why = "'" + name + "' from and to are the same time: never; null takes the key away (any time)";
                return false;
            }
            out = nlohmann::json::array({ from, to });
        }
        return true;
    case JobKeyType::Rivals:
    {
        if (!value.is_array())
        {
            why = "'" + name + "' takes a list of {kind, level}";
            return false;
        }
        if (value.size() > kMaxJobRivals)
        {
            why = "'" + name + "' takes at most " + std::to_string(kMaxJobRivals) + " rivals: the grid has four places";
            return false;
        }
        static const char* const kLevels[] = { "easy", "medium", "hard" };
        nlohmann::json rivals = nlohmann::json::array();
        for (const nlohmann::json& one : value)
        {
            std::string kind;
            int level = 1;
            if (one.is_string()) { kind = one.get<std::string>(); }
            else if (one.is_object())
            {
                const auto k = one.find("kind");
                if (k != one.end() && !k->is_string() && !k->is_null())
                {
                    why = "a rival's kind is a boat's name (its mesh's stem: police_boat)";
                    return false;
                }
                if (k != one.end() && k->is_string()) { kind = k->get<std::string>(); }
                const auto l = one.find("level");
                if (l != one.end() && l->is_number()) { level = std::clamp(static_cast<int>(std::lround(l->get<float>())), 0, 2); }
                else if (l != one.end() && l->is_string())
                {
                    const std::string text = l->get<std::string>();
                    const auto it = std::find_if(std::begin(kLevels), std::end(kLevels), [&](const char* n) { return text == n; });
                    if (it == std::end(kLevels))
                    {
                        why = "a rival's level is easy, medium or hard, not '" + text + "'";
                        return false;
                    }
                    level = static_cast<int>(it - std::begin(kLevels));
                }
                else if (l != one.end() && !l->is_null())
                {
                    why = "a rival's level is easy, medium or hard";
                    return false;
                }
            }
            else
            {
                why = "a rival is {kind, level} or a boat's name";
                return false;
            }
            nlohmann::json rival = nlohmann::json::object();
            if (!kind.empty()) { rival["kind"] = kind; }
            rival["level"] = kLevels[level];
            rivals.push_back(std::move(rival));
        }
        if (!rivals.empty()) { out = std::move(rivals); }
        return true;
    }
    case JobKeyType::Par:
    {
        if (!value.is_object())
        {
            why = "'" + name + "' takes { boat: seconds }";
            return false;
        }
        nlohmann::json par = nlohmann::json::object();
        for (auto it = value.begin(); it != value.end(); ++it)
        {
            if (it.key().empty() || !it->is_number())
            {
                why = "par of '" + it.key() + "' is not a time in seconds";
                return false;
            }
            par[it.key()] = clamped(it->get<float>());
        }
        if (!par.empty()) { out = std::move(par); }
        return true;
    }
    case JobKeyType::Medals:
        if (!value.is_array() || value.size() != 3 || !value[0].is_number() || !value[1].is_number() || !value[2].is_number())
        {
            why = "'" + name + "' takes [gold, silver, bronze] as times par";
            return false;
        }
        {
            const float gold = clamped(value[0].get<float>());
            const float silver = clamped(value[1].get<float>());
            const float bronze = clamped(value[2].get<float>());
            if (!(gold <= silver && silver <= bronze))
            {
                why = "'" + name + "' are [gold, silver, bronze], each at least the one before";
                return false;
            }
            out = nlohmann::json::array({ gold, silver, bronze });
        }
        return true;
    }
    why = "'" + name + "' is of no type this build writes";
    return false;
}

const JobKey* FindJobKey(std::string_view key)
{
    for (const JobKey& entry : JobKeys())
    {
        if (key == entry.key) { return &entry; }
    }
    return nullptr;
}

std::string BoatKindOf(const std::string& asset)
{
    std::string name = asset;
    const std::size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) { name = name.substr(slash + 1); }
    const std::size_t dot = name.find('.');
    if (dot != std::string::npos) { name = name.substr(0, dot); }
    return name;
}

std::string ObjectKeyOf(const std::string& levelPath, std::uint64_t id, const std::string& name)
{
    return BoatKindOf(levelPath) + "#" + (id != 0 ? std::to_string(id) : name); // the stem, as a boat's kind is
}

std::string JobKeyOf(const std::string& levelPath, const Job& job) { return ObjectKeyOf(levelPath, job.id, job.name); }

void ReadJobKeys(const nlohmann::json& object, std::uint64_t id, const std::string& name, const Math::float3& position, Job& out)
{
    out = Job{};
    out.id = id;
    out.name = name;
    out.position = position;
    if (!object.is_object()) // its keys could not be walked (key() throws on anything else)
    {
        out.problems.push_back("is not an object");
        return;
    }
    out.kindName = TextOf(object, "kind", out);
    out.kind = JobKindFromName(out.kindName);
    if (out.kind == JobKind::Unknown)
    {
        out.problems.push_back(out.kindName.empty() ? "has no 'kind' (" + JobKindsPlayedText() + ")"
                                                    : "'kind' " + out.kindName + " is not one this build knows (" + JobKindsPlayedText() + ")");
    }

    // A key this kind does not take is a problem, as one the table does not have (a later step's, a typing error).
    for (auto it = object.begin(); it != object.end(); ++it)
    {
        if (std::find_if(std::begin(kObjectKeys), std::end(kObjectKeys), [&](const char* key) { return it.key() == key; }) != std::end(kObjectKeys)) { continue; }
        const JobKey* key = FindJobKey(it.key());
        if (!key)
        {
            out.problems.push_back("'" + it.key() + "' is no job's key");
            continue;
        }
        if (out.kind != JobKind::Unknown && (key->kinds & JobKindBit(out.kind)) == 0)
        {
            out.problems.push_back("'" + it.key() + "' is not a key of a " + JobKindName(out.kind) + " job: not read");
        }
    }
    const auto takes = [&](const char* key) {
        const JobKey* entry = FindJobKey(key);
        return entry && (out.kind == JobKind::Unknown || (entry->kinds & JobKindBit(out.kind)) != 0);
    };

    out.title = TextOf(object, "title", out);
    if (takes("reward"))
    {
        const float reward = NumberOf(object, "reward", 0.0f, out);
        if (reward < 0.0f) { out.problems.push_back(Problem("reward", "is under 0: 0")); }
        const JobKey& rewardKey = *FindJobKey("reward");
        out.reward = static_cast<int>(std::lround(std::clamp(reward, rewardKey.lo, rewardKey.hi)));
    }
    if (const auto it = object.find("requires"); it != object.end())
    {
        if (it->is_string()) { out.required.push_back(it->get<std::string>()); }
        else if (it->is_array())
        {
            for (const nlohmann::json& one : *it)
            {
                if (one.is_string() && !one.get<std::string>().empty()) { out.required.push_back(one.get<std::string>()); }
                else { out.problems.push_back(Problem("requires", "holds something that is not a name")); }
            }
        }
        else { out.problems.push_back(Problem("requires", "is neither a name nor a list of names")); }
    }
    if (const auto it = object.find("hours"); it != object.end() && takes("hours"))
    {
        if (it->is_array() && it->size() == 2 && (*it)[0].is_number() && (*it)[1].is_number())
        {
            const float from = (*it)[0].get<float>();
            const float to = (*it)[1].get<float>();
            if (from >= 0.0f && from <= 24.0f && to >= 0.0f && to <= 24.0f)
            {
                out.hoursFrom = from;
                out.hoursTo = to;
            }
            else { out.problems.push_back(Problem("hours", "are not two clock times 0-24: any time")); }
        }
        else { out.problems.push_back(Problem("hours", "is not [from, to]: any time")); }
    }
    if (takes("timeLimit")) { out.timeLimit = std::max(NumberOf(object, "timeLimit", 0.0f, out), 0.0f); }
    if (takes(kUnlockKey))
    {
        out.unlock = TextOf(object, kUnlockKey, out);
        if (out.unlock.empty() && out.kind == JobKind::Purchase) { out.problems.push_back("has no 'unlock': it sells no lamp"); }
        const JobKey& priceKey = *FindJobKey("price");
        const float price = NumberOf(object, "price", 0.0f, out);
        if (price < priceKey.lo || price > priceKey.hi) { out.problems.push_back(Problem("price", "is out of 0-1000000: clamped")); }
        out.price = static_cast<int>(std::lround(std::clamp(price, priceKey.lo, priceKey.hi)));
    }

    if (takes("to"))
    {
        // J6, J7: the zones by name -- which object they are is the level's (FindZone, when a session begins).
        if (takes("from")) { out.from = TextOf(object, "from", out); }
        if (takes("at")) { out.at = TextOf(object, "at", out); }
        out.to = TextOf(object, "to", out);
        if (out.kind == JobKind::Delivery && out.from.empty()) { out.problems.push_back("has no 'from': the zone its boxes are taken on in"); }
        if (out.kind == JobKind::Salvage && out.at.empty()) { out.problems.push_back("has no 'at': the zone its boxes float in"); }
        if (IsCargoJob(out.kind) && out.to.empty()) { out.problems.push_back("has no 'to': the zone they are handed over in"); }
        const JobKey& cargoKey = *FindJobKey("cargo");
        const float cargo = NumberOf(object, "cargo", 4.0f, out);
        if (cargo < cargoKey.lo || cargo > cargoKey.hi) { out.problems.push_back(Problem("cargo", "is out of 1-16: clamped")); }
        out.cargo = static_cast<int>(std::lround(std::clamp(cargo, cargoKey.lo, cargoKey.hi)));
    }
    if (takes("track")) { out.track = TrackKey(TextOf(object, "track", out)); }
    if (takes("laps"))
    {
        const JobKey& lapsKey = *FindJobKey("laps");
        const float laps = NumberOf(object, "laps", 1.0f, out);
        out.laps = static_cast<int>(std::lround(std::clamp(laps, lapsKey.lo, lapsKey.hi)));
        if (laps < lapsKey.lo || laps > lapsKey.hi) { out.problems.push_back(Problem("laps", "is out of 1-20: clamped")); }
    }
    if (takes("boat"))
    {
        out.boat = TextOf(object, "boat", out);
        const JobKey& paceKey = *FindJobKey("pace");
        const float pace = NumberOf(object, "pace", out.pace, out);
        out.pace = std::clamp(pace, paceKey.lo, paceKey.hi);
        if (pace < paceKey.lo || pace > paceKey.hi) { out.problems.push_back(Problem("pace", "is out of 0.3-1: clamped")); }
    }
    if (takes("rivals"))
    {
        if (const auto it = object.find("rivals"); it != object.end())
        {
            if (!it->is_array()) { out.problems.push_back(Problem("rivals", "is not a list")); }
            else
            {
                for (const nlohmann::json& one : *it)
                {
                    if (out.rivals.size() >= kMaxJobRivals)
                    {
                        out.problems.push_back("more than " + std::to_string(kMaxJobRivals) + " rivals: the grid has four places");
                        break;
                    }
                    JobRival rival;
                    if (one.is_object())
                    {
                        const auto kind = one.find("kind");
                        if (kind != one.end() && kind->is_string()) { rival.kind = kind->get<std::string>(); }
                        else if (kind != one.end()) { out.problems.push_back("a rival's 'kind' is not text: the fleet's next"); }
                        const auto level = one.find("level");
                        rival.level = level != one.end() ? LevelOf(*level, out) : 1;
                    }
                    else if (one.is_string()) { rival.kind = one.get<std::string>(); } // a kind alone: medium
                    else
                    {
                        out.problems.push_back("a rival is neither {kind, level} nor a kind");
                        continue;
                    }
                    out.rivals.push_back(std::move(rival));
                }
            }
        }
    }
    if (takes("par"))
    {
        if (const auto it = object.find("par"); it != object.end())
        {
            if (!it->is_object()) { out.problems.push_back(Problem("par", "is not { boat: seconds }")); }
            else
            {
                for (auto one = it->begin(); one != it->end(); ++one)
                {
                    if (one->is_number() && one->get<float>() > 0.0f) { out.par[one.key()] = one->get<float>(); }
                    else { out.problems.push_back("par of '" + one.key() + "' is not a time over 0"); }
                }
            }
        }
    }
    if (takes("medals"))
    {
        if (const auto it = object.find("medals"); it != object.end())
        {
            const bool three = it->is_array() && it->size() == 3 && (*it)[0].is_number() && (*it)[1].is_number() && (*it)[2].is_number();
            const float gold = three ? (*it)[0].get<float>() : 0.0f;
            const float silver = three ? (*it)[1].get<float>() : 0.0f;
            const float bronze = three ? (*it)[2].get<float>() : 0.0f;
            if (three && gold > 0.0f && gold <= silver && silver <= bronze)
            {
                out.medals[0] = gold;
                out.medals[1] = silver;
                out.medals[2] = bronze;
            }
            else { out.problems.push_back(Problem("medals", "are not [gold, silver, bronze], each at least the one before: 1.0, 1.06, 1.15")); }
        }
    }
}
} // namespace game
