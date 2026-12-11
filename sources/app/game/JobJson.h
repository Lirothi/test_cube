#pragma once
// What a level object says to the game -- the race's keys (ReadRaceKeys), a job, a board -- from its level JSON or the
// editor document's properties: one reader for both (the editor's Play reads the document, a build without it the file).
// Beside Job.h and not in it: what holds a LevelGameData has no business with JSON. Nothing here throws: a key of another
// type is a problem of the job (a Warning when a session begins), the key's default meanwhile.
#include <cstdint>
#include <string>

#include "app/game/Job.h"
#include "app/game/RaceCourseJson.h"
#include "third_party/json/json.hpp"

namespace game
{
// A job object's keys. `id`, `name`, `position` are the object's (the file's "id", the document's EditorObject id).
void ReadJobKeys(const nlohmann::json& object, std::uint64_t id, const std::string& name, const Math::float3& position, Job& out);

// A value for one key of the table as the level file holds it (J3: the Inspector and setJob write through this): a
// number rounded or clamped to the key's range, one name as a list of one, a rival's level by its name. Null, an empty
// text or an empty list = the key goes (`out` null). False with `why` when the value is not of the key's shape; `note`
// (when given) says what was clamped.
bool JobKeyValue(const JobKey& key, const nlohmann::json& value, nlohmann::json& out, std::string& why, std::string* note = nullptr);

// Every game key of one enabled object of the level.
inline void ReadGameKeys(const nlohmann::json& object, const std::string& type, std::uint64_t id, const std::string& name, const Math::float3& position,
                         LevelGameData& out)
{
    ReadRaceKeys(object, position, out.course);
    if (type == kJobType)
    {
        Job job;
        ReadJobKeys(object, id, name, position, job);
        out.jobs.push_back(std::move(job));
    }
    const auto board = object.find(kJobBoardKey);
    if (board != object.end() && board->is_boolean() && board->get<bool>()) { out.boards.push_back(position); }
    const auto tent = object.find(kSleepKey);
    if (tent != object.end() && tent->is_boolean() && tent->get<bool>()) { out.tents.push_back(position); }
}
} // namespace game
