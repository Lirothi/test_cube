#if WITH_EDITOR
#include "editor/scene/EditorJob.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "app/game/JobJson.h"
#include "app/game/RaceCourseJson.h"
#include "rendering/debug/DebugDraw.h"

namespace editorjob
{
    namespace
    {
        const char* NameStem(game::JobKind kind)
        {
            switch (kind)
            {
            case game::JobKind::TimeTrial: return "Time trial";
            case game::JobKind::Purchase: return "Lights";
            case game::JobKind::Delivery: return "Delivery";
            case game::JobKind::Salvage: return "Salvage";
            case game::JobKind::Chase: return "Chase";
            default: return "Race";
            }
        }

        game::RaceCourse CourseOf(const EditorSceneDocument& document)
        {
            game::RaceCourse course;
            for (const EditorObject& object : document.Objects())
            {
                if (object.enabled) { game::ReadRaceKeys(object.properties, object.transform.position, course); }
            }
            return course;
        }

        // Play's reader (game::ReadGameKeys) over the document's enabled zones.
        game::LevelGameData ZonesOf(const EditorSceneDocument& document)
        {
            game::LevelGameData data;
            for (const EditorObject& object : document.Objects())
            {
                if (!object.enabled || object.type != levelzone::kTypeName) { continue; }
                game::ObjectPlace place;
                place.position = object.transform.position;
                place.yawDeg = object.transform.rotationDeg.y;
                place.scale = object.transform.scale;
                game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, place, data);
            }
            return data;
        }
    }

    EditorObject BuildObject(const EditorSceneDocument& document, game::JobKind kind, const Math::float3& at)
    {
        // The level's next number of the kind: a job's name is what another one's "requires" names, so two alike would be one.
        const std::string stem = NameStem(kind);
        int highest = 0;
        for (const EditorObject& object : document.Objects())
        {
            if (!IsJob(object) || object.name.size() <= stem.size() + 1 || object.name.compare(0, stem.size() + 1, stem + " ") != 0) { continue; }
            const std::string number = object.name.substr(stem.size() + 1);
            if (number.find_first_not_of("0123456789") == std::string::npos) { highest = std::max(highest, std::atoi(number.c_str())); }
        }

        EditorObject object;
        object.name = stem + " " + std::to_string(highest + 1);
        object.type = game::kJobType;
        object.enabled = true;
        object.transform.position = at;
        object.transform.rotationDeg = Math::float3(0.0f, 0.0f, 0.0f);
        object.transform.scale = Math::float3(1.0f, 1.0f, 1.0f);
        object.properties = nlohmann::json::object();
        object.properties["kind"] = game::JobKindName(kind);
        object.properties[kind == game::JobKind::Purchase ? "price" : "reward"] = 100; // J5: lights cost, the others pay
        return object;
    }

    game::Job Read(const EditorObject& object)
    {
        game::Job job;
        game::ReadJobKeys(object.properties, object.id.value, object.name, object.transform.position, job);
        return job;
    }

    bool SetKey(nlohmann::json& properties, std::string_view key, const nlohmann::json& value, std::string& why, std::string& note)
    {
        if (!properties.is_object()) { properties = nlohmann::json::object(); }
        if (key == "kind")
        {
            const game::JobKind kind = value.is_string() ? game::JobKindFromName(value.get<std::string>()) : game::JobKind::Unknown;
            if (kind == game::JobKind::Unknown)
            {
                why = "a job's kind is one of " + game::JobKindsPlayedText();
                return false;
            }
            properties["kind"] = game::JobKindName(kind);
            std::string dropped;
            for (const game::JobKey& entry : game::JobKeys())
            {
                if ((entry.kinds & game::JobKindBit(kind)) == 0 && properties.contains(entry.key))
                {
                    properties.erase(entry.key);
                    dropped += std::string(dropped.empty() ? "" : ", ") + entry.key;
                }
            }
            if (!dropped.empty()) { note = std::string("a ") + game::JobKindName(kind) + " job takes no " + dropped + ": gone"; }
            return true;
        }
        const game::JobKey* entry = game::FindJobKey(key);
        if (!entry)
        {
            why = "'" + std::string(key) + "' is no job's key: kind";
            for (const game::JobKey& one : game::JobKeys()) { why += std::string(", ") + one.key; }
            return false;
        }
        const auto kindIt = properties.find("kind");
        const game::JobKind kind = kindIt != properties.end() && kindIt->is_string() ? game::JobKindFromName(kindIt->get<std::string>()) : game::JobKind::Unknown;
        if (kind != game::JobKind::Unknown && (entry->kinds & game::JobKindBit(kind)) == 0)
        {
            why = "'" + std::string(key) + "' is not a key of a " + game::JobKindName(kind) + " job";
            return false;
        }
        nlohmann::json normal;
        if (!game::JobKeyValue(*entry, value, normal, why, &note)) { return false; }
        if (normal.is_null()) { properties.erase(entry->key); }
        else { properties[entry->key] = std::move(normal); }
        return true;
    }

    std::vector<std::string> TrackNames(const EditorSceneDocument& document)
    {
        return CourseOf(document).TrackNames();
    }

    std::vector<std::string> ZoneNames(const EditorSceneDocument& document)
    {
        std::vector<std::string> names;
        for (const game::GameZone& zone : ZonesOf(document).zones)
        {
            if (zone.footprint.shape == levelzone::Shape::Spline || zone.name.empty()) { continue; } // a job's zone is a circle or a rectangle
            if (std::find(names.begin(), names.end(), zone.name) == names.end()) { names.push_back(zone.name); }
        }
        return names;
    }

    std::string ZoneProblem(const EditorSceneDocument& document, const std::string& name)
    {
        if (name.empty()) { return "names no zone"; }
        std::string why;
        return game::FindZone(ZonesOf(document), name, why) ? std::string() : why;
    }

    std::vector<std::string> FleetKinds(const EditorSceneDocument& document)
    {
        std::vector<std::string> kinds;
        for (const std::string& asset : CourseOf(document).fleet)
        {
            const std::string kind = game::BoatKindOf(asset);
            if (std::find(kinds.begin(), kinds.end(), kind) == kinds.end()) { kinds.push_back(kind); }
        }
        return kinds;
    }

    std::string BoatProblem(const EditorSceneDocument& document, const std::string& kind)
    {
        const std::vector<std::string> fleet = FleetKinds(document);
        if (fleet.empty()) { return "no boat of the level carries raceBot"; }
        if (!kind.empty() && std::find(fleet.begin(), fleet.end(), kind) == fleet.end()) { return "no boat of kind '" + kind + "' carries raceBot"; }
        return {};
    }

    const EditorObject* FindByName(const EditorSceneDocument& document, const std::string& name)
    {
        for (const EditorObject& object : document.Objects())
        {
            if (IsJob(object) && object.name == name) { return &object; }
        }
        return nullptr;
    }

    void Draw(DebugDrawSystem& draw, const EditorObject& object, bool selected)
    {
        const Math::float4 colour = !object.enabled ? Math::float4(0.45f, 0.45f, 0.45f, 0.5f)
            : selected ? Math::float4(1.0f, 0.78f, 0.2f, 1.0f)
                       : Math::float4(1.0f, 0.55f, 0.25f, 0.9f);
        const Math::float3 foot = object.transform.position;
        const Math::float3 top(foot.x, foot.y + kMastHeight, foot.z);
        draw.AddLine(foot, top, colour);
        // The flag: a pennant off the mast's top, the same way from every side (a cross of two).
        const Math::float3 low(top.x, top.y - 1.4f, top.z);
        const Math::float3 tips[] = { { 1.6f, -0.7f, 0.0f }, { 0.0f, -0.7f, 1.6f } };
        for (const Math::float3& tip : tips)
        {
            draw.AddLine(top, top + tip, colour);
            draw.AddLine(top + tip, low, colour);
        }
        // A ring at its foot: where the beacon stands, on the water as on the sand.
        constexpr int kSegments = 20;
        constexpr float kPi = 3.14159265358979f;
        constexpr float kRadius = 1.5f;
        for (int i = 0; i < kSegments; ++i)
        {
            const float a0 = 2.0f * kPi * static_cast<float>(i) / kSegments;
            const float a1 = 2.0f * kPi * static_cast<float>(i + 1) / kSegments;
            draw.AddLine(foot + Math::float3(std::cos(a0) * kRadius, 0.0f, std::sin(a0) * kRadius),
                         foot + Math::float3(std::cos(a1) * kRadius, 0.0f, std::sin(a1) * kRadius), colour);
        }
    }
}

#endif // WITH_EDITOR
