#if WITH_EDITOR
#include "editor/ui/JobPropertyDrawer.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "app/game/JobJson.h"
#include "editor/EditorContext.h"
#include "editor/EditorExtensionRegistry.h"
#include "editor/EditorFraming.h" // WhereTheCameraLooks
#include "editor/commands/EditObjectPropertiesCommand.h"
#include "editor/commands/EditorCommandStack.h"
#include "editor/commands/TransformObjectCommand.h"
#include "editor/scene/EditorJob.h"
#include "imgui.h"

namespace
{
    constexpr const char* kLevels[] = { "easy", "medium", "hard" };

    nlohmann::json RivalsJson(const std::vector<game::JobRival>& rivals)
    {
        nlohmann::json list = nlohmann::json::array();
        for (const game::JobRival& rival : rivals)
        {
            nlohmann::json one = { { "level", rival.level } };
            if (!rival.kind.empty()) { one["kind"] = rival.kind; }
            list.push_back(std::move(one));
        }
        return list;
    }

    nlohmann::json ParJson(const std::map<std::string, float>& par)
    {
        nlohmann::json object = nlohmann::json::object();
        for (const auto& [boat, seconds] : par) { object[boat] = seconds; }
        return object;
    }

    class JobPropertyDrawer final : public IEditorPropertyDrawer
    {
    public:
        std::string_view Type() const override { return game::kJobType; }

        void Draw(EditorContext& ctx, EditorCommandStack& commandStack, const AssetRegistry& registry, EditorObject& obj) const override
        {
            (void)registry;
            const game::Job job = editorjob::Read(obj);
            if (job.id != shownId_)
            {
                shownId_ = job.id;
                refused_.clear();
            }

            // A whole edit, one undo entry: the key set on a copy, the copy committed.
            const auto set = [&](std::string_view key, const nlohmann::json& value)
            {
                nlohmann::json after = obj.properties;
                std::string why;
                std::string note;
                if (!editorjob::SetKey(after, key, value, why, note))
                {
                    refused_ = why;
                    return;
                }
                refused_ = note;
                commandStack.Execute(ctx, std::make_unique<EditObjectPropertiesCommand>(obj.id, obj.properties, std::move(after), "Edit Job"));
            };
            // A drag: live in place, one undo entry from where it started to where it was let go.
            const auto dragged = [&](bool edited, std::string_view key, const nlohmann::json& value)
            {
                if (ImGui::IsItemActivated()) { before_ = obj.properties; }
                if (edited)
                {
                    std::string why;
                    std::string note;
                    if (!editorjob::SetKey(obj.properties, key, value, why, note)) { refused_ = why; }
                }
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    commandStack.Execute(ctx, std::make_unique<EditObjectPropertiesCommand>(obj.id, before_, obj.properties, "Edit Job"));
                }
            };
            const auto hint = [](const game::JobKey& key)
            {
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s (\"%s\")", key.hint, key.key); }
            };

            if (ImGui::Button("Where the camera looks"))
            {
                EditorTransform after = obj.transform;
                after.position = editorframing::WhereTheCameraLooks(ctx.scene);
                commandStack.Execute(ctx, std::make_unique<TransformObjectCommand>(obj.id, obj.transform, after));
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Its beacon: where the job is seen in the world -- over its course's start, usually."); }

            ImGui::SeparatorText("Job");
            const std::string kindPreview = job.kind != game::JobKind::Unknown ? game::JobKindTitle(job.kind)
                                          : job.kindName.empty()             ? std::string("(none)")
                                                                             : job.kindName + " (not in this build)";
            if (ImGui::BeginCombo("Kind", kindPreview.c_str()))
            {
                for (const game::JobKind kind : game::kJobKindsPlayed)
                {
                    if (ImGui::Selectable(game::JobKindTitle(kind), kind == job.kind) && kind != job.kind) { set("kind", game::JobKindName(kind)); }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("race: against the level's race bots on a course, paid by the place.\n"
                                  "time trial: alone on a course against the clock, paid by a new medal.\n"
                                  "lights: bought on the board, once -- every lamp with its Unlock label burns in Play from then on.\n"
                                  "delivery: boxes taken aboard in one zone, handed over in another, paid by the share that arrives.\n"
                                  "salvage: boxes afloat in a zone, taken up lying still beside each, handed over in another.\n"
                                  "chase: a boat of the level's fleet runs away along a course; caught before it has run its laps, it pays whole.\n"
                                  "A key the new kind does not take goes with the change (one undo entry).");
            }

            const std::vector<std::string> fleet = editorjob::FleetKinds(ctx.document);
            for (const game::JobKey& key : game::JobKeys())
            {
                if (job.kind != game::JobKind::Unknown && (key.kinds & game::JobKindBit(job.kind)) == 0) { continue; }
                ImGui::PushID(key.key);
                const std::string name = key.key;
                if (name == "title")
                {
                    char text[128];
                    std::snprintf(text, sizeof(text), "%s", job.title.c_str());
                    if (ImGui::InputText("Title", text, sizeof(text), ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit())
                    {
                        if (text != job.title) { set("title", std::string(text)); }
                    }
                    hint(key);
                }
                else if (name == "reward")
                {
                    int reward = job.reward;
                    const bool edited = ImGui::DragInt("Reward", &reward, 1.0f, static_cast<int>(key.lo), static_cast<int>(key.hi), "%d coins", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "reward", reward);
                    hint(key);
                }
                else if (name == "price") // J5: a purchase's
                {
                    int price = job.price;
                    const bool edited = ImGui::DragInt("Price", &price, 1.0f, static_cast<int>(key.lo), static_cast<int>(key.hi), "%d coins", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "price", price);
                    hint(key);
                }
                else if (name == game::kUnlockKey) // J5: the label of the lamps it sells (the lamps' Unlock, the Game section's)
                {
                    char text[96];
                    std::snprintf(text, sizeof(text), "%s", job.unlock.c_str());
                    if (ImGui::InputText("Unlock", text, sizeof(text), ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit())
                    {
                        if (text != job.unlock) { set(game::kUnlockKey, std::string(text)); }
                    }
                    hint(key);
                    std::size_t lamps = 0;
                    const auto carries = [&](const EditorObject& other) {
                        const auto it = other.properties.find(game::kUnlockKey);
                        return !job.unlock.empty() && it != other.properties.end() && it->is_string() && it->get<std::string>() == job.unlock;
                    };
                    for (const EditorObject& other : ctx.document.Objects()) { lamps += carries(other) ? 1u : 0u; }      // glowing meshes
                    for (const EditorObject& other : ctx.document.Environment()) { lamps += carries(other) ? 1u : 0u; } // lights
                    ImGui::TextDisabled("%zu lamp(s) of the level carry it", lamps);
                }
                else if (name == "requires")
                {
                    std::string preview;
                    for (const std::string& one : job.required) { preview += (preview.empty() ? "" : ", ") + one; }
                    if (ImGui::BeginCombo("Requires", preview.empty() ? "nothing" : preview.c_str()))
                    {
                        std::vector<std::string> names;
                        for (const EditorObject& other : ctx.document.Objects())
                        {
                            if (editorjob::IsJob(other) && other.id.value != obj.id.value && std::find(names.begin(), names.end(), other.name) == names.end())
                            {
                                names.push_back(other.name);
                            }
                        }
                        for (const std::string& one : job.required)
                        {
                            if (std::find(names.begin(), names.end(), one) == names.end()) { names.push_back(one); }
                        }
                        for (const std::string& one : names)
                        {
                            const bool held = std::find(job.required.begin(), job.required.end(), one) != job.required.end();
                            const std::string label = editorjob::FindByName(ctx.document, one) ? one : one + " (no job of that name)";
                            if (ImGui::Selectable(label.c_str(), held, ImGuiSelectableFlags_DontClosePopups))
                            {
                                std::vector<std::string> after = job.required;
                                if (held) { after.erase(std::remove(after.begin(), after.end(), one), after.end()); }
                                else { after.push_back(one); }
                                set("requires", after);
                            }
                        }
                        if (names.empty()) { ImGui::TextDisabled("No other job in the level."); }
                        ImGui::EndCombo();
                    }
                    hint(key);
                }
                else if (name == "hours")
                {
                    bool any = job.hoursFrom < 0.0f;
                    if (ImGui::Checkbox("Any time", &any)) { set("hours", any ? nlohmann::json() : nlohmann::json::array({ 8.0f, 20.0f })); }
                    hint(key);
                    if (!any)
                    {
                        float hours[2] = { job.hoursFrom, job.hoursTo };
                        const bool edited = ImGui::DragFloat2("Hours", hours, 0.05f, key.lo, key.hi, "%.2f h", ImGuiSliderFlags_AlwaysClamp);
                        dragged(edited, "hours", nlohmann::json::array({ hours[0], hours[1] }));
                        hint(key);
                    }
                }
                else if (name == "timeLimit")
                {
                    float limit = job.timeLimit;
                    const bool edited = ImGui::DragFloat("Time limit", &limit, 1.0f, key.lo, key.hi, limit > 0.0f ? "%.0f s" : "none", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "timeLimit", limit > 0.0f ? nlohmann::json(limit) : nlohmann::json());
                    hint(key);
                }
                else if (name == "track")
                {
                    const std::vector<std::string> tracks = editorjob::TrackNames(ctx.document);
                    const bool known = std::find(tracks.begin(), tracks.end(), job.track) != tracks.end();
                    const std::string preview = game::TrackDisplayName(job.track) + (job.track.empty() ? " (unnamed)" : "") + (known ? "" : " (no such course)");
                    if (ImGui::BeginCombo("Course", preview.c_str()))
                    {
                        if (ImGui::Selectable("classic (unnamed)", job.track.empty()) && !job.track.empty()) { set("track", nlohmann::json()); }
                        for (const std::string& track : tracks)
                        {
                            if (track.empty()) { continue; } // the first, above
                            if (ImGui::Selectable(track.c_str(), track == job.track) && track != job.track) { set("track", track); }
                        }
                        ImGui::EndCombo();
                    }
                    hint(key);
                }
                else if (name == "laps")
                {
                    int laps = job.laps;
                    const bool edited = ImGui::DragInt("Laps", &laps, 0.05f, static_cast<int>(key.lo), static_cast<int>(key.hi), "%d", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "laps", laps);
                    hint(key);
                }
                else if (name == "boat") // J9: the boat that runs away
                {
                    const std::string problem = editorjob::BoatProblem(ctx.document, job.boat);
                    const std::string preview = (job.boat.empty() ? std::string("the fleet's first") : job.boat) + (problem.empty() ? "" : " (none here)");
                    if (ImGui::BeginCombo("Boat", preview.c_str()))
                    {
                        if (ImGui::Selectable("the fleet's first", job.boat.empty()) && !job.boat.empty()) { set("boat", nlohmann::json()); }
                        for (const std::string& boat : fleet)
                        {
                            if (ImGui::Selectable(boat.c_str(), boat == job.boat) && boat != job.boat) { set("boat", boat); }
                        }
                        if (fleet.empty()) { ImGui::TextDisabled("No boat of the level carries raceBot."); }
                        ImGui::EndCombo();
                    }
                    hint(key);
                }
                else if (name == "pace")
                {
                    float pace = job.pace;
                    const bool edited = ImGui::DragFloat("Pace", &pace, 0.005f, key.lo, key.hi, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "pace", pace);
                    hint(key);
                }
                else if (name == "from" || name == "at" || name == "to") // J6, J7: a zone of the level by its name
                {
                    const std::string& zone = name == "from" ? job.from : name == "at" ? job.at : job.to;
                    const std::vector<std::string> zones = editorjob::ZoneNames(ctx.document);
                    const bool known = std::find(zones.begin(), zones.end(), zone) != zones.end();
                    const std::string preview = zone.empty() ? std::string("(none)") : zone + (known ? "" : " (no such circle or rectangle)");
                    if (ImGui::BeginCombo(name == "from" ? "From zone" : name == "at" ? "Boxes' zone" : "To zone", preview.c_str()))
                    {
                        for (const std::string& one : zones)
                        {
                            if (ImGui::Selectable(one.c_str(), one == zone) && one != zone) { set(key.key, one); }
                        }
                        if (zones.empty()) { ImGui::TextDisabled("No circle or rectangle zone in the level (Create > Zone)."); }
                        ImGui::EndCombo();
                    }
                    hint(key);
                }
                else if (name == "cargo")
                {
                    int boxes = job.cargo;
                    const bool edited = ImGui::DragInt("Boxes", &boxes, 0.05f, static_cast<int>(key.lo), static_cast<int>(key.hi), "%d", ImGuiSliderFlags_AlwaysClamp);
                    dragged(edited, "cargo", boxes);
                    hint(key);
                }
                else if (name == "rivals")
                {
                    ImGui::TextUnformatted("Rivals");
                    hint(key);
                    std::vector<game::JobRival> rivals = job.rivals;
                    for (std::size_t i = 0; i < rivals.size(); ++i)
                    {
                        ImGui::PushID(static_cast<int>(i));
                        game::JobRival& rival = rivals[i];
                        ImGui::SetNextItemWidth(150.0f);
                        if (ImGui::BeginCombo("##boat", rival.kind.empty() ? "the fleet's next" : rival.kind.c_str()))
                        {
                            if (ImGui::Selectable("the fleet's next", rival.kind.empty()) && !rival.kind.empty())
                            {
                                rival.kind.clear();
                                set("rivals", RivalsJson(rivals));
                            }
                            for (const std::string& boat : fleet)
                            {
                                if (ImGui::Selectable(boat.c_str(), boat == rival.kind) && boat != rival.kind)
                                {
                                    rival.kind = boat;
                                    set("rivals", RivalsJson(rivals));
                                }
                            }
                            ImGui::EndCombo();
                        }
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(90.0f);
                        if (ImGui::BeginCombo("##level", kLevels[std::clamp(rival.level, 0, 2)]))
                        {
                            for (int level = 0; level < 3; ++level)
                            {
                                if (ImGui::Selectable(kLevels[level], level == rival.level) && level != rival.level)
                                {
                                    rival.level = level;
                                    set("rivals", RivalsJson(rivals));
                                }
                            }
                            ImGui::EndCombo();
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Remove"))
                        {
                            std::vector<game::JobRival> after = job.rivals;
                            after.erase(after.begin() + static_cast<std::ptrdiff_t>(i));
                            set("rivals", RivalsJson(after));
                        }
                        ImGui::PopID();
                    }
                    if (rivals.empty()) { ImGui::TextDisabled("None named: the fleet's boats in turn, three, at medium."); }
                    if (rivals.size() < game::kMaxJobRivals && ImGui::SmallButton("Add a rival"))
                    {
                        std::vector<game::JobRival> after = job.rivals;
                        after.push_back(game::JobRival{});
                        set("rivals", RivalsJson(after));
                    }
                }
                else if (name == "par")
                {
                    ImGui::TextUnformatted("Par");
                    hint(key);
                    std::map<std::string, float> par = job.par;
                    for (auto& [boat, seconds] : par)
                    {
                        ImGui::PushID(boat.c_str());
                        float value = seconds;
                        ImGui::SetNextItemWidth(150.0f);
                        const bool edited = ImGui::DragFloat(boat.c_str(), &value, 0.1f, key.lo, key.hi, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
                        std::map<std::string, float> after = job.par;
                        after[boat] = value;
                        dragged(edited, "par", ParJson(after));
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Remove"))
                        {
                            std::map<std::string, float> without = job.par;
                            without.erase(boat);
                            set("par", ParJson(without));
                        }
                        ImGui::PopID();
                    }
                    if (par.empty()) { ImGui::TextDisabled("No par: a time trial pays no medal on a boat without one."); }
                    std::vector<std::string> missing;
                    for (const std::string& boat : fleet)
                    {
                        if (par.count(boat) == 0) { missing.push_back(boat); }
                    }
                    if (!missing.empty())
                    {
                        ImGui::SetNextItemWidth(150.0f);
                        if (ImGui::BeginCombo("Add par for", "a boat"))
                        {
                            for (const std::string& boat : missing)
                            {
                                if (ImGui::Selectable(boat.c_str()))
                                {
                                    std::map<std::string, float> after = job.par;
                                    after[boat] = 120.0f;
                                    set("par", ParJson(after));
                                }
                            }
                            ImGui::EndCombo();
                        }
                    }
                }
                else if (name == "medals")
                {
                    float medals[3] = { job.medals[0], job.medals[1], job.medals[2] };
                    const bool edited = ImGui::DragFloat3("Medals", medals, 0.005f, key.lo, key.hi, "x%.2f", ImGuiSliderFlags_AlwaysClamp);
                    medals[1] = std::max(medals[1], medals[0]); // gold, silver, bronze: each at least the one before
                    medals[2] = std::max(medals[2], medals[1]);
                    dragged(edited, "medals", nlohmann::json::array({ medals[0], medals[1], medals[2] }));
                    hint(key);
                    if (obj.properties.contains("medals"))
                    {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Default")) { set("medals", nlohmann::json()); }
                    }
                }
                ImGui::PopID();
            }

            // What Play will find wrong with it (each a Warning naming the job when a session begins), and what the
            // document says against it: a name nothing answers to, a course the level has not.
            std::vector<std::string> problems = job.problems;
            for (const std::string& one : job.required)
            {
                if (!editorjob::FindByName(ctx.document, one)) { problems.push_back("requires '" + one + "', a job the level has not: never available"); }
            }
            if (job.kind == game::JobKind::Race || job.kind == game::JobKind::TimeTrial || job.kind == game::JobKind::Chase)
            {
                const std::vector<std::string> tracks = editorjob::TrackNames(ctx.document);
                if (std::find(tracks.begin(), tracks.end(), job.track) == tracks.end())
                {
                    problems.push_back(job.track.empty() ? std::string("the level has no unnamed course (marks with raceGate and no raceTrack)")
                                                         : "no course '" + job.track + "' in the level");
                }
            }
            if (job.kind == game::JobKind::Purchase && !job.unlock.empty())
            {
                // J5: lamps it sells -- a label nothing carries buys darkness (Play warns too, and the board refuses it).
                std::size_t lamps = 0;
                for (const std::vector<EditorObject>* list : { &ctx.document.Objects(), &ctx.document.Environment() })
                {
                    for (const EditorObject& other : *list)
                    {
                        const auto it = other.properties.find(game::kUnlockKey);
                        lamps += it != other.properties.end() && it->is_string() && it->get<std::string>() == job.unlock ? 1u : 0u;
                    }
                }
                if (lamps == 0) { problems.push_back("no light or glowing mesh carries the unlock '" + job.unlock + "': the board will not sell it"); }
            }
            if (job.kind == game::JobKind::Race && fleet.empty()) { problems.push_back("no boat in the level races as a bot (raceBot): a race has no rivals"); }
            if (job.kind == game::JobKind::Chase)
            {
                const std::string problem = editorjob::BoatProblem(ctx.document, job.boat);
                if (!problem.empty()) { problems.push_back(problem + ": the board will not give it"); }
            }
            if (game::IsCargoJob(job.kind))
            {
                // J6, J7: its zones as Play finds them -- a name no zone answers to, two that do, a spline (a job's zone is a
                // circle or a rectangle).
                const bool salvage = job.kind == game::JobKind::Salvage;
                for (const std::string* zone : { salvage ? &job.at : &job.from, &job.to })
                {
                    if (zone->empty()) { continue; } // the reader said so (job.problems)
                    const std::string problem = editorjob::ZoneProblem(ctx.document, *zone);
                    if (!problem.empty()) { problems.push_back(std::string(zone == &job.to ? "to: " : salvage ? "at: " : "from: ") + problem + ": the board will not give it"); }
                }
            }
            if (!problems.empty())
            {
                ImGui::SeparatorText("Problems");
                for (const std::string& one : problems) { ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", one.c_str()); }
            }
            if (!refused_.empty()) { ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.45f, 1.0f), "%s", refused_.c_str()); }
            ImGui::TextDisabled("Profile key: %s", game::JobKeyOf(ctx.document.LevelPath(), job).c_str());
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Where the player's progress on it is kept: the level file's name and this object's id. A rename keeps it.");
            }
        }

    private:
        mutable nlohmann::json before_;     // what a drag started from: one undo entry for all of it
        mutable std::string refused_;       // the last edit's refusal or note, until another job is shown
        mutable std::uint64_t shownId_ = 0;
    };
}

std::unique_ptr<IEditorPropertyDrawer> MakeJobPropertyDrawer()
{
    return std::make_unique<JobPropertyDrawer>();
}

#endif // WITH_EDITOR
