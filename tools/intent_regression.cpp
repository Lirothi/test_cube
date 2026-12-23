// CPU-only regression for the editor's natural-language command layer
// (docs/editor_llm_plan.md, E1/E3.1/E5/E6/E7). Build the engine Debug|x64, then this
// tool's vcxproj. No window, no device, no level or asset writes.
//
// What it is actually guarding:
//   * the grammar never GUESSES -- an unknown verb must decline, not pick something near;
//   * the registry and the grammar agree on which action ids exist (the plan's whole point
//     is that an action name cannot be invented, and that only holds while these two agree);
//   * PARAMETERS cannot be invented either -- ValidateParams refuses a wrong shape before
//     anything is previewed, and performs exactly the broadenings it documents;
//   * the selector reaches the same objects the outliner's search box would, and the
//     exclude / spatial narrowings actually narrow;
//   * an asset name resolves to ONE asset, or says it is ambiguous rather than picking;
//   * the refusals that protect a level: "all" with no filter, and a filter that matched
//     nothing.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <crtdbg.h> // main: no CRT window on an assert
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <string>
#include <vector>

#include "app/levels/LevelManager.h"
#include "app/levels/LevelMigration.h" // R9.5
#include "app/levels/LevelEnvironment.h" // R9.6b: the editor's road for the local lights
#include "app/scene/SceneObjectRegistry.h" // R9.6b: the object registry's road
#include "ocean/OceanRenderConfigJson.h" // R9.6b
#include "rendering/lighting/PointLight.h" // R9.6b
#include "rendering/lighting/SpotLight.h" // R9.6b
#include "app/scene/WindJson.h" // R22.c
#include "app/scene/Scene.h"
#include "rendering/scene/SceneRenderer.h" // R23: Scene.h no longer brings the render half (CheckFrameTables)
#include "app/scene/SceneObjectFactory.h"
#include "editor/scene/EditorPlayerStart.h"
#include "editor/EditorContext.h"
#include "editor/EditorExtensionRegistry.h"
#include "assets/AssetImporter.h"
#include "editor/assets/AssetRegistry.h"
#include "editor/assets/MaterialFileGen.h"
#include "editor/assets/MeshRestPose.h"
#include "editor/commands/EditorCommandStack.h"
#include "editor/commands/CompositeCommand.h" // TestACompositeThatThrowsTakesBackWhatItDid
#include "editor/commands/SetEnabledCommand.h"
#include "editor/commands/SetMaterialCommand.h"
#include "editor/scene/EditorZone.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/EditorIntentResolver.h"
#include "editor/intent/EnvironmentSettings.h"
#include "editor/intent/GrammarIntentSource.h"
#include "editor/intent/IntentNotes.h"
#include "editor/intent/IntentPrompt.h"
#include "editor/EditorObjectMatch.h"
#include "editor/intent/EditorRepoSearch.h"
#include "editor/intent/EditorSceneQuery.h"
#include "editor/intent/IntentSchema.h"
#include "editor/intent/EditorMcpServer.h"
#include "core/schema/KeyTable.h" // R9.1: the table of keys
#include "editor/dist/DistBuildJob.h"
#include "editor/ui/BuildDistributionPanel.h"
#include "editor/intent/LlmIntentSource.h"
#include "core/JsonField.h"                     // TestJsonFieldsAreReadWithoutThrowing
#include "materials/MaterialDataManager.h"      // TestAMaterialOfTheWrongTypeIsAnErrorNotACrash
#include "editor/serialization/LevelDocumentSerializer.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "rendering/lighting/LightManager.h" // R22.c: get_environment {runtime}
#include "rendering/wind/WindState.h"         // R22.c: get_environment {runtime}
#include "app/scene/TimeOfDaySettingsJson.h"
#include "app/scene/GtaoSettingsJson.h" // R9.2 golden
#include "app/scene/HeightFogSettingsJson.h" // R9.2 golden
#include "app/scene/SkyAtmosphereSettingsJson.h" // R9.2 golden
#include "app/scene/VolumetricCloudSettingsJson.h" // R9.2 golden
#include "app/scene/BloomSettingsJson.h" // R9.2 golden
#include "rendering/core/PhotographicSettingsJson.h" // R9.2 golden
#include "app/scene/TimeOfDay.h"
#include "rendering/lighting/NightLamps.h"
#include "rendering/core/Renderer.h"
#include "rendering/meshes/MeshManager.h"
#include "rendering/renderables/StaticMesh.h"          // TestRenderStateHandOver (R7.1)
#include "ocean/OceanBuoyancy.h"                   // TestWorldTablesForgetAnObject (R7.2b)
#include "core/threading/ThreadRole.h"            // TestRenderStateHandOver: the game's write, the hand-over
#include "vfx/ParticlePresets.h"                   // TestParticleFieldsOfAnotherTypeAreLeftAlone
#include "text/FontAtlas.h"                        // TestAFontTgaIsSizedByItsBytesNotItsHeader (LoadFontTga8)
#include "core/vfs/Vfs.h"                          // TestAMaterialMapNamedInCyrillicKeepsItsName (vfs::Widen)
#include "editor/intent/LlmClient.h"               // TestTheModelServersEndpointAnswerAndStop
#include "meshoptimizer/src/meshoptimizer.h" // TestTessyClusters: the builders compared
#include "rendering/meshes/TessyDag.h"         // TestTessyDag
#include "physics/PhysicsWorld.h"              // TestPhysicsRoad
#include "physics/WaterSurface.h"              // TestSalvage: calm water under a box
#include "app/scene/PlayerGates.h"            // R14.3a / R14.6: and the world layer's gates (the boats', the player's)
#include "app/scene/VesselSystem.h"           // TestChase: two boats over a physics world of their own
#include "app/game/RaceBot.h"                  // TestRaceCourseAndBot
#include "app/game/RaceCourseJson.h"
#include "editor/commands/SetVesselTuneCommand.h" // TestRaceCourseAndBot: a boat's own numbers
#include "app/game/Race.h"                         // TestEditorRaceTracks: the bots' race grid
#include "app/game/Profile.h"                      // TestPlayerProfile, TestProfileSlotIsTheSessions
#include "app/game/PlayWorld.h"                    // TestProfileSlotIsTheSessions: game::ProfileSystem
#include "app/game/BoatHelm.h"                     // TestJobs: the helm's interact key
#include "app/game/JobJson.h"                      // TestJobs
#include "app/game/JobSystem.h"                    // TestJobs
#include "app/game/Sleep.h"                        // TestTentSleep (J5)
#include "app/game/Finds.h"                        // TestFinds (J8)
#include "app/game/Cargo.h"                        // TestCargo (J6)
#include "app/levels/JsonLevel.h"                  // TestJobsInTheEditor: a saved level read back by the loader
#include "editor/scene/EditorJob.h"                // TestJobsInTheEditor, TestMcpDrivesTheSameRoad: placeJob
#include "rendering/core/UploadBatch.h"            // TestJobsInTheEditor: the loader's (never begun) batch
#include "rendering/renderables/RuntimeObjects.h"  // TestFinds: a hand-over that makes nothing
#include "editor/commands/SetRaceKeyCommand.h"    // TestEditorRaceTracks
#include "editor/scene/EditorRaceTracks.h"        // TestEditorRaceTracks
#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include "core/settings/SettingsSeries.h" // TestSettingsSeriesRestores
#include <array>
#include <cstring>
#include "rendering/renderables/GBufferRenderable.h"

using Json = nlohmann::json;

void Check(bool condition, const char* label)
{
    if (!condition)
    {
        throw std::runtime_error(label);
    }
}

void Check(bool condition, const std::string& label)
{
    if (!condition)
    {
        throw std::runtime_error(label);
    }
}

bool Near(float a, float b)
{
    return std::fabs(a - b) < 0.0001f;
}

// `key` is which property carries the asset. Real levels use BOTH: "mesh" is the modern
// .mesh.json reference and what the atoll's hundred palms are made of, "model" is the older
// raw-file one. The fixture used only "model" and so never noticed that "mesh" was missing
// from the search predicate -- a level full of date palms could not be searched for
// "date_palm" at all, in the outliner as well as here.
EditorObject MakeMeshWithKey(uint64_t id, const char* name, const char* key, const char* asset,
    Math::float3 position)
{
    EditorObject object;
    object.id.value = id;
    object.name = name;
    object.type = "staticMesh";
    object.transform.position = position;
    object.properties = Json{ { key, asset } };
    return object;
}

EditorObject MakeMesh(uint64_t id, const char* name, const char* model, Math::float3 position)
{
    return MakeMeshWithKey(id, name, "model", model, position);
}

// The level the plan's own example talks about: palms whose Russian name shares no
// letter with any asset name, plus something that must NOT be mistaken for one.
EditorSceneDocument MakePalmDocument()
{
    EditorSceneDocument document;
    document.Objects().push_back(MakeMesh(1, "Palm_001", "models/coconut_palm/coconut_palm.mesh.json", { 0.0f, 0.0f, 0.0f }));
    document.Objects().push_back(MakeMesh(2, "Palm_002", "models/coconut_palm/coconut_palm.mesh.json", { 10.0f, 0.0f, 0.0f }));
    // On the MODERN reference, like every palm in the real atoll level.
    document.Objects().push_back(MakeMeshWithKey(3, "Palm_003", "mesh",
        "models/date_palm/date_palm.mesh.json", { 100.0f, 0.0f, 0.0f }));
    document.Objects().push_back(MakeMesh(4, "Rock_001", "models/beach_rock/beach_rock.mesh.json", { 0.0f, 20.0f, 0.0f }));
    return document;
}

// ------------------------------------------------------------------ the registry

// The query list, the grammar and the reader are three statements of one contract, and the
// only reason the action registry survives is that a test says so out loud. A query the
// grammar permits but the dispatcher cannot run would be answered with a sentence saying
// it is not implemented -- valid, useless, and invisible until somebody typed the phrase
// that reached it.
void TestQueryListIntegrity()
{
    Check(!editorquery::All().empty(), "there is at least one query");
    for (const EditorQueryDesc& query : editorquery::All())
    {
        Check(!query.id.empty(), "query has an id");
        Check(query.description.size() > 20, "query carries a real description for the model");
        Check(editorquery::Find(std::string(query.id)) == &query, "Find returns the same entry");
    }
    Check(editorquery::Find("no_such_query") == nullptr, "unknown query id is not resolved");

    // Every name the grammar offers must be one the dispatcher answers. Reading it out of
    // the generated grammar rather than the list is the point: this catches the two drifting
    // apart, which comparing the list with itself could not.
    EditorSceneDocument document = MakePalmDocument();
    AssetRegistry assets;
    assets.Refresh();
    const intentschema::Vocabulary vocabulary = intentschema::BuildVocabulary(document, assets);
    const std::string gbnf = intentschema::BuildGbnf(vocabulary);
    // What matters is that the root REACHES the query branch, not how the alternation is
    // spelled. This asserted the exact text `root ::= command | query |` and duly failed
    // the day the root grew an optional `</think>` prefix -- a change that altered nothing
    // about which answers are legal. A test on formatting fails for reasons nobody cares
    // about and passes when the meaning drifts.
    {
        const std::size_t rootAt = gbnf.find("root ::=");
        Check(rootAt != std::string::npos, "the grammar has a root rule");
        const std::string root = gbnf.substr(rootAt, gbnf.find('\n', rootAt) - rootAt);
        for (const char* branch : { "command", "query", "chat", "needsapi", "unclear" })
        {
            Check(root.find(branch) != std::string::npos,
                std::string("the root offers the ") + branch + " branch");
        }
    }
    const std::size_t line = gbnf.find("queryname ::=");
    Check(line != std::string::npos, "the grammar has a queryname rule");
    const std::string rule = gbnf.substr(line, gbnf.find('\n', line) - line);
    for (const EditorQueryDesc& query : editorquery::All())
    {
        Check(rule.find("\\\"" + std::string(query.id) + "\\\"") != std::string::npos,
            "grammar lists query '" + std::string(query.id) + "'");
    }

    Check(gbnf.find("ask ::=") != std::string::npos,
        "the grammar spells a query as a LIST of asks");
    // groundHeight takes up to 64 points and its description tells the model to ask for
    // many at once. `pvalue` had no array-of-arrays production, so the sampler could not
    // emit one: a feature described in the prompt, implemented in the editor, and
    // unreachable in between.
    Check(gbnf.find("pointlist ::=") != std::string::npos &&
        gbnf.find("| pointlist") != std::string::npos,
        "a parameter can be a LIST of points, which groundHeight exists to take");
    // And `place` can be sampled at all: its items are objects, which pvalue cannot spell.
    Check(gbnf.find("placelist ::=") != std::string::npos &&
        gbnf.find("\\\"items\\\":\" placelist") != std::string::npos,
        "place's list of objects has a rule of its own, and place's parameters use it");

    // And the reader accepts what the grammar can produce, including the target it shares
    // with a command -- "the bounds of the palms" is the same narrowing as "delete the palms".
    EditorIntent intent;
    std::string error;
    Check(intentschema::ParseAnswer(
        R"({"kind":"query","ask":[)"
        R"({"query":"bounds","target":{"filter":["coconut_palm"],"scope":"all"}},)"
        R"({"query":"waterLevel"}]})",
        intent, error), "a batched query answer parses: " + error);
    Check(intent.kind == EditorIntentKind::Query, "kind is Query");
    Check(intent.asks.size() == 2, "both questions survive the read");
    Check(intent.asks[0].query == "bounds" && intent.asks[1].query == "waterLevel",
        "query names survive the read, in order");
    Check(intent.asks[0].target.filter.size() == 1 &&
        intent.asks[0].target.filter[0] == "coconut_palm",
        "a query carries the same target a command would");
    // Each ask owns its own target. Sharing one would make "the bounds of the palms and of
    // the rocks" quietly mean the bounds of whichever was read last.
    Check(intent.asks[1].target.filter.empty(), "a second ask does not inherit the first's target");

    Check(!intentschema::ParseAnswer(R"({"kind":"query","ask":[{"query":"invent_something"}]})",
        intent, error), "a query name that does not exist is refused, not answered");
    Check(!intentschema::ParseAnswer(R"({"kind":"query","ask":[]})", intent, error),
        "an empty ask list is refused rather than answered with nothing");
}

void TestRegistryIntegrity()
{
    const EditorActionRegistry& registry = EditorActionRegistry::Builtin();
    Check(!registry.Actions().empty(), "registry is not empty");

    for (const EditorActionDesc& action : registry.Actions())
    {
        Check(!action.id.empty(), "action has an id");
        // The description is what stops a model from guessing `bury` means "hide".
        Check(action.description.size() > 20, "action carries a real description");
        const bool wantsBuilder = action.effect == EditorActionEffect::DocumentEdit;
        Check(wantsBuilder == (action.build != nullptr),
            "only DocumentEdit actions build a command; selection-only and read-only do not");
        Check(registry.Find(action.id) == &action, "Find returns the same entry");

        for (const EditorActionParam& param : action.params)
        {
            Check(!param.name.empty(), "parameter has a name");
            Check(!param.description.empty(), "parameter carries a description for the model");
            Check((param.kind == EditorParamKind::Enum) == !param.values.empty(),
                "only enum parameters list permitted values");
        }
    }
    Check(registry.Find("no_such_action") == nullptr, "unknown id is not resolved");

    // spawn is the action whose noun is an asset rather than level objects. If that ever
    // silently goes back to Objects, "plant ten palms" starts matching existing palms.
    const EditorActionDesc* spawn = registry.Find("spawn");
    Check(spawn && spawn->target == EditorTargetKind::Asset, "spawn targets an asset");
}

// -------------------------------------------------------------- parameter typing

void TestParamsCannotBeInvented()
{
    const EditorActionDesc& spawn = *EditorActionRegistry::Builtin().Find("spawn");
    const EditorActionDesc& scale = *EditorActionRegistry::Builtin().Find("scale");
    const EditorActionDesc& randomizeRotation =
        *EditorActionRegistry::Builtin().Find("randomizeRotation");
    std::string error;

    Json missing = Json::object();
    Check(!ValidateParams(spawn, missing, error) && !error.empty(),
        "a missing required parameter is refused with a reason");

    Json wrongType = Json{ { "count", "ten" } };
    Check(!ValidateParams(spawn, wrongType, error), "a count of \"ten\" is refused");

    Json good = Json{ { "count", 10 } };
    Check(ValidateParams(spawn, good, error), "a well-formed parameter set passes");

    // The two broadenings the declaration promises, performed in ONE place so neither
    // source has to remember them.
    Json lone = Json{ { "value", 2.0 } };
    Check(ValidateParams(scale, lone, error), "a lone number is accepted where a vec3 belongs");
    Check(lone["value"].is_array() && lone["value"].size() == 3 &&
        Near(lone["value"][1].get<float>(), 2.0f), "and is broadened to all three axes");

    Json range = Json{ { "range", 45.0 } };
    Check(ValidateParams(randomizeRotation, range, error), "a lone number is accepted for a range");
    Check(range["range"].is_array() && range["range"].size() == 2,
        "and is broadened to [n, n]");

    Json badRange = Json{ { "range", Json::array({ 1.0, 2.0, 3.0 }) } };
    Check(!ValidateParams(randomizeRotation, badRange, error), "three numbers are not a range");

    Json badEnum = Json{ { "axis", "sideways" } };
    Check(!ValidateParams(randomizeRotation, badEnum, error), "an unknown enum value is refused");
    Json goodEnum = Json{ { "axis", "all" } };
    Check(ValidateParams(randomizeRotation, goodEnum, error), "a declared enum value passes");
}

// ------------------------------------------------------------------- the grammar

void TestGrammarDeclinesRatherThanGuesses(GrammarIntentSource& grammar,
    const EditorSceneDocument& document)
{
    // The phrase the whole plan is built around. The grammar must NOT answer it: no verb
    // it knows starts the sentence, and a near-miss here is a wrong edit on 247 objects.
    std::string whyNot;
    const EditorIntent intent = grammar.Parse("make all the palm trees red", whyNot);
    Check(intent.kind == EditorIntentKind::None, "unknown phrasing is declined");
    Check(!whyNot.empty(), "declining says why, so the caller can fall through to the model");

    std::string ignored;
    Check(grammar.Parse("", ignored).kind == EditorIntentKind::None,
        "empty phrase is declined");
    Check(grammar.Parse("   ", ignored).kind == EditorIntentKind::None,
        "blank phrase is declined");

    // Russian goes to the model by design; the grammar must not half-answer it.
    Check(grammar.Parse("\xd1\x80\xd0\xb0\xd1\x81\xd1\x81\xd0\xb0\xd0\xb4\xd0\xb8 10", ignored)
        .kind == EditorIntentKind::None,
        "a Russian phrase is declined, not half-parsed");
}

void TestGrammarEmitsOnlyRealActions(GrammarIntentSource& grammar,
    const EditorSceneDocument& document)
{
    // Every verb the help text advertises must round-trip to an action that exists. This
    // is the check that keeps "an action name cannot be invented" true for the fast path.
    const char* const phrases[] = {
        "select coconut_palm",
        "hide coconut_palm",
        "show coconut_palm",
        "enable coconut_palm",
        "disable coconut_palm",
        "delete coconut_palm",
        "remove coconut_palm",
        "duplicate coconut_palm",
        "bury coconut_palm",
        "spawn 10 coconut_palm",
        "scatter 3 coconut_palm",
        "plant 1 coconut_palm",
        "replace date_palm with coconut_palm",
        "move coconut_palm by 0 2 0",
        "rotate coconut_palm by 0 90 0",
        "scale coconut_palm by 1.2",
        "randomize yaw coconut_palm",
        "randomize scale coconut_palm",
    };
    for (const char* phrase : phrases)
    {
        std::string whyNot;
        const EditorIntent intent = grammar.Parse(phrase, whyNot);
        Check(intent.kind == EditorIntentKind::Command, phrase);
        Check(EditorActionRegistry::Builtin().Find(intent.action) != nullptr,
            std::string("grammar emitted an action the registry knows: ") + phrase);
        Check(intent.sourceLabel == "grammar", "intent names its source");
    }

    std::string whyNot;
    const EditorIntent hide = grammar.Parse("hide coconut_palm", whyNot);
    Check(hide.params.contains("enabled") && hide.params["enabled"].get<bool>() == false,
        "hide passes enabled=false");
    const EditorIntent show = grammar.Parse("show coconut_palm", whyNot);
    Check(show.params["enabled"].get<bool>() == true, "show passes enabled=true");
}

void TestGrammarSentenceShapes(GrammarIntentSource& grammar, const EditorSceneDocument& document)
{
    std::string whyNot;

    const EditorIntent bare = grammar.Parse("delete", whyNot);
    Check(bare.kind == EditorIntentKind::Command &&
        bare.target.scope == EditorIntentScope::Selected,
        "a bare verb acts on the selection, like the menu item does");

    const EditorIntent explicitSelected = grammar.Parse("bury selected", whyNot);
    Check(explicitSelected.target.scope == EditorIntentScope::Selected &&
        explicitSelected.target.filter.empty(),
        "'selected' is a scope word, not a filter needle");

    // The asset goes in target.asset, NOT in the filter: spawn's noun is a thing to
    // create, and putting it in the filter would make it a search over existing objects.
    const EditorIntent spawn = grammar.Parse("spawn 10 coconut_palm", whyNot);
    Check(spawn.target.kind == EditorTargetKind::Asset, "spawn targets an asset");
    Check(spawn.target.asset == "coconut_palm", "the asset is the asset, not a filter needle");
    Check(spawn.target.filter.empty(), "and the filter stays empty");
    Check(spawn.params["count"].get<int>() == 10, "the count is a count");

    const EditorIntent spawnOne = grammar.Parse("plant coconut_palm", whyNot);
    Check(spawnOne.params["count"].get<int>() == 1, "an omitted count means one");

    // The verb with TWO nouns.
    const EditorIntent replace = grammar.Parse("replace date_palm with coconut_palm", whyNot);
    Check(replace.target.filter.size() == 1 && replace.target.filter[0] == "date_palm",
        "replace selects by the first noun");
    Check(replace.target.asset == "coconut_palm", "and switches to the second");

    // Negation.
    const EditorIntent except = grammar.Parse("hide all except palm", whyNot);
    Check(except.target.exclude.size() == 1 && except.target.exclude[0] == "palm",
        "'except' fills the exclude list");

    // Spatial narrowing.
    const EditorIntent within = grammar.Parse("select palm within 50", whyNot);
    Check(within.target.where.radius > 49.0f &&
        within.target.where.anchor == EditorSpatialAnchor::Camera,
        "'within N' means N metres from the camera");
    const EditorIntent ofSelection =
        grammar.Parse("select palm within 50 of selection", whyNot);
    Check(ofSelection.target.where.anchor == EditorSpatialAnchor::Selection,
        "'of selection' moves the anchor");

    // Relative vs absolute.
    const EditorIntent by = grammar.Parse("move palm by 0 2 0", whyNot);
    Check(by.params["relative"].get<bool>(), "'by' is relative");
    const EditorIntent to = grammar.Parse("move palm to 0 2 0", whyNot);
    Check(!to.params["relative"].get<bool>(), "'to' is absolute");

    // Things it must refuse rather than guess at.
    const EditorIntent dangerous = grammar.Parse("delete all", whyNot);
    Check(dangerous.kind == EditorIntentKind::Unclear && !dangerous.question.empty(),
        "'delete all' asks which objects instead of deleting the level");
    Check(grammar.Parse("randomize palm", whyNot).kind == EditorIntentKind::Unclear,
        "'randomize' alone asks rotation or scale");
    Check(grammar.Parse("move palm", whyNot).kind == EditorIntentKind::Unclear,
        "a transform with no number asks by how much");
    Check(grammar.Parse("replace palm", whyNot).kind == EditorIntentKind::Unclear,
        "replace with no asset asks for one");
    Check(grammar.Parse("spawn 10", whyNot).kind == EditorIntentKind::Unclear,
        "spawn with no asset asks for one");
    Check(grammar.Parse("move palm by two", whyNot).kind == EditorIntentKind::Unclear,
        "a word where a number belongs is refused, not silently zero");
}

// ------------------------------------------------------------------ the resolver

// Selecting a ZONE and saying "in the selected zone" means the REGION, not the selection.
// Reported from the editor as "Nothing in the selection matches": scope `selected` means
// "among the selected objects", the selection held one zone, and a zone is not a palm.
void TestSelectedZoneMeansItsArea(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;

    // A circle at the origin, radius 20: it covers Palm_001 and Palm_002 (x = 0 and 10) and
    // not Palm_003 (x = 100) or the rock, which is inside it in XZ but is not a palm.
    EditorObject zone = editorzone::BuildObject(editorzone::Shape::Circle,
        Math::float3(0.0f, 0.0f, 0.0f), 20.0f, "TestZone");
    zone.id = EditorObjectId{ 900 };
    ctx.document.Objects().push_back(zone);
    ctx.selection.Replace(zone.id);

    EditorIntent intent;
    intent.kind = EditorIntentKind::Command;
    intent.action = "randomizeRotation";
    intent.sourceLabel = "test";
    intent.target.kind = EditorTargetKind::Objects;
    intent.target.filter.push_back("palm");
    intent.target.scope = EditorIntentScope::Selected;

    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "a selected zone resolves to what is inside it");
    Check(preview.targets.size() == 2,
        "the two palms inside the zone, not the one 100 m away and not the zone itself");

    // And the other reading survives: a selection of real objects still means those objects.
    ctx.selection.Clear();
    ctx.selection.Replace(EditorObjectId{ 3 });     // the distant date palm
    const EditorIntentPreview ordinary = BuildIntentPreview(actionCtx, intent);
    Check(ordinary.targets.size() == 1,
        "selecting objects still means those objects, zone rule not applied");

    ctx.selection.Clear();
    ctx.document.Objects().pop_back();
}

void TestSelectorReachesTheSameObjectsAsSearch(const EditorActionContext& actionCtx,
    GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    std::string whyNot;

    const EditorIntent palms = grammar.Parse("bury all coconut_palm", whyNot);
    const EditorIntentPreview palmPreview = BuildIntentPreview(actionCtx, palms);
    Check(palmPreview.executable, "coconut_palm matches");
    Check(palmPreview.targets.size() == 2, "exactly the two coconut palms, not the date palm");
    Check(palmPreview.groups.size() == 1 && palmPreview.groups[0].count == 2,
        "the preview groups them under one asset name");
    Check(palmPreview.undoable, "bury is one undo entry");

    // A needle that is a substring of several assets takes all of them -- the same thing
    // typing it into the outliner's search box does.
    const EditorIntent anyPalm = grammar.Parse("select all palm", whyNot);
    const EditorIntentPreview anyPalmPreview = BuildIntentPreview(actionCtx, anyPalm);
    Check(anyPalmPreview.targets.size() == 3, "'palm' reaches both palm assets");
    Check(anyPalmPreview.groups.size() == 2, "and says which two they were");
    Check(!anyPalmPreview.undoable, "select is not advertised as undoable");
    Check(anyPalmPreview.groups[0].count >= anyPalmPreview.groups[1].count,
        "groups are ordered by how many objects they carry");

    // Negation actually subtracts.
    const EditorIntent except = grammar.Parse("select all palm except date", whyNot);
    const EditorIntentPreview exceptPreview = BuildIntentPreview(actionCtx, except);
    Check(exceptPreview.targets.size() == 2, "'except date' drops the date palm");

    // Spatial narrowing actually narrows: the camera sits at the origin in this harness,
    // and the date palm is 100 m out.
    // `near` is a windows.h macro, hence the name.
    const EditorIntent nearby = grammar.Parse("select all palm within 50", whyNot);
    const EditorIntentPreview nearPreview = BuildIntentPreview(actionCtx, nearby);
    Check(nearPreview.targets.size() == 2, "the palm 100 m away is outside a 50 m radius");

    const EditorIntent nothing = grammar.Parse("delete all wombat", whyNot);
    const EditorIntentPreview nothingPreview = BuildIntentPreview(actionCtx, nothing);
    Check(!nothingPreview.executable && !nothingPreview.problem.empty(),
        "a filter that matched nothing refuses with a reason");

    // Scope Selected narrows to the selection and the filter both.
    ctx.selection.Clear();
    ctx.selection.Add({ 1 }, false);
    ctx.selection.Add({ 4 }, false);
    const EditorIntent inSelection =
        grammar.Parse("bury selected coconut_palm", whyNot);
    const EditorIntentPreview selectionPreview = BuildIntentPreview(actionCtx, inSelection);
    Check(selectionPreview.targets.size() == 1 && selectionPreview.targets[0].value == 1,
        "selection scope intersects the filter rather than replacing it");
    ctx.selection.Clear();
}

void TestWholeLevelIsRefusedEvenIfAnIntentAsksForIt(const EditorActionContext& actionCtx)
{
    // Neither source is allowed to produce this. The resolver still refuses it, because the
    // cost of being wrong here is the level and the cost of the check is one comparison.
    EditorIntent forged;
    forged.kind = EditorIntentKind::Command;
    forged.action = "delete";
    forged.target.scope = EditorIntentScope::All;
    forged.sourceLabel = "forged";
    Check(!BuildIntentPreview(actionCtx, forged).executable,
        "an unfiltered whole-level action is refused");

    EditorIntent unknown;
    unknown.kind = EditorIntentKind::Command;
    unknown.action = "setBaseColor";
    unknown.target.filter.push_back("coconut_palm");
    Check(!BuildIntentPreview(actionCtx, unknown).executable,
        "an action outside the registry cannot be previewed");

    // The Environment slot exists in the schema but no action fills it yet; the resolver
    // must say so rather than appear to work.
    EditorIntent environment;
    environment.kind = EditorIntentKind::Command;
    environment.action = "delete";
    environment.target.kind = EditorTargetKind::Environment;
    environment.target.setting = "fog.density";
    const EditorIntentPreview environmentPreview = BuildIntentPreview(actionCtx, environment);
    Check(!environmentPreview.executable, "an environment target is refused for now");
}

// THE PREVIEW MUST DESCRIBE WHAT ACTUALLY RUNS. All three of these shipped broken and the
// gate did not notice, for one reason worth remembering: every existing preview test builds
// its intent through the GRAMMAR source, and the grammar cannot produce the shapes that were
// wrong. These go through the model's own reader instead.
void TestPreviewDescribesWhatRuns(const EditorActionContext& actionCtx)
{
    EditorIntent intent;
    std::string error;

    // A spawn naming three kinds -- the shape the prompt teaches by example. The preview
    // resolved only `target.asset` while the builder plants from `target.assets`, so this
    // previewed as "20 x Coconut Palm" and planted seven each of three kinds.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"spawn","target":{"assets":[)"
        R"("models/coconut_palm/coconut_palm.mesh.json","models/date_palm/date_palm.mesh.json",)"
        R"("models/curly_palm/curly_palm.mesh.json"]},"params":{"count":20}})",
        intent, error), "a multi-asset spawn parses: " + error);
    const EditorIntentPreview many = BuildIntentPreview(actionCtx, intent);
    Check(many.executable, "a multi-asset spawn previews: " + many.problem);
    Check(many.resolved.target.assets.size() == 3,
        "all three assets are resolved, not just the first");
    Check(many.groups.size() == 3, "the preview names every kind it is about to plant");
    std::size_t previewed = 0;
    for (const EditorIntentPreview::Group& group : many.groups)
    {
        previewed += group.count;
    }
    Check(previewed == 20, "the previewed counts add up to the count that was asked for");
    for (const std::string& key : many.resolved.target.assets)
    {
        Check(key.find(".mesh.json") != std::string::npos,
            "the builder is handed a resolved key, never the phrase: " + key);
    }

    // A parameter the action does not declare. `params.zone` on `delete` was dropped in
    // silence, and the command then deleted every palm in the level rather than the twelve
    // in the zone -- with a preview that was honest about the number and wrong about the
    // request.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"filter":["coconut_palm"],)"
        R"("scope":"all"},"params":{"zone":"Beach"}})", intent, error),
        "a delete carrying a stray zone parses: " + error);
    const EditorIntentPreview stray = BuildIntentPreview(actionCtx, intent);
    Check(!stray.executable, "an undeclared parameter is refused, not dropped");
    Check(stray.problem.find("zone") != std::string::npos,
        "the refusal names the offending parameter: " + stray.problem);
}

// THE REPORT MUST SAY WHICH FAILURE IT WAS. Each of these used to come back as a sentence
// that was true of a different situation, which is the worst kind of wrong: it sends the
// reader off to fix something that was never broken.
void TestRefusalsNameTheRealReason(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;

    // A zone nobody drew. PassesSpatialFilter correctly excludes everything -- a typo must
    // not widen the command to the whole level -- but the report was "No object in the
    // level matches", indistinguishable from there genuinely being none there.
    EditorIntent intent;
    std::string error;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"filter":["coconut_palm"],)"
        R"("scope":"all","where":{"zone":"Nowhere"}}})", intent, error),
        "a delete naming an absent zone parses: " + error);
    const EditorIntentPreview absent = BuildIntentPreview(actionCtx, intent);
    Check(!absent.executable, "an absent zone cannot be acted in");
    Check(absent.problem.find("zone") != std::string::npos,
        "the refusal says the ZONE is the problem, not that nothing matched: " + absent.problem);

    // Two zones whose names share a prefix. The exactly-correct word was ambiguous by
    // substring, so the lookup refused and the user read "nothing matches".
    EditorObject beach = editorzone::BuildObject(editorzone::Shape::Circle,
        Math::float3(0.0f, 0.0f, 0.0f), 40.0f, "Beach");
    // NOT AllocateId(). MakePalmDocument pushes ids 1-4 straight into Objects() without
    // going through the allocator, so nextId_ is still 1 and AllocateId hands back an id a
    // palm is already using -- after which the cleanup below removed the palm instead of
    // the zone, and three tests later something unrelated failed.
    std::uint64_t highest = 0;
    for (const EditorObject& object : ctx.document.Objects())
    {
        highest = std::max(highest, object.id.value);
    }
    beach.id = EditorObjectId{ highest + 1 };
    EditorObject beachNorth = editorzone::BuildObject(editorzone::Shape::Circle,
        Math::float3(200.0f, 0.0f, 0.0f), 40.0f, "Beach North");
    beachNorth.id = EditorObjectId{ highest + 2 };
    ctx.document.Add(beach);
    ctx.document.Add(beachNorth);
    // Taken out again at the end of this function. The document is shared with every test
    // after this one, and leaving two zones in it changed what "hide the palms" reached --
    // which is how this test first announced itself, as a failure three tests later.
    struct ZoneCleanup
    {
        EditorSceneDocument& document;
        EditorObjectId a;
        EditorObjectId b;
        ~ZoneCleanup() { document.Remove(a); document.Remove(b); }
    } cleanup{ ctx.document, beach.id, beachNorth.id };
    editorzone::Zone found;
    std::string whyNot;
    Check(editorzone::Find(ctx.document, "Beach", found, whyNot),
        "an exact zone name wins over a longer one that contains it: " + whyNot);
    Check(found.name == "Beach", "and it is the exactly-named zone: " + found.name);

    // A zone is a PLACE. Acting on everything inside one must not consume the region.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"scope":"all",)"
        R"("where":{"zone":"Beach"}}})", intent, error),
        "an unfiltered delete inside a zone parses: " + error);
    const EditorIntentPreview inside = BuildIntentPreview(actionCtx, intent);
    for (const EditorObjectId id : inside.targets)
    {
        const EditorObject* object = ctx.document.Find(id);
        Check(!object || object->type != editorzone::kTypeName,
            "the zone itself is not one of the things inside it");
    }

    // And naming it explicitly still reaches it -- the rule is about unfiltered phrases.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"filter":["Beach"],"scope":"all"}})",
        intent, error), "a delete naming the zone parses: " + error);
    const EditorIntentPreview named = BuildIntentPreview(actionCtx, intent);
    Check(!named.targets.empty(), "a zone named in the filter is still a target");
}

// The filter vocabulary is presented to the model as "what is ALREADY in the level -- use
// the exact strings below". A word in it that can never match anything is a trap the prompt
// itself sets.
// THE MODEL MUST SEE WHAT IT JUST MADE. The vocabulary used to be built once, when the level
// loaded, and kept until a different level opened -- so the model's picture of the world was
// a photograph. On 2026-09-20 it traced a zone at 22:00:43, and at 22:01:43 its own prompt
// still said "ZONES: this level has NONE"; asked to work "in the zone", it therefore invented
// the name `test`, was refused, and spent a second turn and twelve hundred characters of
// reasoning on a fact the editor had and withheld.
//
// EnsureWorld is public for exactly this: it touches no server, so the whole rule can be
// checked here rather than by opening the editor and typing.
void TestTheModelSeesAZoneItJustMade(const EditorSceneDocument& document,
    const AssetRegistry& assets)
{
    EditorSceneDocument working = document;
    LlmIntentSettings settings;
    settings.modelPath = "models/Qwen3.8-27B-UD-IQ4_XS.gguf";
    LlmIntentSource source(settings);

    // Bound to `working` by reference, so the second EnsureWorld below sees the edit -- the
    // same way the editor hands the live document to every request.
    const EditorIntentWorld world{ working, assets };
    source.EnsureWorld(world);
    const std::string before = source.SystemPrompt();
    Check(before.find("Traced Shore") == std::string::npos,
        "the zone is not in the prompt before it exists");

    std::uint64_t highest = 0;
    for (const EditorObject& object : working.Objects())
    {
        highest = std::max(highest, object.id.value);
    }
    EditorObject zone = editorzone::BuildObject(editorzone::Shape::Circle,
        Math::float3(0.0f, 0.0f, 0.0f), 20.0f, "Traced Shore");
    zone.id = EditorObjectId{ highest + 1 };
    working.Add(zone);
    // Add does not dirty the document on its own; the command stack does it for every real
    // edit, and the content version it advances is what EnsureWorld watches.
    working.SetDirty(true);

    source.EnsureWorld(world);
    const std::string after = source.SystemPrompt();
    Check(after != before, "the prompt is rebuilt after the document changes");
    Check(after.find("Traced Shore") != std::string::npos,
        "and it names the zone the model just made");
    Check(after.find("this level has NONE") == std::string::npos,
        "and it no longer claims the level has no zones");

    // The other half of the bargain: an UNCHANGED document must not rebuild, or every phrase
    // would hand the server a fresh prefix and throw away a cache worth twelve thousand
    // tokens of prefill.
    source.EnsureWorld(world);
    Check(source.SystemPrompt() == after, "an unchanged document rebuilds nothing");
}

void TestVocabularyOffersNothingUnreachable(const EditorSceneDocument& document,
    const AssetRegistry& assets)
{
    // WITH AN ENVIRONMENT ENTITY IN IT, which the first version of this test did not have --
    // so it passed against the very bug it was written for. MakePalmDocument has no
    // Environment() entries, the loop that used to feed their types into the filter
    // vocabulary had nothing to feed, and the check proved only that the meshes were fine.
    EditorSceneDocument withEnvironment = document;
    EditorObject sun;
    sun.id = EditorObjectId{ 9001 };
    sun.name = "Time of Day";
    sun.type = "timeOfDay";
    sun.properties = nlohmann::json::object();
    withEnvironment.Environment().push_back(sun);

    const intentschema::Vocabulary vocabulary =
        intentschema::BuildVocabulary(withEnvironment, assets);
    for (const std::string& needle : vocabulary.needles)
    {
        bool reachable = false;
        // Objects() only, which is the point: a filter is resolved against those and nothing
        // else, so a word that matches only an Environment() entry is a word that can never
        // select anything.
        for (const EditorObject& object : withEnvironment.Objects())
        {
            if (editormatch::MatchesSearch(object, needle))
            {
                reachable = true;
                break;
            }
        }
        Check(reachable, "every filter word the prompt offers can match something: '" +
            needle + "'");
    }
}

// A GROUP IS ONLY USEFUL IF ITS NAME IS A FILTER. Grouping that produced a label nothing
// could then select would be a tidy-looking dead end: the point of "сгруппируй эти в
// Северную рощу" is the sentence after it, "а теперь спрячь её".
void TestGroupsAreFilterable(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack commandStack;
    EditorIntent intent;
    std::string error;

    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"group","target":{"filter":["coconut_palm"],)"
        R"("scope":"all"},"params":{"name":"North Grove"}})", intent, error),
        "a group command parses: " + error);
    const EditorIntentPreview grouped = BuildIntentPreview(actionCtx, intent);
    Check(grouped.executable, "grouping the palms previews: " + grouped.problem);
    const std::size_t historyBefore = commandStack.HistorySize();
    std::string status;
    Check(ExecuteIntent(actionCtx, commandStack, grouped, status), "grouping runs: " + status);
    Check(commandStack.HistorySize() == historyBefore + 1,
        "grouping several objects is ONE undo entry");

    // The name must now reach them the same way an asset name does -- through the
    // outliner's own predicate, which is what the command bar resolves through.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"setEnabled","target":{"filter":["North Grove"],)"
        R"("scope":"all"},"params":{"enabled":false}})", intent, error),
        "a command filtering on the group name parses: " + error);
    const EditorIntentPreview byName = BuildIntentPreview(actionCtx, intent);
    Check(byName.executable, "the group's name selects its members: " + byName.problem);
    Check(byName.targets.size() == grouped.targets.size(),
        "and reaches exactly the objects that were grouped");

    // Undo puts the property back, which is what makes this safe to try.
    commandStack.Undo(ctx);
    const EditorIntentPreview afterUndo = BuildIntentPreview(actionCtx, intent);
    Check(!afterUndo.executable, "undo removes the group, so the name stops matching");
}

// Two ways a narrowing could quietly stop narrowing, and one way a verdict could describe
// a different verb than the one that would run.
void TestNarrowingsCannotEvaporate(const EditorActionContext& actionCtx)
{
    EditorIntent intent;
    std::string error;

    // A negative radius passed Any() on the strength of its anchor and was then dropped by
    // the distance test, so "delete the palms within -50 m" reached every palm in the level.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"filter":["coconut_palm"],)"
        R"("scope":"all","where":{"anchor":"camera","radius":-50}}})", intent, error),
        "a negative radius parses: " + error);
    const EditorIntentPreview negative = BuildIntentPreview(actionCtx, intent);
    Check(!negative.executable, "a negative radius is refused, not silently dropped");

    // A stray `asset` on an Objects verb used to enter asset resolution, so the preview read
    // "delete 3 objects -> models/coconut_palm/coconut_palm.mesh.json" -- which reads as a replace.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"delete","target":{"filter":["coconut_palm"],)"
        R"("asset":"models/coconut_palm/coconut_palm.mesh.json","scope":"all"}})", intent, error),
        "a delete carrying a stray asset parses: " + error);
    const EditorIntentPreview stray = BuildIntentPreview(actionCtx, intent);
    Check(stray.executable, "the stray asset does not break the delete: " + stray.problem);
    Check(stray.summary.find("->") == std::string::npos,
        "and the verdict does not describe it as becoming something: " + stray.summary);

    // `replace` must still resolve its destination -- it is the verb the flag exists for.
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"replace","target":{"filter":["coconut_palm"],)"
        R"("asset":"date_palm","scope":"all"}})", intent, error),
        "a replace parses: " + error);
    const EditorIntentPreview replace = BuildIntentPreview(actionCtx, intent);
    Check(replace.executable, "replace still resolves its destination: " + replace.problem);
    Check(replace.summary.find("->") != std::string::npos,
        "and says what they become: " + replace.summary);
}

void TestAssetResolution(const EditorActionContext& actionCtx, GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    std::string whyNot;

    const EditorIntent spawn = grammar.Parse("spawn 10 coconut_palm", whyNot);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, spawn);
    Check(preview.executable, "the preview resolved coconut_palm: " + preview.problem);
    Check(preview.targets.empty(), "spawn touches no existing object");
    Check(preview.groups.size() == 1 && preview.groups[0].count == 10,
        "the preview says how many are about to appear");
    // The resolved intent carries the registry key, never the word the user typed.
    Check(preview.resolved.target.asset.find("coconut_palm") != std::string::npos &&
        preview.resolved.target.asset != "coconut_palm",
        "the phrase was resolved to a concrete asset key: " + preview.resolved.target.asset);

    const EditorIntent bogus = grammar.Parse("spawn 3 wombat_of_doom", whyNot);
    const EditorIntentPreview bogusPreview = BuildIntentPreview(actionCtx, bogus);
    Check(!bogusPreview.executable, "an asset that does not exist cannot be spawned");

    // A count outside the declared range is clamped, not obeyed.
    const EditorIntent many = grammar.Parse("spawn 10000 coconut_palm", whyNot);
    const EditorIntentPreview manyPreview = BuildIntentPreview(actionCtx, many);
    Check(manyPreview.executable && manyPreview.groups[0].count <= 200,
        "an absurd count is clamped");
}

// ------------------------------------------------------------------- execution

// CLAUDE CODE'S DOOR. The MCP server is a protocol wrapped round the SAME resolver the command
// bar uses, and this drives that protocol end to end with no socket: initialize, the tool list,
// a preview, a real edit, its undo, and the three ways a caller gets it wrong. If the wrapper
// ever grows its own road to the document, this is where it shows.
class DirectMcpHost final : public editormcp::ToolHost
{
public:
    DirectMcpHost(const EditorActionContext& actionCtx, EditorCommandStack& stack)
        : actionCtx_(actionCtx), stack_(stack) {}
    editormcp::ToolResult Call(const std::string& name, const nlohmann::json& arguments) override
    {
        editormcp::CallRecord record;
        return editormcp::RunDocumentTool(actionCtx_, stack_, name, arguments, record);
    }
private:
    const EditorActionContext& actionCtx_;
    EditorCommandStack& stack_;
};

// The physics actions through the same road as every edit: the document's keys, one undo entry, and a body's pose stays out of the
// level until keepSimulation (docs/physics_plan.md PH3). The gates themselves run in a world of their own.
void TestPhysicsRoad(const EditorActionContext& actionCtx)
{
    using nlohmann::json;
    EditorContext& ctx = actionCtx.editor;
    Check(physics::RunGates("", SceneGates()) == 0, "the physics gates pass, the boats' and the player's too (session log: physics gate:)");
    // R14.3a: by name too -- a RunGates that dropped the gates handed to it would pass the line above with the boat's gate unrun.
    Check(physics::RunGates("vessel", SceneGates()) == 0, "the boat's gate runs, handed in by its layer (physics gate: vessel)");

    EditorCommandStack stack;
    DirectMcpHost host(actionCtx, stack);
    const auto call = [&](int id, const std::string& name, json arguments)
    {
        return editormcp::HandleMessage({ { "jsonrpc", "2.0" }, { "id", id }, { "method", "tools/call" },
            { "params", { { "name", name }, { "arguments", std::move(arguments) } } } }, host);
    };
    const auto text = [](const std::optional<json>& reply)
    {
        return (*reply)["result"]["content"][0]["text"].get<std::string>();
    };
    const json target = { { "filter", json::array({ "models/coconut_palm/coconut_palm.mesh.json" }) }, { "scope", "all" } };
    const json makeDynamic = { { "action", "setPhysics" }, { "target", target }, { "params", { { "motion", "dynamic" }, { "mass", 5.0 } } } };

    const std::optional<json> ran = call(1, "run_action", { { "command", makeDynamic } });
    Check(!(*ran)["result"]["isError"].get<bool>(), "setPhysics runs: " + text(ran));
    Check(stack.HistorySize() == 1, "as ONE undo entry");
    bool sawDynamic = false;
    for (const EditorObject& object : ctx.document.Objects())
    {
        if (!editormatch::MatchesSearch(object, "coconut_palm")) { continue; }
        const auto motion = object.properties.find("physics");
        sawDynamic = sawDynamic || (motion != object.properties.end() && *motion == "dynamic" && object.properties.value("mass", 0.0f) == 5.0f);
    }
    Check(sawDynamic, "and the document says dynamic, 5 kg");

    const json bad = { { "action", "setPhysics" }, { "target", target }, { "params", { { "motion", "floppy" } } } };
    const std::optional<json> refused = call(2, "run_action", { { "command", bad } });
    Check((*refused)["result"]["isError"].get<bool>(), "a motion that does not exist is refused: " + text(refused));

    const json keep = { { "action", "keepSimulation" }, { "target", { { "scope", "all" } } } };
    const std::optional<json> kept = call(3, "run_action", { { "command", keep } });
    Check(text(kept).find("Nothing to keep") != std::string::npos, "with nothing simulated, Keep says so: " + text(kept));

    const std::optional<json> undone = call(4, "undo", json::object());
    Check(text(undone).rfind("Undid", 0) == 0, "undo names what it undid: " + text(undone));
    for (const EditorObject& object : ctx.document.Objects())
    {
        if (editormatch::MatchesSearch(object, "coconut_palm"))
        {
            Check(object.properties.find("physics") == object.properties.end() && object.properties.find("mass") == object.properties.end(),
                "and the keys are gone: Static, the default, is not written");
        }
    }

    const std::optional<json> ray = call(5, "physics_raycast", { { "origin", { 0.0, 100.0, 0.0 } }, { "direction", { 0.0, -1.0, 0.0 } } });
    Check(!(*ray)["result"]["isError"].get<bool>(), "physics_raycast answers: " + text(ray));

    // pick (architecture plan R11): the viewport's click-to-select. Out-of-range coordinates are refused by the tool; here,
    // with no device, the renderer refuses the request itself, and the tool says so instead of claiming a pick.
    const std::optional<json> badPick = call(8, "pick", { { "u", 1.5 }, { "v", 0.5 } });
    Check((*badPick)["result"]["isError"].get<bool>() && text(badPick).find("0..1") != std::string::npos,
          "pick refuses a point off the display: " + text(badPick));
    const std::optional<json> noFrame = call(9, "pick", { { "u", 0.5 }, { "v", 0.5 } });
    Check((*noFrame)["result"]["isError"].get<bool>() && text(noFrame).find("refused") != std::string::npos,
          "pick without a frame says it was refused: " + text(noFrame));

    // The level's Player Start: one per level, one undo entry each, out of the document again by undo (docs/play_mode_plan.md).
    {
        const auto placeStart = [](double x)
        {
            return json{ { "action", "placePlayerStart" }, { "params", { { "at", { x, 2.0, 3.0 } }, { "yawDeg", 90.0 } } } };
        };
        const std::optional<json> placedStart = call(20, "run_action", { { "command", placeStart(1.0) } });
        Check(!(*placedStart)["result"]["isError"].get<bool>(), "placePlayerStart runs: " + text(placedStart));
        const std::size_t historyAfterFirst = stack.HistorySize(); // read here: a push first drops what the undo above left to redo
        const EditorObject* start = editorplayerstart::Find(ctx.document);
        Check(start && start->transform.position.x == 1.0f && start->transform.rotationDeg.y == 90.0f, "and the document has it where it was told");
        const std::optional<json> movedStart = call(21, "run_action", { { "command", placeStart(4.0) } });
        Check(!(*movedStart)["result"]["isError"].get<bool>() && stack.HistorySize() == historyAfterFirst + 1, "a second call runs too, one more entry: " + text(movedStart));
        std::size_t starts = 0;
        for (const EditorObject& object : ctx.document.Objects()) { starts += object.type == game::kPlayerStartType ? 1u : 0u; }
        Check(starts == 1 && editorplayerstart::Find(ctx.document)->transform.position.x == 4.0f, "and moves the one there is");
        game::PlayerStart read;
        ctx.document.Find(editorplayerstart::Find(ctx.document)->id)->properties["jumpSpeed"] = 7.0f;
        editorplayerstart::FromObject(*editorplayerstart::Find(ctx.document), read);
        physics::PlayerSettings tuned;
        game::ApplyPlayerKeys(read, tuned);
        Check(tuned.jumpSpeed == 7.0f && tuned.walkSpeed == physics::PlayerSettings{}.walkSpeed, "a level's key reaches the player, and only that key");
        ctx.document.Find(editorplayerstart::Find(ctx.document)->id)->properties.erase("jumpSpeed");
        call(22, "undo", json::object());
        call(23, "undo", json::object());
        Check(editorplayerstart::Find(ctx.document) == nullptr, "two undos and it is gone");
    }

    // A job (gameplay plan J3): placeJob puts one, setJob changes a key, one undo entry each, gone again by undo.
    {
        const json place = { { "action", "placeJob" }, { "params", { { "kind", "race" }, { "at", { 5.0, 0.0, 7.0 } }, { "name", "Mcp race" }, { "reward", 150 } } } };
        const std::optional<json> placedJob = call(901, "run_action", { { "command", place } });
        Check(!(*placedJob)["result"]["isError"].get<bool>() && text(placedJob).find("Mcp race") != std::string::npos, "placeJob runs: " + text(placedJob));
        const std::size_t appliedAfterPlace = stack.AppliedCount(); // the applied entries: HistorySize counts the redo tail too
        const EditorObject* job = editorjob::FindByName(ctx.document, "Mcp race");
        Check(job && job->transform.position.x == 5.0f && job->properties["reward"] == 150 && job->properties["kind"] == "race",
              "and the document has the job where it was told, its keys");
        const json rivals = json::array({ { { "kind", "police_boat" }, { "level", "hard" } } });
        const json change = { { "action", "setJob" }, { "target", { { "filter", { "Mcp race" } } } }, { "params", { { "key", "rivals" }, { "value", rivals } } } };
        const std::optional<json> changedJob = call(902, "run_action", { { "command", change } });
        Check(!(*changedJob)["result"]["isError"].get<bool>() && stack.AppliedCount() == appliedAfterPlace + 1, "setJob runs, one more entry: " + text(changedJob));
        job = editorjob::FindByName(ctx.document, "Mcp race");
        Check(job && job->properties["rivals"] == rivals, "and its rivals are what the file will hold");
        call(903, "undo", json::object());
        call(904, "undo", json::object());
        Check(editorjob::FindByName(ctx.document, "Mcp race") == nullptr, "two undos and it is gone");
    }

    // play and stop, and what a session forbids.
    {
        const std::optional<json> noHost = call(24, "play", json::object());
        Check((*noHost)["result"]["isError"].get<bool>(), "without an app play says so: " + text(noHost));

        struct FakePlayHost final : editormcp::PlayHost
        {
            bool playing = false;
            bool fromCamera = false;
            bool Playing() const override { return playing; }
            void Request(bool play, bool camera) override { playing = play; fromCamera = camera; }
        } playHost;
        editormcp::SetPlayHost(&playHost);
        const std::optional<json> played = call(25, "play", { { "fromCamera", true } });
        Check(!(*played)["result"]["isError"].get<bool>() && playHost.playing && playHost.fromCamera, "play asks the host: " + text(played));
        for (const char* tool : { "undo", "save_level", "import_asset" })
        {
            const std::optional<json> refused2 = call(26, tool, json::object());
            Check((*refused2)["result"]["isError"].get<bool>() && text(refused2).find("playing") != std::string::npos, std::string(tool) + " is refused while it plays: " + text(refused2));
        }
        const std::optional<json> edit = call(27, "run_action", { { "command", makeDynamic } });
        Check((*edit)["result"]["isError"].get<bool>() && text(edit).find("playing") != std::string::npos, "an edit is refused while it plays: " + text(edit));
        const std::optional<json> keepInPlay = call(28, "run_action", { { "command", keep } });
        Check(text(keepInPlay).find("playing") == std::string::npos, "keepSimulation is not: " + text(keepInPlay));
        const std::optional<json> reading = call(29, "get_camera", json::object());
        Check(!(*reading)["result"]["isError"].get<bool>(), "and neither is a look");
        const std::optional<json> stopped = call(30, "stop", json::object());
        Check(!(*stopped)["result"]["isError"].get<bool>() && !playHost.playing, "stop asks the host: " + text(stopped));
        // race_bots: a level without a course (the palms') is refused, and no session starts.
        const std::optional<json> raced = call(31, "race_bots", { { "track", "classic" } });
        Check((*raced)["result"]["isError"].get<bool>() && !playHost.playing && !game::RaceGridRef().pending, "race_bots without a course is refused: " + text(raced));
        editormcp::SetPlayHost(nullptr);
    }

    // place carries a hand-made shape per item, as it does the motion: the live road of Mesh Editor > Collision's Custom shapes.
    const json shape = { { "shape", "custom" }, { "shapes", json::array({ { { "type", "sphere" }, { "center", { 0.0, 1.0, 0.0 } }, { "radius", 0.5 } } }) } };
    const auto placeWith = [&](const json& collision)
    {
        json item = { { "asset", "models/coconut_palm/coconut_palm.mesh.json" }, { "position", { 1.0, 2.0, 3.0 } }, { "physics", "dynamic" }, { "collision", collision } };
        return json{ { "action", "place" }, { "params", { { "items", json::array({ std::move(item) }) } } } };
    };
    const std::optional<json> placed = call(6, "preview_action", { { "command", placeWith(shape) } });
    Check(!(*placed)["result"]["isError"].get<bool>() && text(placed).rfind("Would run", 0) == 0, "place takes a collision block: " + text(placed));
    const std::optional<json> wrong = call(7, "preview_action", { { "command", placeWith(json(3)) } });
    Check((*wrong)["result"]["isError"].get<bool>(), "a collision that is not a block is refused: " + text(wrong));
}

void TestMcpDrivesTheSameRoad(const EditorActionContext& actionCtx)
{
    using nlohmann::json;
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    DirectMcpHost host(actionCtx, stack);
    const auto call = [&](int id, const std::string& method, json params)
    {
        return editormcp::HandleMessage({ { "jsonrpc", "2.0" }, { "id", id },
            { "method", method }, { "params", std::move(params) } }, host);
    };
    const auto text = [](const std::optional<json>& reply)
    {
        return (*reply)["result"]["content"][0]["text"].get<std::string>();
    };

    const std::optional<json> init =
        call(1, "initialize", { { "protocolVersion", "2025-06-18" } });
    Check(init && (*init)["result"]["protocolVersion"] == "2025-06-18",
        "initialize answers in the client's protocol version");
    Check(!editormcp::HandleMessage({ { "jsonrpc", "2.0" },
        { "method", "notifications/initialized" } }, host),
        "a notification gets no reply at all");

    // The transport's gate, without a socket: who is served at all. A client with no Origin (Claude Code, a script) is;
    // a page is not, whatever Origin it carries -- it cannot declare a JSON body without a preflight this server refuses.
    {
        using Head = editormcp::HttpRequestHead;
        const std::string jsonType = "application/json";
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "", "127.0.0.1:8128", jsonType }) == 0,
            "a local client with no Origin and a JSON body is served");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp/", "", "localhost:8128", "Application/JSON; charset=utf-8" }) == 0,
            "the content type is matched whatever its case and parameters");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "https://evil.example", "127.0.0.1:8128", jsonType }) == 403,
            "a foreign Origin is refused");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "", "evil.example:8128", jsonType }) == 403,
            "a foreign Host (DNS rebinding) is refused");
        Check(editormcp::HttpRefusal(Head{ "POST", "/other", "", "127.0.0.1:8128", jsonType }) == 404,
            "another path is not found");
        Check(editormcp::HttpRefusal(Head{ "OPTIONS", "/mcp", "null", "127.0.0.1:8128", "" }) == 405,
            "a preflight gets 405: the browser never sends the POST it asked about");
        // The hole this gate closed (2026-11-18): a sandboxed iframe's page, Origin null, a simple text/plain POST.
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "null", "127.0.0.1:8128", "text/plain" }) == 415,
            "a page's simple POST (Origin null, text/plain) is refused");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "http://localhost:3000", "127.0.0.1:8128", "text/plain;charset=UTF-8" }) == 415,
            "a page of a local web server is refused the same way");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "", "127.0.0.1:8128", "" }) == 415,
            "a body with no declared type is refused");
        Check(editormcp::HttpRefusal(Head{ "POST", "/mcp", "", "127.0.0.1:8128", "application/jsonp" }) == 415,
            "a type that only starts like JSON is refused");
    }

    const std::optional<json> list = call(2, "tools/list", json::object());
    bool hasRun = false;
    std::vector<std::string> saveTools;
    std::string saveDescription;
    for (const json& tool : (*list)["result"]["tools"])
    {
        const std::string name = tool.value("name", "");
        hasRun = hasRun || name == "run_action";
        if (name.find("save") != std::string::npos)
        {
            saveTools.push_back(name);
            saveDescription = tool.value("description", "");
        }
    }
    Check(hasRun, "the tool list offers run_action");
    // The level was saved by the person only until the owner said «сам все сохраняй что надо»
    // (2026-10-23). Still exactly ONE way to write it, and that one says when it may be used.
    Check(saveTools == std::vector<std::string>{ "save_level" } &&
          saveDescription.find("ONLY when the person asked") != std::string::npos,
          "one tool saves -- save_level -- and it says it is only for when the person asked");

    const json hidePalms = { { "action", "setEnabled" },
        { "target", { { "filter", json::array({ "models/coconut_palm/coconut_palm.mesh.json" }) },
                      { "scope", "all" } } },
        { "params", { { "enabled", false } } } };

    const std::optional<json> preview =
        call(3, "tools/call", { { "name", "preview_action" }, { "arguments", { { "command", hidePalms } } } });
    Check(text(preview).rfind("Would run", 0) == 0, "a preview says what it would do: " + text(preview));
    Check(stack.HistorySize() == 0, "and does not do it");

    const std::optional<json> ran =
        call(4, "tools/call", { { "name", "run_action" }, { "arguments", { { "command", hidePalms } } } });
    Check(!(*ran)["result"]["isError"].get<bool>(), "the edit runs: " + text(ran));
    Check(stack.HistorySize() == 1, "as ONE undo entry, like a phrase typed into the bar");
    for (const EditorObject& object : ctx.document.Objects())
    {
        if (editormatch::MatchesSearch(object, "coconut_palm"))
        {
            Check(!object.enabled, "and it reached the document");
        }
    }

    const std::optional<json> undone = call(5, "tools/call", { { "name", "undo" } });
    Check(text(undone).rfind("Undid", 0) == 0, "undo names what it undid: " + text(undone));
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.enabled, "and the document is back as it was");
    }

    const std::optional<json> refused = call(6, "tools/call", { { "name", "run_action" },
        { "arguments", { { "command", { { "action", "noSuchAction" } } } } } });
    Check((*refused)["result"]["isError"].get<bool>(), "an unknown action is refused, with a reason");
    // The import tools are listed, and with no Import window registered (this harness has none)
    // they refuse with a reason instead of reaching for a panel that is not there.
    bool listsImport = false;
    bool takesSurfaces = false;
    for (const json& tool : (*list)["result"]["tools"])
    {
        if (tool.value("name", "") != "import_asset") { continue; }
        listsImport = true;
        takesSurfaces = tool["inputSchema"]["properties"].contains("surfaces");
    }
    Check(listsImport, "the tool list offers import_asset");
    Check(takesSurfaces, "and import_asset takes the per-material leaf/surface choice");
    const std::optional<json> noImporter = call(9, "tools/call", { { "name", "list_staging" } });
    Check((*noImporter)["result"]["isError"].get<bool>(),
        "list_staging without an Import window is refused: " + text(noImporter));
    // save_level is listed, and with no level host (this harness has none) refuses rather than
    // reaching for a file nobody opened.
    bool listsSave = false;
    for (const json& tool : (*list)["result"]["tools"]) { listsSave = listsSave || tool.value("name", "") == "save_level"; }
    Check(listsSave, "the tool list offers save_level");
    const std::optional<json> noLevel = call(10, "tools/call", { { "name", "save_level" } });
    Check((*noLevel)["result"]["isError"].get<bool>(), "save_level without a level host is refused: " + text(noLevel));
    // open_level (game thread plan G9: a level switch under MCP): listed, needs a path, and with no level host is
    // refused the same way.
    bool listsOpen = false;
    bool openNeedsPath = false;
    for (const json& tool : (*list)["result"]["tools"])
    {
        if (tool.value("name", "") != "open_level") { continue; }
        listsOpen = true;
        openNeedsPath = tool["inputSchema"].contains("required") &&
                        tool["inputSchema"]["required"] == json::array({ "path" });
    }
    Check(listsOpen, "the tool list offers open_level");
    Check(openNeedsPath, "and open_level requires a path");
    const std::optional<json> noOpen = call(1300, "tools/call", { { "name", "open_level" },
        { "arguments", { { "path", "data/levels/demo.json" } } } });
    Check((*noOpen)["result"]["isError"].get<bool>(), "open_level without a level host is refused: " + text(noOpen));

    // build_dist (docs/distribution_build_plan.md §8.4): listed; what it refuses is refused BEFORE the host (no process
    // is ever started here); a good request reaches the host as given; refused while the level plays; status and cancel
    // are the host's answers.
    {
        bool listsBuild = false, listsStatus = false, listsCancel = false;
        for (const json& tool : (*list)["result"]["tools"])
        {
            listsBuild = listsBuild || tool.value("name", "") == "build_dist";
            listsStatus = listsStatus || tool.value("name", "") == "build_dist_status";
            listsCancel = listsCancel || tool.value("name", "") == "build_dist_cancel";
        }
        Check(listsBuild && listsStatus && listsCancel, "the tool list offers build_dist, build_dist_status, build_dist_cancel");
        const json good = { { "profile", "test" }, { "mode", "check" }, { "levels", json::array({ "data/levels/wind_test.json" }) },
                            { "bootLevel", "data/levels/wind_test.json" } };
        const std::optional<json> noHost = call(1200, "tools/call", { { "name", "build_dist" }, { "arguments", good } });
        Check((*noHost)["result"]["isError"].get<bool>() && text(noHost).find("no Build Distribution window") != std::string::npos,
              "build_dist without the editor's window is refused: " + text(noHost));
        struct FakeDistHost final : editormcp::DistHost
        {
            int starts = 0;
            dist::BuildRequest last;
            bool Start(const dist::BuildRequest& request, std::string& outText) override
            {
                ++starts;
                last = request;
                outText = "{\"id\":7,\"started\":true}";
                return true;
            }
            std::string Status(int id) override { return "{\"id\":" + std::to_string(id) + ",\"running\":false}"; }
            bool Cancel(std::string& outText) override { outText = "cancelled build #7"; return true; }
        } distHost;
        editormcp::SetDistHost(&distHost);
        const auto refused = [&](int id, json arguments, const char* expect, const std::string& what)
        {
            const std::optional<json> reply = call(id, "tools/call", { { "name", "build_dist" }, { "arguments", std::move(arguments) } });
            Check((*reply)["result"]["isError"].get<bool>() && text(reply).find(expect) != std::string::npos && distHost.starts == 0,
                  what + ", before the host: " + text(reply));
        };
        json badBoot = good;
        badBoot["bootLevel"] = "data/levels/demo.json";
        refused(1201, badBoot, "is not one of the shipped levels", "a bootLevel outside the levels is refused");
        json missing = good;
        missing["levels"] = json::array({ "data/levels/no_such_level.json" });
        refused(1202, missing, "no level", "a level that is not a file is refused");
        json badMode = good;
        badMode["mode"] = "deploy";
        refused(1203, badMode, "mode", "a mode that is not one is refused");
        json badProfile = good;
        badProfile["profile"] = "no_such_profile";
        refused(1204, badProfile, "no profile", "a profile that is not in tools/dist is refused");
        json badFlavour = good;
        badFlavour["flavour"] = "debug";
        refused(1210, badFlavour, "flavour", "a flavour that is not shipping or development is refused");
        const std::optional<json> started = call(1205, "tools/call", { { "name", "build_dist" }, { "arguments", good } });
        Check(!(*started)["result"]["isError"].get<bool>() && distHost.starts == 1 && distHost.last.mode == "check" &&
              distHost.last.profile == "test" && distHost.last.levels == std::vector<std::string>{ "data/levels/wind_test.json" } &&
              distHost.last.bootLevel == "data/levels/wind_test.json" && !distHost.last.noEncrypt &&
              distHost.last.flavour.empty(),
              "a good build_dist reaches the host as given (no flavour = the profile's): " + text(started));
        json unencrypted = good;
        unencrypted["encrypt"] = false;
        call(1206, "tools/call", { { "name", "build_dist" }, { "arguments", unencrypted } });
        Check(distHost.starts == 2 && distHost.last.noEncrypt, "encrypt:false asks for an unencrypted build");
        Check(!distHost.last.overrideLicences &&
                  dist::BuildCommandLine(L"python", distHost.last).find(L"--override-licences") == std::wstring::npos,
              "no overrideLicences = the profile's licence rule");
        json overridden = good;
        overridden["overrideLicences"] = true;
        call(1212, "tools/call", { { "name", "build_dist" }, { "arguments", overridden } });
        Check(distHost.starts == 3 && distHost.last.overrideLicences &&
                  dist::BuildCommandLine(L"python", distHost.last).find(L" --override-licences") != std::wstring::npos,
              "overrideLicences:true reaches build_dist.py as --override-licences");
        json development = good;
        development["flavour"] = "development";
        call(1211, "tools/call", { { "name", "build_dist" }, { "arguments", development } });
        Check(distHost.starts == 4 && distHost.last.flavour == "development", "flavour:development asks for the Development exe");
        Check(dist::BuildCommandLine(L"python", distHost.last).find(L" --flavour=development") != std::wstring::npos,
              "the Development request reaches build_dist.py as --flavour=development");
        {
            // The Build Distribution window's click on a check message: the cook's exact words for a level's object
            // (tools/dist/check_gate.py proves the cook writes them) give the level and the object; others give nothing.
            std::string level, object;
            Check(BuildDistributionPanel::ObjectOfMessage(
                      "missing file models/x/x.mesh.json (named by data/levels/wind_test.json, object 'palm 001')", level, object) &&
                      level == "data/levels/wind_test.json" && object == "palm 001",
                  "a check message naming a level's object gives its level and name: " + level + " / " + object);
            Check(!BuildDistributionPanel::ObjectOfMessage("missing file data/x.json (named by profile include)", level, object),
                  "a check message without an object is no button");
        }
        struct PlayingHost final : editormcp::PlayHost
        {
            bool Playing() const override { return true; }
            void Request(bool, bool) override {}
        } playing;
        editormcp::SetPlayHost(&playing);
        const std::optional<json> inPlay = call(1207, "tools/call", { { "name", "build_dist" }, { "arguments", good } });
        Check((*inPlay)["result"]["isError"].get<bool>() && text(inPlay).find("playing") != std::string::npos && distHost.starts == 4,
              "build_dist is refused while the level plays: " + text(inPlay));
        editormcp::SetPlayHost(nullptr);
        const std::optional<json> status = call(1208, "tools/call", { { "name", "build_dist_status" }, { "arguments", { { "id", 7 } } } });
        Check(text(status) == "{\"id\":7,\"running\":false}", "build_dist_status answers the host's JSON: " + text(status));
        const std::optional<json> cancel = call(1209, "tools/call", { { "name", "build_dist_cancel" } });
        Check(!(*cancel)["result"]["isError"].get<bool>() && text(cancel) == "cancelled build #7", "build_dist_cancel asks the host");
        editormcp::SetDistHost(nullptr);
    }

    // thumbnails: listed; refused without the editor's thumbnail host and without assets; with one, the asset
    // list reaches it as given and its answer comes back verbatim.
    bool listsThumbnails = false;
    for (const json& tool : (*list)["result"]["tools"]) { listsThumbnails = listsThumbnails || tool.value("name", "") == "thumbnails"; }
    Check(listsThumbnails, "the tool list offers thumbnails");
    const std::optional<json> noThumbHost = call(1100, "tools/call", { { "name", "thumbnails" },
        { "arguments", { { "assets", json::array({ "models/box/box.mesh.json" }) } } } });
    Check((*noThumbHost)["result"]["isError"].get<bool>(), "thumbnails without a thumbnail host is refused: " + text(noThumbHost));
    {
        struct FakeThumbnailHost final : editormcp::ThumbnailHost
        {
            std::vector<std::string> asked;
            std::string Request(const std::vector<std::string>& assets) override
            {
                asked = assets;
                return "[{\"asset\":\"models/box/box.mesh.json\",\"state\":\"queued\",\"png\":\"\"}]";
            }
        } thumbs;
        editormcp::SetThumbnailHost(&thumbs);
        const std::optional<json> noAssets = call(1101, "tools/call", { { "name", "thumbnails" } });
        Check((*noAssets)["result"]["isError"].get<bool>() && thumbs.asked.empty(),
            "thumbnails without assets is refused before the host: " + text(noAssets));
        const std::optional<json> queued = call(1102, "tools/call", { { "name", "thumbnails" },
            { "arguments", { { "assets", json::array({ "models/box/box.mesh.json", 7 }) } } } });
        Check(thumbs.asked == std::vector<std::string>{ "models/box/box.mesh.json" } &&
              text(queued).find("\"queued\"") != std::string::npos,
            "thumbnails hands the host its asset paths (a non-string dropped) and answers with its states: " + text(queued));
        editormcp::SetThumbnailHost(nullptr);
    }

    // ui (R21.3): listed; a host that runs no ImGui frames refuses it by name -- it never pretends a click landed.
    bool listsUi = false;
    for (const json& tool : (*list)["result"]["tools"]) { listsUi = listsUi || tool.value("name", "") == "ui"; }
    Check(listsUi, "the tool list offers ui");
    const std::optional<json> uiWithoutFrames = call(1103, "tools/call", { { "name", "ui" },
        { "arguments", { { "action", "click" }, { "label", "File" } } } });
    Check((*uiWithoutFrames)["result"]["isError"].get<bool>() && text(uiWithoutFrames).find("frames") != std::string::npos,
        "ui without the editor's frames is refused: " + text(uiWithoutFrames));

    // The runtime door (set_settings / reset_settings / get_readouts): listed; refused without an app
    // behind it; with one, --set's own syntax reaches it name by name, an unknown name is reported
    // rather than swallowed, and the exposure is re-metered after a change.
    for (const char* tool : { "set_settings", "get_settings", "reset_settings", "get_readouts", "get_profile", "get_memory",
                              "developer_controls" })
    {
        bool listed = false;
        for (const json& t : (*list)["result"]["tools"])
        {
            listed = listed || t.value("name", "") == tool;
        }
        Check(listed, std::string("the tool list offers ") + tool);
    }
    // The light grid's readout (docs/light_grid_plan.md §3, L1): get_readouts says what its `lightGrid` block holds.
    {
        std::string readoutsDescription;
        for (const json& t : (*list)["result"]["tools"])
        {
            if (t.value("name", "") == "get_readouts") { readoutsDescription = t.value("description", ""); }
        }
        Check(readoutsDescription.find("`lightGrid`") != std::string::npos &&
                  readoutsDescription.find("verifyMisses") != std::string::npos,
              "get_readouts describes its lightGrid block (cells, entries, overflow, verifyMisses)");
        Check(readoutsDescription.find("`totals`") != std::string::npos &&
                  readoutsDescription.find("`queues`") != std::string::npos &&
                  readoutsDescription.find("crossQueueWaits") != std::string::npos,
              "get_readouts describes the light grid's totals and the queues' block (crossQueueWaits)");
        // L8: the world grid's block and its consumers' verify counters.
        Check(readoutsDescription.find("`world` is the world grid's (lights.worldGrid)") != std::string::npos &&
                  readoutsDescription.find("lights.worldGridMaxEntries") != std::string::npos &&
                  readoutsDescription.find("missesTotal") != std::string::npos,
              "get_readouts describes the world grid's block (cells, box, doublings, a consumer's verify counters)");
        // The texture inspector's preview (2026-12-05): the frame its pass last ran, and the keys `ui key` reaches.
        std::string uiDescription;
        for (const json& t : (*list)["result"]["tools"])
        {
            if (t.value("name", "") == "ui") { uiDescription = t.value("description", ""); }
        }
        Check(readoutsDescription.find("`inspectorPreview`") != std::string::npos &&
                  uiDescription.find("F6 (the RT debug view)") != std::string::npos,
              "get_readouts describes the texture inspector's preview frame, and ui says `key` reaches F4 and F6");
        // The game's (docs/gameplay_activities_plan.md J1, J2): the profile, the jobs and what the race decided for the player.
        Check(readoutsDescription.find("`profile` is the session's player profile") != std::string::npos &&
                  readoutsDescription.find("`job` is the level's jobs") != std::string::npos &&
                  readoutsDescription.find("what job.accept takes") != std::string::npos &&
                  readoutsDescription.find("`nextGrid`") != std::string::npos && readoutsDescription.find("`splitsNow`") != std::string::npos,
              "get_readouts describes the profile and job blocks, and the race's job grid, its result and splits");
    }
    const std::optional<json> noRuntime = call(10, "tools/call", { { "name", "set_settings" },
        { "arguments", { { "set", "bloom.intensity:0.5" } } } });
    Check((*noRuntime)["result"]["isError"].get<bool>(),
        "set_settings without an app behind it is refused: " + text(noRuntime));
    const std::optional<json> noDevWindow = call(1001, "tools/call", { { "name", "developer_controls" },
        { "arguments", { { "tab", "gi" } } } });
    Check((*noDevWindow)["result"]["isError"].get<bool>(),
        "developer_controls without an app behind it is refused: " + text(noDevWindow));
    struct FakeRuntime final : editormcp::RuntimeHost
    {
        std::vector<std::pair<std::string, float>> applied;
        int resets = 0;
        bool Apply(const std::string& name, float value) override
        {
            if (name.rfind("bloom.", 0) != 0) { return false; }
            applied.emplace_back(name, value);
            return true;
        }
        bool Read(const std::string& name, float& out) override
        {
            if (name == "bloom.intensity") { out = 0.5f; return true; }
            return false; // bloom.sunGlare: known, no reader
        }
        std::vector<std::string> Names(const std::string& prefix) override
        {
            std::vector<std::string> out;
            for (const char* n : { "bloom.intensity", "bloom.sunGlare" })
            {
                if (std::string(n).rfind(prefix, 0) == 0) { out.emplace_back(n); }
            }
            return out;
        }
        int restores = 0;
        std::string Restore() override { ++restores; return "Put back 2 name(s) set_settings changed."; }
        void ResetExposure() override { ++resets; }
        int historyAsked = -1;
        std::string Readouts(int historyRows) override { historyAsked = historyRows; return "{\"fake\":true}"; }
        std::string profileFilter = "-";
        bool profileReset = false;
        std::string Profile(const std::string& filter, bool resetMax) override
        {
            profileFilter = filter;
            profileReset = resetMax;
            return "{\"gpu\":[]}";
        }
        std::string memoryFilter = "-", memorySnapshot = "-", memoryDiff = "-";
        int memoryTop = -1;
        bool memoryReport = false;
        std::string Memory(const std::string& filter, int top, const std::string& snapshot,
            const std::string& diff, bool report) override
        {
            memoryFilter = filter;
            memoryTop = top;
            memorySnapshot = snapshot;
            memoryDiff = diff;
            memoryReport = report;
            return "{\"gpu\":{}}";
        }
        std::vector<std::string> devTabsAsked;
        bool DeveloperTab(const std::string& label, std::vector<std::string>& outTabs) override
        {
            devTabsAsked.push_back(label);
            outTabs = { "Frame", "GI", "AA / Scale" };
            return label.empty() || label == "gi" || label == "aa";
        }
    } runtime;
    editormcp::SetRuntimeHost(&runtime);
    const std::optional<json> set = call(11, "tools/call", { { "name", "set_settings" },
        { "arguments", { { "set", "bloom.intensity:0.25; bloom.sunGlare:0.01;nope.knob:3;bloom.bad:x" } } } });
    Check(!(*set)["result"]["isError"].get<bool>(), "set_settings applies what it knows: " + text(set));
    Check(runtime.applied.size() == 2 && runtime.applied[0].first == "bloom.intensity" &&
          runtime.applied[0].second == 0.25f && runtime.applied[1].first == "bloom.sunGlare",
        "name by name, in order, with the values as written");
    Check(text(set).find("nope.knob") != std::string::npos && text(set).find("bloom.bad") != std::string::npos,
        "and names what it did NOT apply (an unknown name, a value that is not a number)");
    Check(runtime.resets == 1, "the exposure re-meters after a change");
    const std::optional<json> readouts = call(12, "tools/call", { { "name", "get_readouts" } });
    Check(text(readouts) == "{\"fake\":true}", "get_readouts answers what the app measured");
    Check(runtime.historyAsked == 0, "and adds no per-frame rows unless asked");
    call(1201, "tools/call", { { "name", "get_readouts" }, { "arguments", { { "history", 2000 } } } });
    Check(runtime.historyAsked == 512, "`history` reaches the app, clamped to the ring's 512 rows");
    // Architecture plan R9.0: with a level host, get_readouts carries the open level -- its path, a load in flight,
    // unsaved edits -- so a script that opens a copy can wait for it before it saves.
    {
        struct FakeLevel final : editormcp::LevelHost
        {
            bool Save(std::string& outText) override { outText = "no"; return false; }
            bool Open(const std::string&, bool, std::string& outText) override { outText = "no"; return false; }
            Status Describe() override { return Status{ "C:/copies/wind_test.json", true, false }; }
        } level;
        editormcp::SetLevelHost(&level);
        const std::optional<json> withLevel = call(1290, "tools/call", { { "name", "get_readouts" } });
        const json withLevelJson = json::parse(text(withLevel), nullptr, false);
        Check(!withLevelJson.is_discarded() && withLevelJson.value("fake", false) && withLevelJson.contains("level") &&
              withLevelJson["level"].value("path", std::string()) == "C:/copies/wind_test.json" &&
              withLevelJson["level"].value("loading", false) && !withLevelJson["level"].value("dirty", true),
              "get_readouts carries the open level (path, loading, dirty) beside what the app measured: " + text(withLevel));
        editormcp::SetLevelHost(nullptr);
    }
    // Architecture plan R9.3: editor_guide ends with the level file's object keys, from the loader's own tables.
    {
        const std::optional<json> guide = call(1291, "tools/call", { { "name", "editor_guide" } });
        const std::string g = text(guide);
        Check(g.find("LEVEL FILE KEYS") != std::string::npos &&
              g.find("- castShadow (Cast shadow): false = out of every shadow") != std::string::npos &&
              g.find("transparentMesh:\n- recomputeNormalSlots") != std::string::npos,
              "editor_guide lists the level file's object keys from SceneObjectFactory's tables");
    }
    const std::optional<json> profile = call(1202, "tools/call", { { "name", "get_profile" },
        { "arguments", { { "filter", "VSM" }, { "reset", true } } } });
    Check(text(profile) == "{\"gpu\":[]}" && runtime.profileFilter == "VSM" && runtime.profileReset,
        "get_profile hands the app its filter and the reset, and answers with its rows: " + text(profile));
    call(1203, "tools/call", { { "name", "get_profile" } });
    Check(runtime.profileFilter.empty() && !runtime.profileReset, "and by default reads every row without a reset");
    const std::optional<json> memory = call(1204, "tools/call", { { "name", "get_memory" },
        { "arguments", { { "filter", "bloom" }, { "top", 900 }, { "snapshot", "A" }, { "diff", "B" }, { "report", true } } } });
    Check(text(memory) == "{\"gpu\":{}}" && runtime.memoryFilter == "bloom" && runtime.memoryTop == 500 &&
          runtime.memorySnapshot == "A" && runtime.memoryDiff == "B" && runtime.memoryReport,
        "get_memory hands the app its filter, snapshot, diff and report, `top` clamped to 500: " + text(memory));
    call(1205, "tools/call", { { "name", "get_memory" } });
    Check(runtime.memoryFilter.empty() && runtime.memoryTop == 20 && runtime.memorySnapshot.empty() &&
          runtime.memoryDiff.empty() && !runtime.memoryReport,
        "and by default lists the 20 largest GPU objects -- no snapshot, no diff, no report");
    // get_settings (architecture plan R2.n): names and prefixes read through the app; a known name without a reader and
    // an unknown one are told apart.
    const std::optional<json> got = call(1206, "tools/call", { { "name", "get_settings" },
        { "arguments", { { "names", "bloom.intensity; nope.knob; bloom.int; bloom.sun*" } } } });
    const json gotJson = json::parse(text(got), nullptr, false);
    // "bloom.int" only begins a name (bloom.intensity): unknown, not unreadable -- Names() matches prefixes.
    Check(!gotJson.is_discarded() && gotJson["values"].value("bloom.intensity", -1.0f) == 0.5f &&
          gotJson["unreadable"] == json::array({ "bloom.sunGlare" }) &&
          gotJson["unknown"] == json::array({ "nope.knob", "bloom.int" }),
        "get_settings reads names and prefixes, and says which are unreadable and which unknown: " + text(got));
    // developer_controls (architecture plan wave 3 follow-up: a Developer Controls tab photographed in a running editor
    // instead of a boot per tab): the label reaches the app as written, the answer names every tab; an unknown label is
    // an error naming them; no tab closes the window.
    {
        const std::optional<json> opened = call(1207, "tools/call", { { "name", "developer_controls" },
            { "arguments", { { "tab", "gi" } } } });
        Check(!(*opened)["result"]["isError"].get<bool>() && runtime.devTabsAsked == std::vector<std::string>{ "gi" } &&
              text(opened).find("'gi'") != std::string::npos && text(opened).find("AA / Scale") != std::string::npos,
              "developer_controls hands the app the tab's label and names every tab: " + text(opened));
        const std::optional<json> unknownTab = call(1208, "tools/call", { { "name", "developer_controls" },
            { "arguments", { { "tab", "nope" } } } });
        Check((*unknownTab)["result"]["isError"].get<bool>() && text(unknownTab).find("GI") != std::string::npos,
              "an unknown tab is an error that lists the tabs: " + text(unknownTab));
        const std::optional<json> closed = call(1209, "tools/call", { { "name", "developer_controls" } });
        Check(!(*closed)["result"]["isError"].get<bool>() && runtime.devTabsAsked.size() == 3 &&
              runtime.devTabsAsked.back().empty() && text(closed).find("closed") != std::string::npos,
              "without a tab the window closes: " + text(closed));
    }
    // model (architecture plan R17.5: the Command Bar's local model driven by a script): listed; refused without an
    // editor behind it; with one, status reads the host, ask hands it the phrase as written, run is refused with no
    // preview waiting and asks the host when one does, stop reaches the panel's Stop, an unknown action is an error.
    {
        bool listed = false;
        for (const json& t : (*list)["result"]["tools"]) { listed = listed || t.value("name", "") == "model"; }
        Check(listed, "the tool list offers model");
        const std::optional<json> noModel = call(1220, "tools/call", { { "name", "model" }, { "arguments", { { "action", "status" } } } });
        Check((*noModel)["result"]["isError"].get<bool>(), "model without an editor behind it is refused: " + text(noModel));
        struct FakeModel final : editormcp::ModelHost
        {
            std::vector<std::string> asked;
            int runs = 0;
            int stops = 0;
            bool preview = false;
            Status Describe() const override
            {
                Status s;
                s.configured = true;
                s.serverUp = true;
                s.previewAwaitsRun = preview;
                s.boxStatus = "Selected 3 objects";
                return s;
            }
            void Ask(const std::string& phrase) override { asked.push_back(phrase); }
            bool RunPreview(std::string& outStatus) override
            {
                if (!preview) { return false; }
                ++runs;
                outStatus = "ran";
                return true;
            }
            bool StopServer(std::string& outStatus) override { ++stops; outStatus = "Server stopped"; return true; }
        } model;
        editormcp::SetModelHost(&model);
        const std::optional<json> status = call(1221, "tools/call", { { "name", "model" }, { "arguments", { { "action", "status" } } } });
        const json statusJson = json::parse(text(status), nullptr, false);
        Check(!(*status)["result"]["isError"].get<bool>() && statusJson.is_object() && statusJson.value("serverUp", false) &&
              statusJson.value("boxStatus", std::string()) == "Selected 3 objects",
              "model status reads the host: " + text(status));
        const std::optional<json> asked = call(1222, "tools/call", { { "name", "model" },
            { "arguments", { { "action", "ask" }, { "phrase", "выдели все пальмы" } } } });
        Check(!(*asked)["result"]["isError"].get<bool>() && model.asked == std::vector<std::string>{ "выдели все пальмы" },
              "model ask hands the host the phrase as written: " + text(asked));
        const std::optional<json> noPhrase = call(1223, "tools/call", { { "name", "model" }, { "arguments", { { "action", "ask" } } } });
        Check((*noPhrase)["result"]["isError"].get<bool>() && model.asked.size() == 1, "ask without a phrase is an error: " + text(noPhrase));
        const std::optional<json> noPreview = call(1224, "tools/call", { { "name", "model" }, { "arguments", { { "action", "run" } } } });
        Check((*noPreview)["result"]["isError"].get<bool>() && model.runs == 0, "run with no preview waiting is refused: " + text(noPreview));
        model.preview = true;
        const std::optional<json> ran = call(1225, "tools/call", { { "name", "model" }, { "arguments", { { "action", "run" } } } });
        Check(!(*ran)["result"]["isError"].get<bool>() && model.runs == 1, "run presses the waiting preview's Run: " + text(ran));
        const std::optional<json> stopped = call(1226, "tools/call", { { "name", "model" }, { "arguments", { { "action", "stop" } } } });
        Check(!(*stopped)["result"]["isError"].get<bool>() && model.stops == 1 && text(stopped).find("Server stopped") != std::string::npos,
              "stop reaches the panel's Stop server: " + text(stopped));
        const std::optional<json> unknown = call(1227, "tools/call", { { "name", "model" }, { "arguments", { { "action", "load" } } } });
        Check((*unknown)["result"]["isError"].get<bool>() && model.stops == 1 && model.asked.size() == 1,
              "an unknown action is an error and touches nothing: " + text(unknown));
        editormcp::SetModelHost(nullptr);
    }
    const std::optional<json> reset = call(13, "tools/call", { { "name", "reset_settings" } });
    Check(!(*reset)["result"]["isError"].get<bool>() && runtime.resets == 2,
        "reset_settings re-applies the document and re-meters: " + text(reset));
    Check(runtime.restores == 1 && text(reset).find("Put back 2 name(s)") != std::string::npos,
        "and first puts back what set_settings changed (the app's Restore), saying so: " + text(reset));
    editormcp::SetRuntimeHost(nullptr);

    // set_camera {lookAt: "sun"}: the view faces the sky's sun, wherever the time of day has it. A
    // known low sun first -- the fixture's may stand at the zenith, past the camera's pitch clamp.
    {
        const Math::float3 previousSun = ctx.scene.GetSunToward();
        ctx.scene.SetSunToward(Math::float3(0.4f, 0.3f, 0.8660f).Normalized());
        const std::optional<json> atSun = call(14, "tools/call", { { "name", "set_camera" },
            { "arguments", { { "lookAt", "sun" } } } });
        Check(!(*atSun)["result"]["isError"].get<bool>(), "set_camera faces the sun: " + text(atSun));
        const Math::float3 toSun = ctx.scene.GetSunToward();
        const Math::float3 forward = ctx.scene.CameraRef().GetDirection();
        const float dot = toSun.x * forward.x + toSun.y * forward.y + toSun.z * forward.z;
        Check(dot > 0.999f, "and the camera's forward IS the direction to the sun (dot " +
              std::to_string(dot) + ")");
        ctx.scene.SetSunToward(previousSun);
    }
    // ...and {lookAt: "moon"}: the time of day's moon, or a tool error on a level without one.
    {
        const std::optional<json> atMoon = call(15, "tools/call", { { "name", "set_camera" },
            { "arguments", { { "lookAt", "moon" } } } });
        if (ctx.scene.GetTimeOfDay().Present())
        {
            Check(!(*atMoon)["result"]["isError"].get<bool>(), "set_camera faces the moon: " + text(atMoon));
            const Math::float3 toMoon = ctx.scene.GetTimeOfDay().MoonToward();
            const Math::float3 forward = ctx.scene.CameraRef().GetDirection();
            const float flat = std::sqrt(toMoon.x * toMoon.x + toMoon.z * toMoon.z);
            // The camera's pitch is clamped short of the poles: compare the heading when the moon is overhead.
            const float dot = toMoon.x * forward.x + toMoon.y * forward.y + toMoon.z * forward.z;
            Check(flat < 0.05f || dot > 0.999f, "and the camera's forward IS the direction to the moon (dot " +
                  std::to_string(dot) + ")");
        }
        else
        {
            Check((*atMoon)["result"]["isError"].get<bool>(), "no time of day: lookAt moon is a tool error: " +
                  text(atMoon));
        }
    }

    // set_camera is a CUT by default (the camera history restarts); `cut: false` is a fast move the histories follow.
    {
        Camera& camera = ctx.scene.CameraRef();
        const std::uint64_t before = camera.GetHistoryRevision();
        const json jumpArgs = { { "position", { 1.0, 2.0, 3.0 } }, { "yawDeg", 10.0 }, { "pitchDeg", 5.0 } };
        const std::optional<json> jump = call(16, "tools/call", { { "name", "set_camera" }, { "arguments", jumpArgs } });
        Check(!(*jump)["result"]["isError"].get<bool>() && camera.GetHistoryRevision() == before + 1,
            "set_camera cuts the camera history by default: " + text(jump));
        const json dashArgs = { { "position", { 1.3, 2.0, 3.0 } }, { "cut", false } };
        const std::optional<json> dash = call(17, "tools/call", { { "name", "set_camera" }, { "arguments", dashArgs } });
        Check(!(*dash)["result"]["isError"].get<bool>() && camera.GetHistoryRevision() == before + 1 &&
              std::fabs(camera.GetPosition().x - 1.3f) < 1e-4f,
            "...and with cut:false moves it without restarting the history: " + text(dash));
    }
    // R25.g: get_camera answers what the viewport projects with -- the camera's view-projection without the jitter, row
    // by row as the camera holds it, and the display it fills (the renderer's size). That a world point lands where the
    // answer puts it is the live editor's to show (this gate draws no frame: a ui click there picks the object).
    {
        const std::optional<json> got = call(32, "tools/call", { { "name", "get_camera" }, { "arguments", json::object() } });
        const json answer = json::parse(text(got));
        const DirectX::XMFLOAT4X4& expected = ctx.scene.CameraRef().GetViewProjMatrixNoJitter().m;
        bool rows = answer.contains("viewProj") && answer["viewProj"].is_array() && answer["viewProj"].size() == 4;
        for (int row = 0; rows && row < 4; ++row)
        {
            const json& r = answer["viewProj"][row];
            rows = r.is_array() && r.size() == 4;
            for (int column = 0; rows && column < 4; ++column)
            {
                rows = r[column].is_number() && r[column].get<float>() == expected.m[row][column];
            }
        }
        Check(!(*got)["result"]["isError"].get<bool>() && rows && answer.contains("position") &&
              answer.value("display", json()) == json::array({ ctx.renderer.GetWidth(), ctx.renderer.GetHeight() }),
            "get_camera answers the camera's no-jitter view-projection and the display: " + text(got));
    }
    // screenshot {burst}: consecutive frames next to `path`, so a burst without one is a tool error (checked before
    // the call waits for any frame -- this gate draws none).
    {
        const json burstArgs = { { "burst", 8 } };
        const std::optional<json> burst = call(18, "tools/call", { { "name", "screenshot" }, { "arguments", burstArgs } });
        Check((*burst)["result"]["isError"].get<bool>(), "screenshot burst without a path is a tool error: " + text(burst));
    }

    // R22.a: get_environment hands back an environment object's properties as the document holds them, by type; a
    // `type` of another JSON type is no throw (jsonfield::Get), it is no filter.
    {
        EditorObject clouds;
        clouds.id = ctx.document.AllocateId();
        clouds.name = "R22a Clouds";
        clouds.type = "volumetricCloud";
        clouds.properties = { { "coverage", 0.25 }, { "viewSampleCountMax", 9999 } };
        ctx.document.Environment().push_back(clouds);
        const auto objectsOf = [&](int id, json arguments, std::string& outText)
        {
            const std::optional<json> reply = call(id, "tools/call", { { "name", "get_environment" },
                { "arguments", std::move(arguments) } });
            outText = reply && (*reply).contains("result") ? text(reply) : reply ? reply->dump() : "no reply";
            const json answer = json::parse(outText, nullptr, false);
            return answer.is_object() && answer.contains("objects") && answer["objects"].is_array() ? answer["objects"]
                                                                                                     : json();
        };
        std::string said;
        const json byType = objectsOf(19, { { "type", "volumetricCloud" } }, said);
        bool found = false;
        bool onlyThatType = byType.is_array();
        for (const json& o : byType.is_array() ? byType : json::array())
        {
            onlyThatType = onlyThatType && o.value("type", "") == "volumetricCloud";
            found = found || (o.value("name", "") == "R22a Clouds" && o["properties"] == clouds.properties);
        }
        Check(found && onlyThatType, "get_environment {type} answers that type's objects with their properties as "
                                     "the document holds them (9999 past the clamp included): " + said);
        const json noneOfThat = objectsOf(20, { { "type", "noSuchType" } }, said);
        Check(noneOfThat.is_array() && noneOfThat.empty(), "a type no object has answers none: " + said);
        const json oddType = objectsOf(21, { { "type", 5 } }, said);
        Check(oddType.is_array() && oddType.size() == ctx.document.Environment().size(),
            "a type that is not a string filters nothing, and throws nothing: " + said);
        ctx.document.Environment().pop_back();
    }

    // R22.c: get_environment {runtime: true} adds what the scene took from each object (EnvironmentRuntime::ReadBack):
    // the wind as the scene holds it, not as the document does (the 5 typed there; the scene's state is set here as a
    // reader would leave it -- the Inspector's road, EnvironmentRuntime::Apply, reaches the ocean through Systems,
    // which this gate has not), a point light's AUTHORED desc (not GetDesc's, which the lamp level scales), null for a
    // disabled light; without `runtime` no object carries one.
    {
        const auto objectsOf = [&](int id, json arguments, std::string& outText)
        {
            const std::optional<json> reply = call(id, "tools/call", { { "name", "get_environment" },
                { "arguments", std::move(arguments) } });
            outText = reply && (*reply).contains("result") ? text(reply) : reply ? reply->dump() : "no reply";
            const json answer = json::parse(outText, nullptr, false);
            return answer.is_object() && answer.contains("objects") && answer["objects"].is_array() ? answer["objects"]
                                                                                                     : json();
        };
        const auto named = [](const json& objects, const std::string& name)
        {
            for (const json& o : objects.is_array() ? objects : json::array())
            {
                if (o.value("name", "") == name) { return o; }
            }
            return json();
        };
        const vfx::WindState windBefore = ctx.scene.GetWindState();
        EditorObject wind;
        wind.id = ctx.document.AllocateId();
        wind.name = "R22c Wind";
        wind.type = "wind";
        wind.properties = { { "strength", 5.0 }, { "directionDeg", 33.0 }, { "gust", { { "seed", 7.0 } } } };
        ctx.document.Environment().push_back(wind);
        {
            vfx::WindState& held = ctx.scene.GetWindState();
            held.active = true;
            held.strength = 0.75f;
            held.directionDeg = 33.0f;
            held.gustSeed = 7.0f;
        }

        LightManager& lm = ctx.scene.GetLightManager();
        std::size_t enabledPoints = 0;
        for (const EditorObject& e : ctx.document.Environment())
        {
            enabledPoints += e.type == "pointLight" && jsonfield::Value(e.properties, "enabled", true) ? 1 : 0;
        }
        Check(lm.PointLights().size() == enabledPoints, "the scene holds a point light per enabled object before the "
                                                         "case adds one");
        EditorObject lamp;
        lamp.id = ctx.document.AllocateId();
        lamp.name = "R22c Lamp";
        lamp.type = "pointLight";
        lamp.properties = { { "luminousFluxLm", 800.0 } };
        ctx.document.Environment().push_back(lamp);
        PointLightDesc authored;
        authored.luminousFluxLm = 800.0f;
        authored.radius = 3.5f;
        lm.PointLights().push_back({});
        lm.PointLights().back().SetDesc(authored);
        lm.PointLights().back().SetLampLevel(0.25f); // GetDesc() now says 200 lm
        EditorObject dark;
        dark.id = ctx.document.AllocateId();
        dark.name = "R22c Dark Spot";
        dark.type = "spotLight";
        dark.properties = { { "enabled", false } };
        ctx.document.Environment().push_back(dark);

        std::string said;
        const json all = objectsOf(22, { { "runtime", true } }, said);
        json w = named(all, "R22c Wind"); // not const: operator[] of a missing key is null, not an assert
        Check(w.is_object() && w["properties"]["strength"] == 5.0 && w["runtime"].is_object() &&
                  w["runtime"].value("strength", -1.0f) == 0.75f &&
                  w["runtime"].value("directionDeg", -1.0f) == 33.0f && w["runtime"].value("gustSeed", -1.0f) == 7.0f &&
                  w["runtime"].value("active", false),
            "get_environment {runtime} answers the wind as the scene holds it (strength 0.75) beside the document's 5: " +
                said);
        json p = named(all, "R22c Lamp");
        Check(p.is_object() && p["runtime"].is_object() && p["runtime"].value("luminousFluxLm", -1.0f) == 800.0f &&
                  p["runtime"].value("radius", -1.0f) == 3.5f,
            "...a point light's authored desc (800 lm, not the lamp level's 200): " + said);
        json d = named(all, "R22c Dark Spot");
        Check(d.is_object() && d.contains("runtime") && d["runtime"].is_null(),
            "...and null for a disabled light, which has no runtime light: " + said);
        const json plain = objectsOf(23, { { "type", "wind" } }, said);
        bool anyRuntime = !plain.is_array() || plain.empty();
        for (const json& o : plain.is_array() ? plain : json::array()) { anyRuntime = anyRuntime || o.contains("runtime"); }
        Check(!anyRuntime, "without runtime no object carries one: " + said);

        lm.PointLights().pop_back();
        ctx.document.Environment().pop_back();
        ctx.document.Environment().pop_back();
        ctx.document.Environment().pop_back();
        ctx.scene.GetWindState() = windBefore;
    }

    const std::optional<json> noTool = call(7, "tools/call", { { "name", "format_disk" } });
    Check(noTool && (*noTool)["error"]["code"] == -32602, "a tool that does not exist is a protocol error");
    const std::optional<json> noMethod = call(8, "resources/list", json::object());
    Check(noMethod && (*noMethod)["error"]["code"] == -32601, "so is a method that does not");
}

void TestOnePhraseIsOneUndo(const EditorActionContext& actionCtx, GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;
    std::string status;

    const EditorIntent hide = grammar.Parse("hide all palm", whyNot);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, hide);
    Check(preview.targets.size() == 3, "three palms to hide");
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(stack.HistorySize() == 1, "three objects, ONE history entry");
    for (const EditorObject& object : ctx.document.Objects())
    {
        const bool isPalm = object.id.value <= 3;
        Check(object.enabled != isPalm, "the palms are hidden and the rock is not");
    }

    stack.Undo(ctx);
    Check(stack.AppliedCount() == 0, "one Ctrl+Z is enough");
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.enabled, "undo restored every palm");
    }

    // A selection-only action changes the selection and leaves no history behind.
    const EditorIntent select = grammar.Parse("select all date_palm", whyNot);
    const EditorIntentPreview selectPreview = BuildIntentPreview(actionCtx, select);
    Check(ExecuteIntent(actionCtx, stack, selectPreview, status), status);
    Check(stack.HistorySize() == 1, "select added no history entry");
    Check(ctx.selection.Size() == 1 && ctx.selection.Ordered()[0].value == 3,
        "select changed the selection");
    ctx.selection.Clear();
}

void TestTransforms(const EditorActionContext& actionCtx, GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;
    std::string status;

    // Off the origin first: at (0, 0, 0) a move that SET the value instead of adding it lands on the same (0, 2, 0),
    // and this test passed with ApplyMove's `relative` dropped (R10.3's control). "to 5 5 5" below puts it back where
    // the rest of the file expects it either way.
    ctx.document.Find({ 1 })->transform.position = Math::float3(3.0f, 4.0f, 5.0f);
    const Math::float3 before = ctx.document.Find({ 1 })->transform.position;

    const EditorIntent move = grammar.Parse("move all coconut_palm by 0 2 0", whyNot);
    const EditorIntentPreview movePreview = BuildIntentPreview(actionCtx, move);
    Check(ExecuteIntent(actionCtx, stack, movePreview, status), status);
    Check(Near(ctx.document.Find({ 1 })->transform.position.y, before.y + 2.0f),
        "'by' added to the height");
    Check(Near(ctx.document.Find({ 1 })->transform.position.x, before.x),
        "and left the other axes alone");

    const EditorIntent moveTo = grammar.Parse("move all coconut_palm to 5 5 5", whyNot);
    const EditorIntentPreview moveToPreview = BuildIntentPreview(actionCtx, moveTo);
    Check(ExecuteIntent(actionCtx, stack, moveToPreview, status), status);
    Check(Near(ctx.document.Find({ 1 })->transform.position.y, 5.0f), "'to' set an absolute position");

    // Relative scale MULTIPLIES. If this ever becomes addition, a 0.05 pebble turns into
    // a boulder and nothing in the preview would have warned about it.
    ctx.document.Find({ 1 })->transform.scale = Math::float3(2.0f, 2.0f, 2.0f);
    const EditorIntent scale = grammar.Parse("scale all coconut_palm by 1.5", whyNot);
    const EditorIntentPreview scalePreview = BuildIntentPreview(actionCtx, scale);
    Check(ExecuteIntent(actionCtx, stack, scalePreview, status), status);
    Check(Near(ctx.document.Find({ 1 })->transform.scale.x, 3.0f), "relative scale multiplies");

    const std::size_t historyBefore = stack.HistorySize();
    stack.Undo(ctx);
    Check(stack.AppliedCount() == historyBefore - 1, "each phrase is one entry");
    Check(Near(ctx.document.Find({ 1 })->transform.scale.x, 2.0f), "and undo puts the scale back");
}

void TestRandomizeIsVariedAndDeterministic(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string status;

    EditorIntent randomize = MakeActionIntent("randomizeRotation", Json{ { "seed", 7 } });
    randomize.target.filter.push_back("palm");
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, randomize);
    Check(preview.targets.size() == 3, "three palms to randomize");
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);

    const float a = ctx.document.Find({ 1 })->transform.rotationDeg.y;
    const float b = ctx.document.Find({ 2 })->transform.rotationDeg.y;
    const float c = ctx.document.Find({ 3 })->transform.rotationDeg.y;
    // The entire point: copies must stop looking like copies.
    Check(!Near(a, b) && !Near(b, c), "each object got its OWN angle");
    Check(Near(ctx.document.Find({ 1 })->transform.rotationDeg.x, 0.0f),
        "yaw only by default -- a randomly pitched tree lies on its side");

    stack.Undo(ctx);

    // Same seed, same answer: a pinned seed is what makes a layout reproducible.
    const EditorIntentPreview again = BuildIntentPreview(actionCtx, randomize);
    Check(ExecuteIntent(actionCtx, stack, again, status), status);
    Check(Near(ctx.document.Find({ 1 })->transform.rotationDeg.y, a),
        "a pinned seed reproduces the layout");
    stack.Undo(ctx);
}

// WHAT A NEW OBJECT JOINS. Asked to tidy the outliner, the model put 621 objects into twelve
// folders by kind; the next command spawned rocks, and they landed in the ungrouped "Meshes"
// bucket underneath three rock folders. Tidying undone one command after it was asked for.
void TestSpawnJoinsTheGroupItsKindUses(const EditorActionContext& actionCtx)
{
    const EditorActionDesc& spawn = *EditorActionRegistry::Builtin().Find("spawn");
    EditorIntent intent = MakeActionIntent("spawn", Json{
        { "count", 3 },
        { "radius", 40.0 },
        { "minSeparation", 1.0 },
        { "alignToGround", false },   // no terrain in a CPU-only scene to land on
        { "seed", 5 },
    });
    intent.target.kind = EditorTargetKind::Asset;
    intent.target.asset = "models/coconut_palm/coconut_palm.mesh.json";

    // Nothing carries a group yet, so the kind gets one -- named the way `group perAsset`
    // would name it, or the two would build two folders for one kind.
    std::string status;
    const EditorIntentPreview fresh = BuildIntentPreview(actionCtx, intent);
    Check(spawn.build(actionCtx, {}, fresh.resolved, status) != nullptr,
        "spawn built a command: " + status);
    Check(status.find("into Coconut Palm") != std::string::npos,
        "a kind with no group gets one, spelled as the grouping action spells it: " + status);

    // Now somebody has renamed that folder. An example already standing on the level has the
    // last word: deriving the name again would quietly build a second folder beside theirs.
    EditorObject* example = nullptr;
    for (EditorObject& object : actionCtx.editor.document.Objects())
    {
        if (editormatch::MatchesSearch(object, "coconut_palm"))
        {
            example = &object;
            break;
        }
    }
    Check(example != nullptr, "the test document has a coconut palm to copy a group from");
    example->properties["group"] = "North Grove";
    // Put back at the end: the document is shared with every test after this one.
    struct GroupCleanup
    {
        EditorObject* object;
        ~GroupCleanup() { object->properties.erase("group"); }
    } cleanup{ example };

    status.clear();
    const EditorIntentPreview grouped = BuildIntentPreview(actionCtx, intent);
    Check(spawn.build(actionCtx, {}, grouped.resolved, status) != nullptr,
        "spawn built a command again: " + status);
    Check(status.find("into North Grove") != std::string::npos,
        "and it joins the folder that kind already uses, whatever it is called: " + status);
}

// ONE PHRASE, WHOLE. "разбросай по выделенной зоне N камней с рандомным вращением -180.0+180.0
// и рандомным скейлом -0.5+0.1 которые не пересекаются меж собой и другими мешами" asks for
// four things at once, and three of them had a way to go wrong that nothing was watching:
//   * the SELECTED zone arrives as target.where.zone, which spawn did not read -- it had its
//     own `zone` parameter for named zones and scattered around the camera instead;
//   * a signed spread is a delta, and read literally "-0.5" is a scale that mirrors the mesh;
//   * "не пересекаются" must not be a reason to refuse: it is what the action already does.
void TestTheWholeScatterPhrase(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;

    EditorObject zone = editorzone::BuildObject(editorzone::Shape::Circle,
        Math::float3(0.0f, 0.0f, 0.0f), 20.0f, "Selected Zone");
    zone.id = EditorObjectId{ 950 };
    ctx.document.Objects().push_back(zone);
    ctx.selection.Replace(zone.id);
    struct Cleanup
    {
        EditorContext& ctx;
        EditorObjectId id;
        ~Cleanup() { ctx.selection.Clear(); ctx.document.Remove(id); }
    } cleanup{ ctx, zone.id };

    // Exactly what the model has to emit, through the reader the grammar feeds -- so the
    // test fails if the shape ever stops being expressible, not just if it stops working.
    EditorIntent intent;
    std::string error;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"spawn","target":)"
        R"({"asset":"models/rocks/rocks_node_Rock01.mesh.json","scope":"selected"},)"
        R"("params":{"count":200,"yawRange":[-180.0,180.0],"scaleRange":[-0.5,0.1],)"
        R"("minSeparation":5,"alignToGround":false,"seed":3}})",
        intent, error),
        "the whole phrase is expressible, signed ranges and all: " + error);

    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "and it previews: " + preview.problem);

    const EditorActionDesc& spawn = *EditorActionRegistry::Builtin().Find("spawn");
    std::string status;
    Check(spawn.build(actionCtx, preview.targets, preview.resolved, status) != nullptr,
        "and it builds: " + status);

    // A 20 m circle cannot hold two hundred at five metres apart, and the shortfall names
    // WHERE it was trying -- which is the only thing that can tell a selected zone from the
    // camera's disc without looking at coordinates.
    Check(status.find("Selected Zone") != std::string::npos,
        "the SELECTED zone is where it scattered, not a disc around the camera: " + status);
    Check(status.find("scale read as 0.50-1.10") != std::string::npos,
        "and a signed spread became a delta around 1 rather than a mirrored mesh: " + status);
}

void TestSpawnPlacement(const EditorActionContext& actionCtx)
{
    // BuildSpawn is called directly rather than executed: creating the runtime objects
    // needs a GPU device this harness deliberately does not have, while the placement --
    // the part with the rejection rules in it -- is pure CPU.
    const EditorActionDesc& spawn = *EditorActionRegistry::Builtin().Find("spawn");

    EditorIntent intent = MakeActionIntent("spawn", Json{
        { "count", 8 },
        { "radius", 40.0 },
        { "minSeparation", 5.0 },
        { "alignToGround", false },   // no terrain in a CPU-only scene to land on
        { "seed", 11 },
    });
    intent.target.kind = EditorTargetKind::Asset;

    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(!preview.executable, "spawn without an asset is refused");

    intent.target.asset = "models/coconut_palm/coconut_palm.mesh.json";
    const EditorIntentPreview resolved = BuildIntentPreview(actionCtx, intent);
    Check(resolved.executable, "spawn with a real asset previews: " + resolved.problem);

    std::string status;
    std::unique_ptr<EditorCommand> command =
        spawn.build(actionCtx, {}, resolved.resolved, status);
    Check(command != nullptr, "spawn built a command: " + status);
    Check(status.find("Spawned") != std::string::npos, "and said what it placed: " + status);

    // Separation is the rule that turns a pile into a scatter, and it has two failure
    // modes that must read differently. Asking for more than fits: place what does, and
    // SAY how many were asked for -- a quiet shortfall is the kind that gets noticed
    // three edits later.
    EditorIntent crowded = intent;
    crowded.params["count"] = 50;
    crowded.params["radius"] = 30.0;
    crowded.params["minSeparation"] = 12.0;
    const EditorIntentPreview crowdedPreview = BuildIntentPreview(actionCtx, crowded);
    std::string crowdedStatus;
    std::unique_ptr<EditorCommand> crowdedCommand =
        spawn.build(actionCtx, {}, crowdedPreview.resolved, crowdedStatus);
    Check(crowdedCommand != nullptr, "a crowded scatter still places what it can");
    Check(crowdedStatus.find("asked for 50") != std::string::npos,
        "and reports the shortfall instead of hiding it: " + crowdedStatus);

    // Asking for something that cannot be placed at all: no command, and a reason that
    // names which rule did the rejecting rather than a bare "failed".
    EditorIntent impossible = intent;
    impossible.params["count"] = 50;
    impossible.params["radius"] = 6.0;
    impossible.params["minSeparation"] = 20.0;
    const EditorIntentPreview impossiblePreview = BuildIntentPreview(actionCtx, impossible);
    std::string impossibleStatus;
    std::unique_ptr<EditorCommand> impossibleCommand =
        spawn.build(actionCtx, {}, impossiblePreview.resolved, impossibleStatus);
    Check(impossibleCommand == nullptr, "a scatter with nowhere to go builds nothing");
    Check(impossibleStatus.find("too crowded") != std::string::npos,
        "and says which rule refused: " + impossibleStatus);
}

// PLACE puts things where it is told. It exists because spawn could not be told: its ground
// probe lands on palm crowns and its spacing counts a palm as its canopy, so an infill of the
// palm belt worked out from the island's own mesh had no way into the level.
void TestPlaceIsExact(const EditorActionContext& actionCtx)
{
    const EditorActionDesc& place = *EditorActionRegistry::Builtin().Find("place");
    std::string error;

    // The shape the grammar lets the model write reads back as a command -- if the list
    // ever stops being expressible, this fails rather than the feature going quiet.
    EditorIntent intent;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"place","target":{},"params":{"items":[)"
        R"({"asset":"models/coconut_palm/coconut_palm.mesh.json","position":[0,0.4,0],"yawDeg":30,"scale":1.2},)"
        R"({"asset":"models/date_palm/date_palm.mesh.json","position":[3.5,0.6,-2],"rotationDeg":[0,90,5]}]}})",
        intent, error), "a place answer parses: " + error);

    // A list is where half of it being fine hides, so a bad item is named by number.
    Json noPosition = Json{ { "items", Json::array({
        Json{ { "asset", "models/coconut_palm/coconut_palm.mesh.json" }, { "position", Json::array({ 1, 2, 3 }) } },
        Json{ { "asset", "models/coconut_palm/coconut_palm.mesh.json" } } }) } };
    Check(!ValidateParams(place, noPosition, error) && error.find("item 2") != std::string::npos,
        "an item without a position is refused BY NUMBER: " + error);
    Json invented = Json{ { "items", Json::array({ Json{ { "asset", "models/coconut_palm/coconut_palm.mesh.json" },
        { "position", Json::array({ 1, 2, 3 }) }, { "tilt", 4 } } }) } };
    Check(!ValidateParams(place, invented, error) && error.find("tilt") != std::string::npos,
        "a field an item does not take is refused, not dropped: " + error);
    Json empty = Json{ { "items", Json::array() } };
    Check(!ValidateParams(place, empty, error), "an empty list is refused rather than placing nothing");

    // ON TOP of an existing palm, which spawn's separation would never allow: the caller
    // decided, and nothing here second-guesses it.
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "place previews: " + preview.problem);
    Check(preview.summary.find("2 objects") != std::string::npos,
        "and the preview says how many it will make: " + preview.summary);
    std::string status;
    Check(place.build(actionCtx, {}, preview.resolved, status) != nullptr, "place builds: " + status);
    Check(status.find("Placed 2") != std::string::npos, "and says what it placed: " + status);

    EditorIntent grouped = preview.resolved;
    grouped.params["group"] = "Palm Infill";
    status.clear();
    Check(place.build(actionCtx, {}, grouped, status) != nullptr &&
        status.find("into Palm Infill") != std::string::npos,
        "a named group overrides the kind's own: " + status);

    // Names continue the level's numbering (spawn and place): the next number is after the highest
    // "<stem> NNN" the document has. Restarting at 001 per call gave duplicates a phrase could not
    // tell apart. Only a real "<stem> <digits>" counts -- a longer stem or a word suffix does not.
    {
        EditorSceneDocument named;
        named.Objects().push_back(MakeMesh(1, "fishing_boat 001", "models/fishing_boat/fishing_boat.mesh.json", { 0.0f, 0.0f, 0.0f }));
        named.Objects().push_back(MakeMesh(2, "fishing_boat 007", "models/fishing_boat/fishing_boat.mesh.json", { 0.0f, 0.0f, 0.0f }));
        named.Objects().push_back(MakeMesh(3, "fishing_boat 12b", "models/fishing_boat/fishing_boat.mesh.json", { 0.0f, 0.0f, 0.0f }));
        named.Objects().push_back(MakeMesh(4, "fishing_boat_big 040", "models/fishing_boat/fishing_boat.mesh.json", { 0.0f, 0.0f, 0.0f }));
        named.Objects().push_back(MakeMesh(5, "fishing_boat", "models/fishing_boat/fishing_boat.mesh.json", { 0.0f, 0.0f, 0.0f }));
        Check(editornames::HighestNameOrdinal(named, "fishing_boat") == 7,
            "the next boat is 008: only 'fishing_boat <digits>' names count");
        Check(editornames::HighestNameOrdinal(named, "old_boat") == 0, "a stem nobody has starts at 001");
    }

    EditorIntent misspelt = preview.resolved;
    misspelt.params["items"][1]["asset"] = "models/no_such_palm.mesh.json";
    status.clear();
    Check(place.build(actionCtx, {}, misspelt, status) == nullptr &&
        status.find("Item 2") != std::string::npos,
        "one unknown asset refuses the whole list and names the item: " + status);
}

// Buoyancy is a per-object FLAG in the document: written while on, ABSENT while off (so a level
// that never floated anything saves byte-identical), one undo entry for the whole group, and an
// undo that takes the key away again rather than leaving "buoyant": false behind.
void TestBuoyancyIsAFlagThatUndoes(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    Check(EditorActionRegistry::Builtin().Find("setBuoyant") != nullptr, "setBuoyant is a registered action");
    std::string error;
    EditorIntent intent;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"setBuoyant","target":{"filter":["palm"]},"params":{"enabled":true}})",
        intent, error), "a setBuoyant answer parses: " + error);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable && preview.targets.size() == 3, "setBuoyant previews the three palms: " + preview.problem);

    EditorCommandStack stack;
    std::string status;
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(stack.HistorySize() == 1, "floating three palms is ONE history entry");
    Check(status.find("Floating 3") != std::string::npos, "and says what it floated: " + status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const auto flag = object.properties.find("buoyant");
        const bool buoyant = flag != object.properties.end() && flag->is_boolean() && flag->get<bool>();
        Check(buoyant == (object.id.value <= 3), "the palms float and the rock does not");
    }

    stack.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.properties.find("buoyant") == object.properties.end(),
            "undo takes the key away -- the level saves exactly as before");
    }
}

// Cast Shadow (UE) is a per-object flag the other way round: ABSENT while the mesh casts (the default -- a level that
// never switched a shadow off saves byte-identical), "castShadow": false while it does not; one undo entry for the
// group, and undo takes the key away again.
// Architecture plan R7.1: every field of an object's render state (ObjectRenderState) comes from the hand-over -- a write
// of the game's waits for Sync while the render half runs, and Sync copies it. A field the copy forgets is named here by
// its field's name (the control: one copy left out of SyncSwitchesToRender / SyncSceneState).
// R7.2b: the buoyant switch is the physics' and the buoyancy settings are the ocean's -- tables, not the object's fields -- and an
// object that leaves the world leaves both (its world links). A floater left in the physics' list would be a dangling pointer the
// ocean's buoyancy steps every frame (R7.2a's control crashed the same way through the water mask).
void TestWorldTablesForgetAnObject()
{
    std::vector<physics::Floater> floaters;
    const auto listed = [&floaters](const RenderableObject* object, bool* dynamic = nullptr)
    {
        physics::CollectFloaters(floaters);
        for (const physics::Floater& f : floaters)
        {
            if (f.object == object)
            {
                if (dynamic) { *dynamic = f.dynamic; }
                return true;
            }
        }
        return false;
    };
    auto a = std::make_unique<StaticMesh>("", "", "", L"");
    auto b = std::make_unique<StaticMesh>("", "", "", L"");
    Check(!physics::IsBuoyant(*a) && !listed(a.get()), "R7.2b: a new object does not float");
    physics::SetBuoyant(*a, true);
    physics::SetBuoyant(*b, true);
    buoyancy::Settings settings;
    settings.draft = 0.7f;
    OceanBuoyancy::SetSettings(*a, settings);
    bool dynamic = true;
    Check(physics::IsBuoyant(*a) && listed(a.get(), &dynamic) && !dynamic && listed(b.get()), "R7.2b: buoyant, both are in the physics' list (not dynamic)");
    Check(OceanBuoyancy::RevisionOf(*a) == 1u && Near(OceanBuoyancy::SettingsOf(*a).draft, 0.7f) && OceanBuoyancy::RevisionOf(*b) == 0u,
          "R7.2b: the ocean's table holds a's settings, b has none");
    b->SetRenderOffset(Math::mat4::Translation(Math::float3(0.0f, 1.0f, 0.0f)));
    physics::SetBuoyant(*b, false);
    Check(!listed(b.get()) && !b->HasRenderOffset(), "R7.2b: switched off it leaves the list, back where the level put it");
    a->DetachFromWorld();
    Check(!physics::IsBuoyant(*a) && !listed(a.get()) && OceanBuoyancy::RevisionOf(*a) == 0u,
          "R7.2b: an object that leaves the world leaves the physics' list and the ocean's table");
    physics::SetBuoyant(*b, true);
    const RenderableObject* gone = b.get();
    b.reset();
    Check(!listed(gone), "R7.2b: a destroyed floater is not in the physics' list");

    // R7.2c: the motion, the collision and the vessel's numbers likewise; the body's revision moves with the last two.
    auto c = std::make_unique<StaticMesh>("", "", "", L"");
    Check(physics::MotionOf(*c) == physics::Motion::None && physics::BodyRevisionOf(*c) == 0u && !physics::VesselOf(*c), "R7.2c: a new object has no motion, revision or boat");
    physics::CollisionSettings collision;
    collision.mass = 12.0f;
    physics::SetCollision(*c, collision);
    physics::SetVessel(*c, std::make_shared<const physics::VesselSettings>());
    physics::SetBuoyant(*c, true);
    physics::SetMotion(*c, physics::Motion::Dynamic);
    Check(physics::BodyRevisionOf(*c) == 2u && Near(physics::CollisionOf(*c).mass, 12.0f) && physics::VesselOf(*c) && physics::MotionOf(*c) == physics::Motion::Dynamic,
          "R7.2c: the physics' table holds the collision, the boat and the motion; the revision moved twice");
    dynamic = false;
    Check(listed(c.get(), &dynamic) && dynamic, "R7.2c: a buoyant Dynamic body is the world's to float");
    c->DetachFromWorld();
    Check(physics::MotionOf(*c) == physics::Motion::None && !physics::VesselOf(*c) && physics::BodyRevisionOf(*c) == 0u && !listed(c.get()),
          "R7.2c: an object that leaves the world leaves the physics' table");
}

// R7.2c: the object no longer knows it has a body (physicsRegistered_ is gone) -- its moves, its visibility and its end reach the
// worlds through its world links (the physics' table). A box in a world, a ray straight down on it.
// Architecture plan R8.2: the frame's tables (SceneRenderer_Graph.cpp kFeatures, kFrameSteps) are whole -- every step
// names a feature of the table, no step or feature is listed twice, every feature has a hook or stands in the frame.
void TestTheFrameTableIsWhole()
{
    const std::vector<std::string> problems = SceneRenderer::CheckFrameTables();
    for (const std::string& p : problems) { std::printf("  frame table: %s\n", p.c_str()); }
    Check(problems.empty(), "the frame's tables are whole (SceneRenderer::CheckFrameTables)");
}

void TestPhysicsHearsTheObject()
{
    class TableBox final : public RenderableObject
    {
    public:
        TableBox() : RenderableObject("", L"") {}
        const std::string& GetGeometryPath() const override { return path_; }
        bool IsSimpleRender() const override { return false; }

    private:
        std::string path_ = "r72c-box"; // a custom shape reads no file; the world only wants a name
    };
    threading::RoleScope game(threading::ThreadRole::Game);
    auto box = std::make_unique<TableBox>();
    physics::CollisionSettings shape;
    shape.shape = physics::ShapeKind::Custom;
    physics::CollisionPrimitive part;
    part.kind = physics::PrimitiveKind::Box;
    part.halfExtents = Math::float3(1.0f, 1.0f, 1.0f);
    shape.primitives.push_back(part);
    physics::SetCollision(*box, shape);
    physics::SetMotion(*box, physics::Motion::Static);
    physics::World world;
    const auto frame = [&world]()
    {
        world.Tick(1.0f / 60.0f);
        world.KickStep();
        world.FinishStep();
        world.SyncPoses();
    };
    const auto hitAt = [&world, &box](float x)
    {
        physics::RayHit hit;
        return world.RayCast(Math::float3(x, 10.0f, 0.0f), Math::float3(0.0f, -1.0f, 0.0f), 20.0f, hit) && hit.object == box.get();
    };
    frame();
    Check(hitAt(0.0f) && !hitAt(5.0f), "R7.2c: the box's body stands where the box does");
    box->SetPosition(Math::float3(5.0f, 0.0f, 0.0f));
    frame();
    Check(!hitAt(0.0f) && hitAt(5.0f), "R7.2c: a move of the box reaches the world (its world links)");
    box->SetVisible(false);
    frame();
    Check(!hitAt(5.0f), "R7.2c: a hidden box has no body");
    box->SetVisible(true);
    frame();
    Check(hitAt(5.0f), "R7.2c: shown again, the body is back");
    box.reset();
    frame();
    physics::RayHit hit;
    Check(!world.RayCast(Math::float3(5.0f, 10.0f, 0.0f), Math::float3(0.0f, -1.0f, 0.0f), 20.0f, hit), "R7.2c: a destroyed box leaves the world");
}

void TestRenderStateHandOver()
{
    StaticMesh mesh("", "", "", L"");
    const ObjectRenderState& state = mesh.RenderState();
    const ObjectRenderState before = state;
    const bool wasParked = threading::RenderParked(); // put back at the end: the tests after this one see it as it was
    {
        threading::RoleScope game(threading::ThreadRole::Game);
        threading::ClearRenderParked(); // the render half runs: what the game writes waits for the hand-over
        mesh.SetVisible(false);
        mesh.SetCastsShadow(false);
        mesh.SetPosition(Math::float3(1.0f, 2.0f, 3.0f));
    }
    Check(state.visible == before.visible, "render state visibility: a game write waits for the hand-over");
    Check(state.castsShadow == before.castsShadow, "render state cast shadow: a game write waits for the hand-over");
    Check(Near(state.position.x, before.position.x) && Near(state.position.y, before.position.y),
          "render state render position: a game write waits for the hand-over");
    const auto handOver = [&mesh]() {
        threading::RoleScope sync(threading::ThreadRole::Sync);
        mesh.SyncSwitchesToRender();
        mesh.SyncSceneState(SceneObjectSyncReason::Frame);
    };
    handOver();
    Check(!state.visible, "render state visibility: the hand-over copies the game's");
    Check(!state.castsShadow, "render state cast shadow: the hand-over copies the game's");
    Check(Near(state.position.x, 1.0f) && Near(state.position.y, 2.0f) && Near(state.position.z, 3.0f),
          "render state render position: the hand-over copies the game's");
    Check(Near(state.model.m._41, 1.0f) && Near(state.model.m._42, 2.0f) && Near(state.model.m._43, 3.0f),
          "render state model matrix: the hand-over builds it at the game's position");
    Check(Near(state.prevModel.m._41, before.model.m._41) && Near(state.prevModel.m._42, before.model.m._42),
          "render state previous model matrix: last frame's (where it stood before the move)");
    Check(state.moved, "render state moved this frame: the hand-over says the matrix moved");
    handOver(); // a frame with no move
    Check(Near(state.prevModel.m._41, 1.0f) && Near(state.prevModel.m._42, 2.0f),
          "render state previous model matrix: the next hand-over takes this frame's");
    Check(!state.moved, "render state moved this frame: a frame with no move says so");
    {
        threading::RoleScope game(threading::ThreadRole::Game);
        mesh.SetVisible(true);
        mesh.SetCastsShadow(true);
    }
    handOver();
    Check(state.visible && state.castsShadow, "render state visibility / cast shadow: back on at the next hand-over");
    if (wasParked) { threading::NoteRenderParked(); }
}

void TestCastShadowIsAFlagThatUndoes(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    Check(EditorActionRegistry::Builtin().Find("setCastShadow") != nullptr, "setCastShadow is a registered action");
    std::string error;
    EditorIntent intent;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"setCastShadow","target":{"filter":["palm"]},"params":{"enabled":false}})",
        intent, error), "a setCastShadow answer parses: " + error);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable && preview.targets.size() == 3, "setCastShadow previews the three palms: " + preview.problem);

    EditorCommandStack stack;
    std::string status;
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(stack.HistorySize() == 1, "switching three palms' shadows off is ONE history entry");
    Check(status.find("No shadows from 3") != std::string::npos, "and says what it switched: " + status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const auto flag = object.properties.find("castShadow");
        const bool off = flag != object.properties.end() && flag->is_boolean() && !flag->get<bool>();
        Check(off == (object.id.value <= 3), "the palms cast no shadow and the rock still does");
    }

    stack.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.properties.find("castShadow") == object.properties.end(),
            "undo takes the key away -- the level saves exactly as before");
    }
}

// The race (app/game): a mark's gate number is a document key that undoes; two marks are a gate and a stray one is left
// out and named; the line crosses every gate between its marks, clear of them by the margin; and the bot runs a course
// on a toy boat -- one whose helm is wired backwards must not, or the run proves nothing.
// The race courses as the editor shows them (EditorRaceTracks.h): a course and a gate are views over their marks, and
// editing one edits the marks, one undo entry each.
void TestEditorRaceTracks(const EditorActionContext& actionCtx)
{
    EditorSceneDocument document;
    uint64_t nextId = 900;
    const auto mark = [&](float x, float z, int gate, const char* track)
    {
        const std::string name = "Buoy_" + std::to_string(nextId);
        EditorObject object = MakeMesh(nextId++, name.c_str(), "models/ocean_buoy/ocean_buoy.mesh.json", { x, -0.3f, z });
        object.properties[game::kRaceGateKey] = gate;
        if (track[0] != '\0') { object.properties[game::kRaceTrackKey] = track; }
        object.transform.rotationDeg.y = 30.0f;
        document.Objects().push_back(object);
        return object.id;
    };
    // Course "t": three gates 20 m wide across z = 0, 50, 100 and a lone mark numbered 4; the unnamed course: one gate.
    const EditorObjectId a1 = mark(-10.0f, 0.0f, 1, "t");
    const EditorObjectId b1 = mark(10.0f, 0.0f, 1, "t");
    const EditorObjectId a2 = mark(-10.0f, 50.0f, 2, "t");
    const EditorObjectId b2 = mark(10.0f, 50.0f, 2, "t");
    const EditorObjectId a3 = mark(-10.0f, 100.0f, 3, "t");
    const EditorObjectId b3 = mark(10.0f, 100.0f, 3, "t");
    const EditorObjectId lone = mark(0.0f, 200.0f, 4, "t");
    mark(-10.0f, 500.0f, 1, "");
    mark(10.0f, 500.0f, 1, "");
    EditorSelection selection;
    EditorContext ctx{ actionCtx.editor.renderer, actionCtx.editor.scene, actionCtx.editor.levelManager, document, selection };
    EditorCommandStack stack;
    const auto gateOf = [&](EditorObjectId id) { return SetRaceKeyCommand::DocumentGate(*document.Find(id)); };
    const auto closeTo = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };

    std::vector<editorrace::Track> tracks = editorrace::Collect(document);
    Check(tracks.size() == 2 && tracks[0].name.empty() && tracks[1].name == "t", "two courses, the unnamed one first");
    Check(tracks[1].gates.size() == 4 && tracks[1].gates[1].marks.size() == 2 && tracks[1].gates[3].marks.size() == 1,
          "course t: four numbers, gate 2 two marks, the fourth a lone mark");
    Check(closeTo(editorrace::TrackLength(document, tracks[1]), 400.0f), "its length through the gates' middles and back to gate 1: 400 m");

    std::string course;
    int gate = 0;
    EditorObjectId ga{};
    EditorObjectId gb{};
    selection.SetOrdered({ a2, b2 }, a2);
    Check(editorrace::SelectedGate(ctx, &course, &gate, &ga, &gb) && course == "t" && gate == 2 && ga.value == a2.value && gb.value == b2.value,
          "the two marks of gate 2 are gate 2");
    selection.SetOrdered({ a2, b3 }, a2);
    Check(!editorrace::SelectedGate(ctx, nullptr, nullptr, nullptr, nullptr), "marks of two gates are no gate");
    selection.SetOrdered(editorrace::TrackMarks(tracks[1]), a1);
    Check(editorrace::SelectedTrack(ctx, &course) && course == "t", "every mark of t is the course t");
    selection.Remove(b3);
    Check(!editorrace::SelectedTrack(ctx, nullptr), "one mark short of it is not the course");
    Check(editorrace::GateMarksOf(document, b2).size() == 2 && editorrace::GateMarksOf(document, b2)[1].value == a2.value, "a mark's gate: itself and its partner");

    // Width, turn: the marks on the gate's line at its width, the middle kept, their yaws turned with the gate.
    const editorrace::Frame before = editorrace::FrameOf(document.Find(a2)->transform, document.Find(b2)->transform);
    Check(closeTo(before.width, 20.0f) && closeTo(before.bearingDeg, 90.0f) && closeTo(before.center.z, 50.0f) && closeTo(before.center.y, -0.3f),
          "a gate across x: 20 m, its line at 90 degrees, its middle between the marks");
    editorrace::Frame wide = before;
    wide.width = 40.0f;
    editorrace::MoveGate(ctx, stack, a2, b2, wide, "Race Gate Width");
    Check(closeTo(document.Find(a2)->transform.position.x, -20.0f) && closeTo(document.Find(b2)->transform.position.x, 20.0f) &&
          closeTo(document.Find(a2)->transform.position.z, 50.0f) && closeTo(document.Find(a2)->transform.position.y, -0.3f),
          "40 m wide about its middle, the marks' height kept");
    editorrace::MoveGate(ctx, stack, a2, b2, editorrace::FrameWith(wide, 0.0f), "Race Gate Turn");
    Check(closeTo(document.Find(a2)->transform.position.x, 0.0f) && closeTo(document.Find(a2)->transform.position.z, 30.0f) &&
          closeTo(document.Find(b2)->transform.position.z, 70.0f) && closeTo(document.Find(a2)->transform.rotationDeg.y, -60.0f),
          "turned 90 degrees about its middle, each mark's yaw with it");
    Check(stack.HistorySize() == 2, "each edit of a gate is one undo entry");
    stack.Undo(ctx);
    stack.Undo(ctx);
    Check(closeTo(document.Find(a2)->transform.position.x, -10.0f) && closeTo(document.Find(a2)->transform.position.z, 50.0f) &&
          closeTo(document.Find(a2)->transform.rotationDeg.y, 30.0f), "undo puts the marks back");

    // A course renamed, a course run the other way round.
    editorrace::RenameTrack(ctx, stack, "t", "u");
    tracks = editorrace::Collect(document);
    Check(tracks.size() == 2 && tracks[1].name == "u" && tracks[1].gates.size() == 4, "renamed: every mark of it");
    stack.Undo(ctx);
    Check(editorrace::Collect(document)[1].name == "t", "undo gives the name back");
    editorrace::ReverseTrack(ctx, stack, "t");
    Check(gateOf(a1) == 1 && gateOf(b1) == 1 && gateOf(a2) == 4 && gateOf(a3) == 3 && gateOf(lone) == 2,
          "reversed: gate 1 stays the start, 2 3 4 become 4 3 2");
    Check(stack.HistorySize() == 1, "the reverse is one undo entry");
    stack.Undo(ctx);
    Check(gateOf(a2) == 2 && gateOf(lone) == 4, "undo numbers them as before");

    // A bots' race on a course (RequestBotRace): the grid the next session takes, nothing in the document. Its places are KINDS
    // of boat -- the assets of the boats that carry raceBot -- and the race makes its own copies of them.
    const auto boat = [&](const char* name, const char* asset, float x, bool bot)
    {
        EditorObject object = MakeMeshWithKey(nextId++, name, "mesh", asset, { x, 0.0f, -40.0f }); // "mesh": the key a level writes
        if (bot) { object.properties[game::kRaceBotKey] = true; }
        document.Objects().push_back(object);
        return object.id;
    };
    const std::string yacht = "models/small_yacht/small_yacht.mesh.json";
    const std::string police = "models/police_boat/police_boat.mesh.json";
    const std::string plain = "models/fast_boat_13/fast_boat_13.mesh.json";
    boat("Yacht", yacht.c_str(), 5.0f, true);
    boat("Police", police.c_str(), 15.0f, true);
    boat("Yacht 2", yacht.c_str(), 20.0f, true);
    boat("Plain", plain.c_str(), 25.0f, false);
    const std::vector<std::string> fleet = editorrace::RaceFleet(document);
    Check(fleet.size() == 2 && fleet[0] == yacht && fleet[1] == police && editorrace::KindName(police) == "police_boat",
          "the fleet: the kinds of the boats with raceBot, each once, in the document's order");
    game::RaceCourse read;
    for (const EditorObject& object : document.Objects()) { game::ReadRaceKeys(object.properties, object.transform.position, read); }
    Check(read.fleet == fleet, "and the course Play reads holds the same fleet");
    game::RaceGridRef() = game::RaceGrid{};
    std::string why;
    Check(editorrace::RequestBotRace(document, "t", 2, { { yacht, 0 }, { police, 2 }, { yacht, 1 } }, 1, &why), "a race of three on t: " + why);
    const game::RaceGrid& grid = game::RaceGridRef();
    Check(grid.pending && grid.track == "t" && grid.laps == 2 && grid.boats.size() == 3 && grid.boats[0].asset == yacht && grid.boats[2].asset == yacht &&
          grid.boats[0].difficulty == 0 && grid.boats[1].difficulty == 2 && grid.watch == 1,
          "the grid: the course, the laps, each place a kind at its level (a kind twice is two copies), the camera on the second");
    game::RaceGridRef() = game::RaceGrid{};
    Check(!editorrace::RequestBotRace(document, "nope", 3, { { yacht, 2 } }, -1, &why) && why.find("no course") != std::string::npos,
          "a course the level does not have is refused: " + why);
    Check(!editorrace::RequestBotRace(document, "", 3, { { yacht, 2 } }, -1, &why) && why.find("three whole gates") != std::string::npos,
          "and one of a single gate: " + why);
    Check(!editorrace::RequestBotRace(document, "t", 3, { { plain, 2 } }, -1, &why) && why.find("raceBot") != std::string::npos,
          "a kind no boat with raceBot is of is refused: " + why);
    Check(!editorrace::RequestBotRace(document, "t", 3, { { yacht, 2 } }, 1, &why) && why.find("camera") != std::string::npos,
          "the camera on a place not on the grid is refused: " + why);
    Check(!editorrace::RequestBotRace(document, "t", 3, { { yacht, 2 }, { police, 2 }, { yacht, 2 }, { police, 2 }, { yacht, 2 } }, -1, &why),
          "five places are refused");
    Check(!game::RaceGridRef().pending, "a refused race leaves no grid behind");
}

void TestRaceCourseAndBot(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    Check(EditorActionRegistry::Builtin().Find("setRaceGate") != nullptr, "setRaceGate is a registered action");
    Check(EditorActionRegistry::Builtin().Find("setRaceBot") != nullptr, "setRaceBot is a registered action");
    {
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(
            R"({"kind":"command","action":"setRaceGate","target":{"filter":["palm"]},"params":{"gate":4}})",
            intent, error), "a setRaceGate answer parses: " + error);
        const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
        Check(preview.executable && preview.targets.size() == 3, "setRaceGate previews the three palms: " + preview.problem);
        EditorCommandStack stack;
        std::string status;
        Check(ExecuteIntent(actionCtx, stack, preview, status), status);
        Check(stack.HistorySize() == 1, "numbering three marks is ONE history entry");
        Check(status.find("Gate 4") != std::string::npos && status.find("TWO") != std::string::npos, "and says a gate is two marks: " + status);
        game::RaceCourse course;
        for (const EditorObject& object : ctx.document.Objects()) { game::ReadRaceKeys(object.properties, object.transform.position, course); }
        Check(course.marks.size() == 3 && course.marks[0].gate == 4, "the document's marks are the course's");
        game::RaceTrack track;
        std::string report;
        Check(!track.Build(course, report) && report.find("4 (3 marks)") != std::string::npos, "a gate of three marks is no gate, and the report names it: " + report);
        stack.Undo(ctx);
        for (const EditorObject& object : ctx.document.Objects())
        {
            Check(object.properties.find(game::kRaceGateKey) == object.properties.end(), "undo takes the key away -- the level saves exactly as before");
        }
    }
    {
        // A level may hold more than one course: a mark's "raceTrack" says whose it is.
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(
            R"({"kind":"command","action":"setRaceGate","target":{"filter":["palm"]},"params":{"gate":2,"track":"reef"}})", intent, error),
            "a setRaceGate answer with a course parses: " + error);
        EditorCommandStack stack;
        std::string status;
        Check(ExecuteIntent(actionCtx, stack, BuildIntentPreview(actionCtx, intent), status), status);
        Check(stack.HistorySize() == 1 && status.find("course 'reef'") != std::string::npos, "one entry, and it names the course: " + status);
        game::RaceCourse course;
        for (const EditorObject& object : ctx.document.Objects()) { game::ReadRaceKeys(object.properties, object.transform.position, course); }
        Check(course.marks.size() == 3 && course.marks[0].track == "reef" && course.TrackNames() == std::vector<std::string>{ "reef" },
              "the marks are the course 'reef''s");
        stack.Undo(ctx);
        for (const EditorObject& object : ctx.document.Objects())
        {
            Check(object.properties.find(game::kRaceTrackKey) == object.properties.end() && object.properties.find(game::kRaceGateKey) == object.properties.end(),
                  "undo takes both keys away");
        }
        // Two courses with the same numbers: each its own gates, the unnamed one first.
        game::RaceCourse two;
        for (int i = 0; i < 3; ++i)
        {
            const float x = 100.0f * static_cast<float>(i);
            two.marks.push_back(game::RaceMark{ Math::float3(x, 0.0f, -10.0f), i + 1, "" });
            two.marks.push_back(game::RaceMark{ Math::float3(x, 0.0f, 10.0f), i + 1, "" });
            two.marks.push_back(game::RaceMark{ Math::float3(x, 0.0f, 490.0f), i + 1, "b" });
            two.marks.push_back(game::RaceMark{ Math::float3(x, 0.0f, 510.0f), i + 1, "b" });
        }
        Check(two.TrackNames() == std::vector<std::string>{ "", "b" }, "the courses: the unnamed one first, then by name");
        game::RaceTrack first, second;
        std::string report;
        Check(first.Build(two, "", report) && first.Gates().size() == 3 && first.Gates()[0].center.y == 0.0f, "the first course out of its own marks: " + report);
        Check(second.Build(two, "b", report) && second.Gates().size() == 3 && second.Gates()[0].center.y == 500.0f, "the second out of its own: " + report);
        game::Race race;
        race.Begin(two);
        Check(race.HasTrack() && race.TrackName().empty() && race.Track().Gates().size() == 3 && race.ReadoutJson().find("\"name\":\"b\"") != std::string::npos,
              "a race holds both, the first picked until a zone or race.track says otherwise");
        race.Forget();
    }

    // ---- a round course, clockwise: ten gates 20 m wide on a circle of 150 m, and a stray mark ----
    constexpr float kRadius = 150.0f;
    constexpr int kGates = 10;
    game::RaceCourse course;
    for (int i = 0; i < kGates; ++i)
    {
        const float bearing = 6.2831853f * static_cast<float>(i) / static_cast<float>(kGates);
        for (const float r : { kRadius - 10.0f, kRadius + 10.0f })
        {
            course.marks.push_back(game::RaceMark{ Math::float3(r * std::sin(bearing), 0.0f, r * std::cos(bearing)), i + 1 });
        }
    }
    course.marks.push_back(game::RaceMark{ Math::float3(400.0f, 0.0f, 400.0f), 77 });
    game::RaceTrack track;
    std::string report;
    Check(track.Build(course, report) && track.Gates().size() == kGates, "ten gates out of twenty marks: " + report);
    Check(report.find("77 (1 marks)") != std::string::npos, "the stray mark is left out and named: " + report);
    for (const game::RaceGate& gate : track.Gates())
    {
        const Math::float2 tangent(gate.center.y / kRadius, -gate.center.x / kRadius); // clockwise seen from above
        Check(gate.along.Dot(tangent) > 0.99f, "a gate's way is square to its marks, toward the next gate");
        Check(gate.a.Length() > gate.b.Length(), "running clockwise the port mark is the outer one");
    }
    constexpr float kMargin = 4.0f;
    game::RaceLine line;
    line.Build(track.Gates(), kMargin);
    Check(line.Valid(), "the line through the gates is built");
    const float round = 6.2831853f * kRadius;
    Check(line.Length() > 0.9f * round && line.Length() < 1.02f * round, "its length is the circle's, a little inside it: " + std::to_string(line.Length()));
    for (std::size_t i = 0; i < track.Gates().size(); ++i)
    {
        const game::RaceGate& gate = track.Gates()[i];
        const Math::float2 off = line.At(line.GateStation(i)).point - gate.center;
        Check(std::fabs(off.Dot(gate.along)) < 0.6f && std::fabs(off.Dot(gate.across)) <= gate.halfWidth - kMargin + 0.1f,
            "the line crosses gate " + std::to_string(gate.number) + " between its marks, clear of them by the margin");
    }
    constexpr float kTop = 17.0f;
    line.Profile([](float curvature) { return std::min(kTop, std::sqrt(3.0f / std::max(curvature, 1e-6f))); }, 1.5f);
    Check(line.SlowestSpeed() > kTop - 0.01f, "a bend of 150 m is flat out at 3 m/s2");
    line.Profile([](float curvature) { return std::min(kTop, std::sqrt(0.5f / std::max(curvature, 1e-6f))); }, 1.5f);
    Check(line.SlowestSpeed() < 10.0f && line.SlowestSpeed() > 7.0f, "at 0.5 m/s2 it is some 8.7 m/s: " + std::to_string(line.SlowestSpeed()));

    // ---- where a race starts: a zone before gate 1, the grid's four places in it, two abreast, bows to the line ----
    {
        const game::RaceStart start = game::StartOf(track);
        const game::RaceGate& first = track.Gates().front();
        Check(start.along.Dot(first.along) > 0.999f && start.starboard.Dot(first.across) > 0.999f, "the start zone lies along gate 1's way");
        Check(!start.Holds(first.center) && start.Holds(start.center), "it ends before the start line");
        for (int i = 0; i < 4; ++i)
        {
            const Math::float2 off = start.slots[i] - first.center;
            Check(start.Holds(start.slots[i]) && off.Dot(first.along) < -8.0f && std::fabs(off.Dot(first.across)) < first.halfWidth - 2.0f,
                "place " + std::to_string(i + 1) + " of the grid is in the zone, behind the line, between the marks");
        }
        Check((start.slots[0] - start.slots[1]).Length() > 6.0f && (start.slots[0] - start.slots[2]).Length() > 15.0f,
            "the places are a boat's beam apart abreast and more than a boat's length in file");
        Check((start.slots[2] - first.center).Dot(first.along) < (start.slots[0] - first.center).Dot(first.along), "the first row is the nearer to the line");
        game::RaceTrack none;
        Check(game::StartOf(none).halfLength == 0.0f, "no course, no zone");
    }

    // ---- the bot at the helm of a toy boat: a first-order engine, a rudder that swings, a circle of 68 m at speed ----
    const auto run = [&track](bool helmBackwards, float seconds)
    {
        game::BotSettings& settings = game::BotSettingsRef();
        const game::BotSettings before = settings;
        settings = game::BotSettings{};
        physics::VesselSettings boat; // small_yacht's numbers: a top speed of 16.1 m/s
        settings.slip = 0.0f; // the toy's hull does not slide: aimed inside by the yacht's slide it ran 2-3 m inside its plan
        physics::VesselHull hull;
        hull.settings = &boat;
        hull.halfLength = 5.1f;
        hull.halfBeam = 1.2f;
        hull.up = Math::float3(0.0f, 1.0f, 0.0f);
        game::RaceBot bot;
        float x = 20.0f, z = 120.0f, heading = 0.3f, speed = 0.0f, throttle = 0.0f, rudder = 0.0f;
        const float dt = 1.0f / 60.0f;
        for (float t = 0.0f; t < seconds && bot.GetStatus().lap < 2; t += dt)
        {
            hull.position = Math::float3(x, 0.0f, z);
            hull.forward = Math::float3(std::sin(heading), 0.0f, std::cos(heading));
            hull.speed = speed;
            hull.velocity = Math::float3(hull.forward.x * speed, 0.0f, hull.forward.z * speed);
            const physics::VesselInput order = bot.Tick(track, hull, dt, true);
            throttle += std::clamp(order.throttle - throttle, -dt, dt);
            rudder += std::clamp(order.rudder - rudder, -2.33f * dt, 2.33f * dt);
            const float want = throttle >= 0.0f ? 16.1f * std::sqrt(throttle) : -6.0f * std::sqrt(-throttle);
            speed += (want - speed) * dt / 2.5f;
            heading += (helmBackwards ? -rudder : rudder) * 0.25f * std::clamp(speed / 6.0f, -1.0f, 1.0f) * dt;
            x += std::sin(heading) * speed * dt;
            z += std::cos(heading) * speed * dt;
        }
        settings = before;
        return bot.GetStatus();
    };
    const game::RaceBot::Status ran = run(false, 400.0f);
    Check(ran.lap >= 2, "the bot runs two laps of the course from a mooring inside it: laps " + std::to_string(ran.lap));
    Check(ran.gatesMissed == 0 && ran.gatesPassed >= 2 * kGates, "through every gate: passed " + std::to_string(ran.gatesPassed) + ", missed " + std::to_string(ran.gatesMissed));
    Check(ran.bestLap > 0.9f * round / 16.1f && ran.bestLap < 1.5f * round / 16.1f, "a lap takes what its length and the boat's speed say: " + std::to_string(ran.bestLap) + " s");
    const game::RaceBot::Status wrong = run(true, 400.0f);
    Check(wrong.lap == 0, "the control arm: with its helm wired backwards the boat runs no lap, so the run above is the bot's doing");

    // ---- what a boat does, from its numbers: the slide in a bend, and a heavier boat slides more ----
    {
        physics::VesselSettings yacht; // small_yacht's numbers
        physics::VesselSettings heavy = yacht;
        heavy.mass = 7500.0f;
        const float none = game::SlipAngle(yacht, 5.1f, 3.1f, 14.0f, 0.0f);
        const float wide = game::SlipAngle(yacht, 5.1f, 3.1f, 14.0f, 1.0f / 300.0f);
        const float tight = game::SlipAngle(yacht, 5.1f, 3.1f, 14.0f, 1.0f / 100.0f);
        const float heavier = game::SlipAngle(heavy, 5.1f, 3.1f, 14.0f, 1.0f / 100.0f);
        const float most = game::SlipAngle(yacht, 5.1f, 3.1f, 14.0f, 1.0f);
        Check(std::fabs(none) < 0.01f, "on a straight line a hull does not slide: " + std::to_string(none));
        Check(wide > 0.02f && tight > wide && heavier > tight, "it slides more in a tighter bend, and a heavier hull more in the same one: " + std::to_string(wide) + " " +
              std::to_string(tight) + " " + std::to_string(heavier));
        Check(most < 0.6f && most >= tight, "a bend past its own circle counts as its circle: " + std::to_string(most));
        const game::VesselStats stats = game::StatsOf(yacht, 5.1f, 3.1f);
        Check(stats.topSpeed > 15.0f && stats.topSpeed < 17.5f && stats.turnRadius > 60.0f && stats.turnRadius < 110.0f && stats.toPlane > 2.0f && stats.toPlane < 7.0f,
              "the yacht's card: " + std::to_string(stats.topSpeed) + " m/s, a circle of " + std::to_string(stats.turnRadius) + " m, 20 kn in " + std::to_string(stats.toPlane) + " s");
        // The side grip (2026-11-12): flat out the hull lets go before the rudder runs out -- the circle there is the grip's,
        // v^2 / (g sideGrip sideGripPlane) -- and slower the rudder's own, which hardly changes with the speed. The arm: no grip.
        physics::VesselSettings unbound = yacht;
        unbound.sideGrip = 0.0f;
        const game::VesselStats unheld = game::StatsOf(unbound, 5.1f, 3.1f);
        const float gripMost = 9.81f * yacht.sideGrip * yacht.sideGripPlane;
        const auto radiusAt = [](const physics::VesselSettings& boat, float speed) { return speed / game::TurnRateAt(boat, 5.1f, 3.1f, speed); };
        Check(std::fabs(stats.lateralAccel - gripMost) < 0.01f * gripMost && unheld.turnRadius < 0.85f * stats.turnRadius && unheld.lateralAccel > 1.1f * gripMost,
              "flat out the grip sets the circle (" + std::to_string(stats.turnRadius) + " m, " + std::to_string(stats.lateralAccel) + " m/s2), without it the rudder (" +
                  std::to_string(unheld.turnRadius) + " m, " + std::to_string(unheld.lateralAccel) + " m/s2 at " + std::to_string(unheld.turnSpeed) + " m/s)");
        Check(stats.gripSpeed > 6.0f && stats.gripSpeed < stats.topSpeed && unheld.gripSpeed == unheld.topSpeed &&
                  radiusAt(yacht, 16.0f) > 1.4f * radiusAt(yacht, stats.gripSpeed) && radiusAt(unbound, 16.0f) < 1.25f * radiusAt(unbound, stats.gripSpeed),
              "past gripSpeed (" + std::to_string(stats.gripSpeed) + " m/s) its circle grows as the speed squared: r " + std::to_string(radiusAt(yacht, stats.gripSpeed)) +
                  " -> " + std::to_string(radiusAt(yacht, 16.0f)) + " m at 16 m/s; the rudder's alone " + std::to_string(radiusAt(unbound, 16.0f)) + " m");
    }

    // ---- a missed gate costs by how far from its middle: a boat taken straight through the line of gate 2, wide of it ----
    {
        game::BotSettings& settings = game::BotSettingsRef();
        const game::BotSettings before = settings;
        settings = game::BotSettings{};
        const auto missBy = [&track](float halfWidths)
        {
            physics::VesselSettings boat;
            physics::VesselHull hull;
            hull.settings = &boat;
            hull.halfLength = 5.1f;
            hull.halfBeam = 1.2f;
            hull.up = Math::float3(0.0f, 1.0f, 0.0f);
            game::RaceBot bot;
            bot.Start(); // on the course from the first frame, gate 1 ahead
            const std::vector<game::RaceGate>& gates = track.Gates();
            // Through gate 1 between its marks, then across gate 2's line `halfWidths` of its half width from its middle.
            for (int gate = 0; gate < 2; ++gate)
            {
                const game::RaceGate& g = gates[static_cast<std::size_t>(gate)];
                const Math::float2 through = g.center + g.across * (gate == 0 ? 0.0f : halfWidths * g.halfWidth);
                for (float along = -20.0f; along <= 20.0f; along += 0.5f)
                {
                    const Math::float2 at = through + g.along * along;
                    hull.position = Math::float3(at.x, 0.0f, at.y);
                    hull.forward = Math::float3(g.along.x, 0.0f, g.along.y);
                    hull.speed = 15.0f;
                    hull.velocity = Math::float3(g.along.x * 15.0f, 0.0f, g.along.y * 15.0f);
                    bot.Tick(track, hull, 1.0f / 30.0f, false);
                }
            }
            return bot.GetStatus();
        };
        const game::RaceBot::Status clean = missBy(0.5f);
        const game::RaceBot::Status justOut = missBy(1.3f);
        const game::RaceBot::Status wayOut = missBy(2.6f);
        Check(clean.gatesMissed == 0 && clean.missedWidths == 0.0f && clean.gatesPassed == 2, "between the marks is no miss: passed " + std::to_string(clean.gatesPassed));
        Check(justOut.gatesMissed == 1 && std::fabs(justOut.missedWidths - 1.3f) < 0.1f, "just outside a mark costs about one penalty: x" + std::to_string(justOut.missedWidths));
        Check(wayOut.gatesMissed == 1 && std::fabs(wayOut.missedWidths - 2.6f) < 0.15f && wayOut.missedWidths <= game::kMissWidthsMost,
              "twice as far from the gate's middle costs twice as much: x" + std::to_string(wayOut.missedWidths));
        settings = before;
    }

    // ---- coming round (2026-12-10): knocked round at its gate, a bot with a plan is brought round by its plan
    // (bot.backPlan); the coming-round rule drives only a bot that follows its line. That rule aims at a point -- the gate, or
    // 25 m before it -- which lay inside the boat's own circle: fast_boat_13 circled classic's gate 11, 30-80 m off the course,
    // till it was put back. What the plan saves is measured on the corner drill (docs/agents/race.md): a toy hull at a constant
    // speed has neither the plan's speeds nor its turn map, so this checks who drives. The arms: bot.backPlan 0 (as it was)
    // and bot.plan 0 (a bot by its line keeps the rule) ----
    {
        game::BotSettings& settings = game::BotSettingsRef();
        const game::BotSettings before = settings;
        const game::RaceGate& g = track.Gates()[0];
        struct Who { bool planned = false; bool recovering = false; };
        const auto knocked = [&track, &g, &settings](float backPlan, float plan)
        {
            settings = game::BotSettings{};
            settings.backPlan = backPlan;
            settings.plan = plan;
            physics::VesselSettings boat;
            physics::VesselHull hull;
            hull.settings = &boat;
            hull.halfLength = 5.1f;
            hull.halfBeam = 1.2f;
            hull.up = Math::float3(0.0f, 1.0f, 0.0f);
            game::RaceBot bot;
            bot.Start(); // on the course, gate 1 ahead
            // At rest, 1.5 m before gate 1, the bow back along the course: knocked round at it.
            const Math::float2 at = g.center - g.along * 1.5f;
            Who who;
            for (int frame = 0; frame < 30; ++frame)
            {
                hull.position = Math::float3(at.x, 0.0f, at.y);
                hull.forward = Math::float3(-g.along.x, 0.0f, -g.along.y);
                hull.speed = 0.0f;
                hull.velocity = Math::float3(0.0f, 0.0f, 0.0f);
                bot.Tick(track, hull, 1.0f / 30.0f, true);
                who.planned = bot.GetStatus().planned;
                who.recovering = bot.GetStatus().recovering;
            }
            return who;
        };
        const Who byPlan = knocked(1.0f, 1.0f);
        const Who ruled = knocked(0.0f, 1.0f);
        const Who byLine = knocked(1.0f, 0.0f);
        Check(byPlan.planned && !byPlan.recovering, "knocked round at its gate, a bot with a plan is brought round by its plan, not the coming-round rule");
        Check(ruled.planned && ruled.recovering, "the control arm (bot.backPlan 0): the coming-round rule overrides its plan");
        Check(!byLine.planned && byLine.recovering, "a bot that follows its line (bot.plan 0) still comes round by the rule");
        settings = before;
    }

    // ---- the lead line: too little water where the bow will be turns it to the deeper side; none on either: astern ----
    {
        game::BotSettings& settings = game::BotSettingsRef();
        const game::BotSettings before = settings;
        settings = game::BotSettings{};
        physics::VesselSettings boat;
        physics::VesselHull hull;
        hull.settings = &boat;
        hull.halfLength = 5.1f;
        hull.halfBeam = 1.2f;
        hull.up = Math::float3(0.0f, 1.0f, 0.0f);
        const game::RaceLine::Sample at = line.At(200.0f);
        hull.position = Math::float3(at.point.x, 0.0f, at.point.y);
        // In its bend as a boat is: the bow inside its way by the angle it slides at (bow along the line it would be a
        // boat that has not begun its turn, and the helm rightly puts the rudder over).
        const float slide = game::SlipAngle(boat, hull.halfLength, hull.rudderLever, 12.0f, at.curvature);
        const float bow = std::atan2(at.tangent.x, at.tangent.y) + (at.curvature > 0.0f ? slide : -slide);
        hull.forward = Math::float3(std::sin(bow), 0.0f, std::cos(bow));
        hull.speed = 12.0f;
        hull.velocity = Math::float3(at.tangent.x * 12.0f, 0.0f, at.tangent.y * 12.0f);
        game::RaceBot bot;
        const physics::VesselInput open = bot.Tick(track, hull, 1.0f / 60.0f, true);
        Check(std::fabs(open.rudder) < 0.9f && open.throttle > 0.0f && !bot.GetStatus().shoal,
              "over deep water, on its line, it runs ahead with the rudder near amidships: rudder " + std::to_string(open.rudder) + ", throttle " +
              std::to_string(open.throttle) + ", depth ahead " + std::to_string(bot.GetStatus().depthAhead));
        bot.SetSoundings(0.3f, 0.2f, 6.0f);
        const physics::VesselInput turn = bot.Tick(track, hull, 1.0f / 60.0f, true);
        Check(bot.GetStatus().shoal && turn.rudder == 1.0f && turn.throttle == 1.0f, "a shoal ahead and deep water to starboard: hard to starboard, the engine on");
        bot.SetSoundings(0.3f, 6.0f, 0.2f);
        Check(bot.Tick(track, hull, 1.0f / 60.0f, true).rudder == -1.0f, "deep water to port: hard to port");
        bot.SetSoundings(0.3f, 0.2f, 0.1f);
        const physics::VesselInput back = bot.Tick(track, hull, 1.0f / 60.0f, true);
        Check(back.throttle == -1.0f && bot.GetStatus().state == game::RaceBot::State::Reversing, "no water ahead or to either side: astern");
        settings = before;
    }

    // ---- the bot counts on ITS boat's numbers, and follows them the frame they change (a copy's own, --set vessel.*) ----
    {
        game::BotSettings& settings = game::BotSettingsRef();
        const game::BotSettings before = settings;
        settings = game::BotSettings{};
        // A tight round course, gates 24 m wide on a circle of 60 m: its bends, not the boat's top speed, set the line's speed.
        constexpr float kTight = 60.0f;
        game::RaceCourse tightCourse;
        for (int i = 0; i < 8; ++i)
        {
            const float bearing = 6.2831853f * static_cast<float>(i) / 8.0f;
            for (const float r : { kTight - 12.0f, kTight + 12.0f })
            {
                tightCourse.marks.push_back(game::RaceMark{ Math::float3(r * std::sin(bearing), 0.0f, r * std::cos(bearing)), i + 1 });
            }
        }
        game::RaceTrack tight;
        std::string tightReport;
        Check(tight.Build(tightCourse, tightReport), "a tight round course: " + tightReport);
        physics::VesselSettings boat; // small_yacht's numbers
        physics::VesselHull hull;
        hull.settings = &boat;
        hull.halfLength = 5.1f;
        hull.halfBeam = 1.2f;
        hull.up = Math::float3(0.0f, 1.0f, 0.0f);
        hull.position = Math::float3(kTight, 0.0f, 0.0f);
        hull.forward = Math::float3(0.0f, 0.0f, -1.0f);
        game::RaceBot bot;
        struct Seen
        {
            game::VesselStats stats;
            float slowest = 0.0f;
        };
        const auto look = [&bot, &tight, &hull]()
        {
            bot.Tick(tight, hull, 1.0f / 60.0f, false);
            return Seen{ bot.Stats(), bot.Line().SlowestSpeed() };
        };
        const Seen yacht = look();
        Check(bot.Line().Valid() && yacht.slowest < 0.95f * yacht.stats.topSpeed && yacht.slowest > 3.0f, // under half its top speed since 2026-11-12: slower turns tighter
              "on a 60 m circle the bends set the line's speed: " + std::to_string(yacht.slowest) + " of " + std::to_string(yacht.stats.topSpeed) + " m/s");
        boat.rudderForce *= 2.0f;
        boat.sideGrip *= 2.0f; // flat out the grip sets the circle: the rudder alone would not tighten it
        const Seen agile = look();
        Check(agile.stats.turnRadius < 0.9f * yacht.stats.turnRadius && agile.slowest > 1.05f * yacht.slowest,
              "twice the rudder and the grip, the same bot the next frame: a tighter circle (" + std::to_string(agile.stats.turnRadius) + " m, was " +
              std::to_string(yacht.stats.turnRadius) + ") and faster bends (" + std::to_string(agile.slowest) + " m/s)");
        boat.thrust *= 1.5f;
        const Seen strong = look();
        Check(strong.stats.topSpeed > 1.2f * agile.stats.topSpeed && strong.slowest >= agile.slowest,
              "half as much thrust again: a top speed of " + std::to_string(strong.stats.topSpeed) + " m/s (was " + std::to_string(agile.stats.topSpeed) + ")");
        boat = physics::VesselSettings{};
        const Seen again = look();
        Check(again.stats.topSpeed == yacht.stats.topSpeed && again.slowest == yacht.slowest, "its numbers back: the line it had");
        // A level caps the straights, not the bends (2026-11-12: slowed in a bend these boats lose their rudder's wash, and
        // the owner's easy and medium bots missed 4 and 6 gates of reef's slalom): an easy bot asks a bend what a hard one does.
        {
            game::RaceBot easy;
            easy.SetDifficulty(game::BotDifficulty::Easy);
            game::RaceBot hard;
            easy.Start(); // on the course from the first frame: a bot coming onto it runs at its circle's speed
            hard.Start();
            easy.Tick(tight, hull, 1.0f / 60.0f, false);
            hard.Tick(tight, hull, 1.0f / 60.0f, false);
            const float cap = settings.easyPace * easy.Stats().topSpeed;
            Check(easy.GetStatus().target <= cap + 1e-3f && std::fabs(easy.GetStatus().target - std::min(hard.GetStatus().target, cap)) < 1e-3f,
                  "an easy bot's speed is the hard one's under its cap: " + std::to_string(easy.GetStatus().target) + " / " + std::to_string(hard.GetStatus().target) +
                      " m/s, the cap " + std::to_string(cap));
            Check(hard.GetStatus().target < cap, "and in this bend (60 m) the hard one is under the cap: the bend is the same for both");
            game::RaceBot easyOpen;
            easyOpen.SetDifficulty(game::BotDifficulty::Easy);
            game::RaceBot hardOpen;
            physics::VesselHull open = hull;
            open.position = Math::float3(kRadius, 0.0f, 0.0f);
            easyOpen.Start();
            hardOpen.Start();
            easyOpen.Tick(track, open, 1.0f / 60.0f, false);
            hardOpen.Tick(track, open, 1.0f / 60.0f, false);
            Check(hardOpen.GetStatus().target > cap + 1.0f && std::fabs(easyOpen.GetStatus().target - cap) < 1e-3f,
                  "on the 150 m circle the hard bot runs flat out and the easy one at its cap: " + std::to_string(hardOpen.GetStatus().target) + " / " +
                      std::to_string(easyOpen.GetStatus().target) + " m/s");
            // The bot's memory (2026-11-12): what its boat has really turned at stands in for the model. A turn map that
            // says the boat makes r 200 at every speed takes the 150 m circle slower the next frame; without it, the line
            // it had.
            game::BotMemory poor;
            for (float v = 2.0f; v <= 20.0f; v += 0.5f) { poor.LearnTurn(v, 1.0f / 200.0f, 5.0f); }
            game::RaceBot taught;
            taught.SetMemory(&poor);
            taught.Start();
            taught.Tick(track, open, 1.0f / 60.0f, false);
            const float model = hardOpen.Line().SlowestSpeed();
            const float learned = taught.Line().SlowestSpeed();
            Check(poor.TrustedBins() > 15 && learned < 0.9f * model, "a turn map of r 200 takes the 150 m circle slower: " + std::to_string(learned) + " m/s, the model " +
                                                                        std::to_string(model));
            taught.SetMemory(nullptr);
            taught.Tick(track, open, 1.0f / 60.0f, false);
            Check(std::fabs(taught.Line().SlowestSpeed() - model) < 1e-3f, "and with no memory the model's line again: " + std::to_string(taught.Line().SlowestSpeed()));
        }
        // ---- the bot's memory itself: the turn map between its bins, the file ----
        {
            game::BotMemory memory;
            float curvature = 0.0f;
            Check(memory.TurnTrust(10.0f, &curvature) == 0.0f && memory.Version() == 0, "an empty turn map trusts nothing");
            for (int i = 0; i < 300; ++i) { memory.LearnTurn(10.0f, 1.0f / 65.0f, 1.0f / 60.0f); } // 5 s hard over at 10 m/s: r 65
            const float trust = memory.TurnTrust(10.0f, &curvature);
            Check(trust > 0.99f && std::fabs(1.0f / curvature - 65.0f) < 0.5f && memory.TurnTrust(13.0f, nullptr) == 0.0f && memory.TurnTrust(10.5f, nullptr) < 0.6f &&
                      memory.Version() > 0,
                  "5 s at 10 m/s: r " + std::to_string(1.0f / curvature) + " m trusted there (" + std::to_string(trust) + "), half way to 11 m/s half of it, nothing at 13");
            const int version = memory.Version();
            for (int i = 0; i < 60; ++i) { memory.LearnTurn(10.0f, 1.0f / 65.2f, 1.0f / 60.0f); }
            Check(memory.Version() == version, "a map that hardly moves keeps its version (the line is not rebuilt for it)");
            // R18.7: a writable path stays in its folder, so the file goes where a game's own would -- into a user folder
            // of this check's (the Shipping road, <user>/saved/<rel>) -- and an absolute path is refused.
            const std::filesystem::path user = std::filesystem::temp_directory_path() / ("tc_bot_memory_" + std::to_string(::GetCurrentProcessId()));
            std::error_code ec;
            std::filesystem::remove_all(user, ec);
            vfs::SetUserDirectory(user);
            game::BotMemory saved;
            saved.Load("bot_memory_check.json"); // nothing there: its path, nothing in it
            for (int i = 0; i < 300; ++i) { saved.LearnTurn(10.0f, 1.0f / 65.0f, 1.0f / 60.0f); }
            Check(saved.Dirty() && saved.Save() && !saved.Dirty(), "written");
            game::BotMemory outside;
            outside.Load((user / "outside.json").string());
            for (int i = 0; i < 300; ++i) { outside.LearnTurn(10.0f, 1.0f / 65.0f, 1.0f / 60.0f); }
            Check(!outside.Save() && !std::filesystem::exists(user / "outside.json"), "an absolute path is refused (R18.7), nothing written");
            vfs::SetUserDirectory({});
            const std::string file = (user / "saved" / "bot_memory_check.json").string();
            game::BotMemory read;
            float readCurvature = 0.0f;
            Check(read.Load(file) && read.TurnTrust(10.0f, &readCurvature) > 0.99f && std::fabs(readCurvature - 1.0f / 65.0f) < 1e-5f,
                  "read back the same: " + read.Describe());
            std::filesystem::remove_all(user, ec);
        }
        // ---- what the bot sees (RacePlanner): a path from the boat through the next gates, the fastest its boat can sail ----
        {
            const auto gateAt = [](float x, float z, float ax, float az, float half)
            {
                game::PlanGate gate;
                gate.center = Math::float2(x, z);
                gate.along = Math::float2(ax, az).Normalized();
                gate.across = Math::float2(gate.along.y, -gate.along.x);
                gate.halfWindow = half;
                return gate;
            };
            game::PlanBoat sailor;
            sailor.position = Math::float2(0.0f, 0.0f);
            sailor.way = Math::float2(0.0f, 1.0f);
            sailor.speed = 15.0f;
            sailor.cap = 16.0f;
            sailor.topSpeed = 16.0f;
            sailor.accel = 3.0f;
            sailor.brake = 2.0f;
            sailor.reach = 1.0f / 25.0f;
            sailor.speedFor = [](float bend) { return std::clamp(std::sqrt(2.5f / std::max(bend, 1e-6f)), 8.0f, 16.0f); }; // a 0.25 g boat
            const std::vector<game::PlanRival> none;
            // A straight row: straight through, at its speed.
            const std::vector<game::PlanGate> row = { gateAt(0, 60, 0, 1, 6), gateAt(0, 120, 0, 1, 6), gateAt(0, 180, 0, 1, 6), gateAt(0, 240, 0, 1, 6) };
            const game::RacePlan straight = game::PlanThroughGates(sailor, row, none, {});
            float worstOffset = 0.0f;
            for (const float o : straight.offsets) { worstOffset = std::max(worstOffset, std::fabs(o)); }
            Check(straight.valid && worstOffset < 0.5f && straight.penalty < 1e-3f && std::fabs(straight.Length() - 240.0f) < 1.0f && straight.seconds < 240.0f / 15.0f,
                  "a straight row: straight through (" + std::to_string(worstOffset) + " m off), " + std::to_string(straight.seconds) + " s");
            // A right angle (to starboard: +x) in four gates 12 m wide: the gates' width used -- out wide on the way in,
            // the apex inside -- faster than through their middles, and nothing it cannot do.
            const std::vector<game::PlanGate> corner = { gateAt(0, 80, 0, 1, 6), gateAt(20, 125, 1, 1, 6), gateAt(65, 145, 1, 0, 6), gateAt(130, 145, 1, 0, 6) };
            sailor.speed = 12.0f;
            const game::RacePlan middle = game::EvaluatePlan(sailor, corner, none, std::vector<float>(4, 0.0f));
            const game::RacePlan best = game::PlanThroughGates(sailor, corner, none, {});
            float usedWindow = 0.0f;
            for (const float o : best.offsets) { usedWindow = std::max(usedWindow, std::fabs(o)); }
            Check(best.seconds + best.penalty < middle.seconds + middle.penalty - 0.05f && usedWindow > 2.0f,
                  "a right angle: " + std::to_string(best.seconds + best.penalty) + " s using the gates' width (" + std::to_string(usedWindow) + " m off a middle) against " +
                      std::to_string(middle.seconds + middle.penalty) + " s through the middles");
            sailor.speed = 16.0f;
            const game::RacePlan fast = game::PlanThroughGates(sailor, corner, none, {});
            float slowest = 1.0e9f;
            for (const float v : fast.speed) { slowest = std::min(slowest, v); }
            Check(slowest < 14.0f && fast.speed.front() == 16.0f, "from 16 m/s it brakes for the bend: " + std::to_string(slowest) + " m/s at the slowest");
            // Too fast for a hairpin it cannot brake for: that costs; at a lower speed less.
            const std::vector<game::PlanGate> hairpin = { gateAt(0, 40, 0, 1, 4), gateAt(30, 60, 1, 0, 4), gateAt(40, 40, 0, -1, 4) };
            sailor.speed = 16.0f;
            const game::RacePlan hot = game::PlanThroughGates(sailor, hairpin, none, {});
            sailor.speed = 8.0f;
            const game::RacePlan cool = game::PlanThroughGates(sailor, hairpin, none, {});
            Check(hot.penalty > 1.0f && cool.penalty < hot.penalty, "into a hairpin at 16 m/s it cannot brake in time: " + std::to_string(hot.penalty) + " s of penalty, at 8 m/s " +
                                                                        std::to_string(cool.penalty));
            // A rival lying still in the middle of the next gate: the plan goes by it, on one side of the window.
            sailor.speed = 12.0f;
            const std::vector<game::PlanRival> blocker = { game::PlanRival{ Math::float2(0.0f, 60.0f), Math::float2(0.0f, 0.0f), 8.0f, false } };
            const game::RacePlan round = game::PlanThroughGates(sailor, row, blocker, {});
            const game::RacePlan through = game::EvaluatePlan(sailor, row, blocker, std::vector<float>(4, 0.0f));
            Check(std::fabs(round.offsets[0]) > 3.0f && round.penalty < through.penalty, "a boat lying in the next gate's middle: passed " + std::to_string(round.offsets[0]) +
                                                                                          " m off it, penalty " + std::to_string(round.penalty) + " against " +
                                                                                          std::to_string(through.penalty) + " through it");
            // The arm: a rival that will have gone by the time it gets there costs nothing.
            const std::vector<game::PlanRival> gone = { game::PlanRival{ Math::float2(-200.0f, 60.0f), Math::float2(0.0f, 0.0f), 8.0f, false } };
            // A buoy standing between two gates on the straight path: the plan goes round it, a boat there 10 s from now does
            // not move it (only marks count all along the path).
            const std::vector<game::PlanRival> buoy = { game::PlanRival{ Math::float2(0.0f, 150.0f), Math::float2(0.0f, 0.0f), 5.0f, true } };
            const game::RacePlan rounded = game::PlanThroughGates(sailor, row, buoy, {});
            float nearest = 1.0e9f;
            for (const Math::float2& at : rounded.points) { nearest = std::min(nearest, (at - Math::float2(0.0f, 150.0f)).Length()); }
            Check(nearest > 2.5f, "a buoy between two gates on its way: passed " + std::to_string(nearest) + " m off");
            Check(game::PlanThroughGates(sailor, row, gone, {}).penalty < 1e-3f, "a boat far off costs nothing");
        }
        boat.mass *= 1.5f;
        const Seen heavy = look();
        Check(heavy.stats.topSpeed == yacht.stats.topSpeed && heavy.stats.braking < yacht.stats.braking && heavy.slowest <= yacht.slowest + 1e-3f,
              "half as heavy again: the same top speed, it slows less with the engine off and takes the bends no faster (its grip is a share of its weight, its rudder turns it less): " +
              std::to_string(heavy.slowest) + " m/s");
        settings = before;
    }

    // ---- the card dragged: one bar to a new value, the boat's numbers found for it, the other three bars held ----
    {
        Check(EditorActionRegistry::Builtin().Find("setBoatCard") != nullptr, "setBoatCard is a registered action");
        const physics::VesselSettings yacht; // small_yacht's numbers
        constexpr float kHalf = 5.1f, kLever = 3.1f, kDraft = 0.38f;
        const game::VesselCard card = game::CardOf(yacht, kHalf, kLever, kDraft);
        const auto within = [](float a, float b, float share) { return std::fabs(a - b) <= share * std::max(std::fabs(b), 1e-3f); };
        const auto describe = [](const game::VesselCard& c)
        {
            return std::to_string(c.topSpeed * 1.94384f) + " kn, " + std::to_string(c.toPlane) + " s, " + std::to_string(c.circle) + " m, " +
                   std::to_string(c.seaKeeping * 100.0f) + " %";
        };
        Check(within(game::SeaKeeping(yacht.mass, kDraft), card.seaKeeping, 1e-6f) && within(card.circle, 2.0f * game::StatsOf(yacht, kHalf, kLever).turnRadius, 1e-5f),
              "the card is the stats' and the sea keeping bar's: " + describe(card));
        struct Arm
        {
            const char* what;
            float game::VesselCard::* bar;
            float to;
        };
        const Arm arms[] = {
            { "the top speed +10 %", &game::VesselCard::topSpeed, card.topSpeed * 1.1f },
            { "20 kn a second sooner", &game::VesselCard::toPlane, card.toPlane - 1.0f },
            { "a circle 30 % tighter", &game::VesselCard::circle, card.circle * 0.7f },
            { "sea keeping +10 points (heavier)", &game::VesselCard::seaKeeping, card.seaKeeping + 0.1f },
        };
        for (const Arm& arm : arms)
        {
            physics::VesselSettings boat = yacht;
            game::VesselCard want = card;
            want.*(arm.bar) = arm.to;
            const game::VesselCard got = game::SolveCard(boat, kHalf, kLever, kDraft, want);
            const game::VesselCard again = game::CardOf(boat, kHalf, kLever, kDraft);
            Check(within(got.topSpeed, want.topSpeed, 0.005f) && within(got.toPlane, want.toPlane, 0.01f) && within(got.circle, want.circle, 0.01f) &&
                      within(got.seaKeeping, want.seaKeeping, 0.005f) && within(again.toPlane, got.toPlane, 1e-5f),
                  std::string(arm.what) + ": that bar moves, the other three stay -- wanted " + describe(want) + ", got " + describe(got));
        }
        {
            physics::VesselSettings heavy = yacht;
            game::VesselCard want = card;
            want.seaKeeping += 0.1f;
            game::SolveCard(heavy, kHalf, kLever, kDraft, want);
            // The grip is a share of the weight, so a heavier hull flat out needs little more of it or of the rudder.
            Check(heavy.mass > yacht.mass * 1.25f && heavy.thrust > yacht.thrust && heavy.rudderForce > 0.9f * yacht.rudderForce,
                  "a heavier boat gets the thrust that keeps its acceleration, and its circle is held: " + std::to_string(heavy.mass) + " kg, " +
                      std::to_string(heavy.thrust) + " N, rudder " + std::to_string(heavy.rudderForce) + ", grip " + std::to_string(heavy.sideGrip));
            physics::VesselSettings rocket = yacht;
            want = card;
            want.toPlane = 0.05f;
            const game::VesselCard got = game::SolveCard(rocket, kHalf, kLever, kDraft, want);
            Check(std::isfinite(got.toPlane) && got.toPlane > 0.05f && rocket.thrust <= 1.0e7f && within(got.topSpeed, card.topSpeed, 0.005f),
                  "a bar out of reach stops where its number's range does, the others held: " + describe(got));
        }
    }

    // ---- a copy's own numbers: setVessel writes them into the level over its asset's, key by key, and undoes ----
    {
        const std::string asset = "models/police_boat/police_boat.mesh.json";
        if (!std::filesystem::exists(asset))
        {
            std::printf("  (police_boat not on disk: setVessel's document road skipped)\n");
            return;
        }
        Check(EditorActionRegistry::Builtin().Find("setVessel") != nullptr, "setVessel is a registered action");
        EditorObject police;
        police.id = ctx.document.AllocateId();
        police.name = "police_boat 001";
        police.type = "staticMesh";
        police.properties = nlohmann::json{ { "mesh", asset } };
        ctx.document.Add(police);
        const auto object = [&ctx, &police]() -> const EditorObject& { return *ctx.document.Find(police.id); };
        const physics::VesselSettings fromAsset = SetVesselTuneCommand::AssetSettings(object());
        Check(SetVesselTuneCommand::IsVessel(object()) && fromAsset.mass == 7500.0f && fromAsset.thrust == 25500.0f,
              "the copy is a boat by its asset's mesh.json: " + std::to_string(fromAsset.mass) + " kg, " + std::to_string(fromAsset.thrust) + " N");
        const auto run = [&actionCtx](const std::string& params, EditorCommandStack& stack, std::string& status)
        {
            std::string error;
            EditorIntent intent;
            const bool parsed = intentschema::ParseAnswer(
                R"({"kind":"command","action":"setVessel","target":{"filter":["police_boat"]},"params":)" + params + "}", intent, error);
            Check(parsed, "a setVessel answer parses: " + error);
            const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
            return ExecuteIntent(actionCtx, stack, preview, status); // not executable: false, and the preview's problem in `status`
        };
        EditorCommandStack stack;
        std::string status;
        Check(run(R"({"key":"thrust","value":30000})", stack, status), "setVessel thrust: " + status);
        const nlohmann::json resolved = SceneObjectFactory::ResolveMeshAsset(object().properties);
        Check(object().properties["vessel"] == nlohmann::json{ { "thrust", 30000.0f } }, "the level keeps the one number: " + object().properties.dump());
        Check(resolved["vessel"]["thrust"] == 30000.0f && resolved["vessel"]["mass"] == 7500.0f && resolved["vessel"].contains("propeller"),
              "and the copy is its asset's boat with it: the rest key by key from the mesh.json");
        Check(SetVesselTuneCommand::EffectiveSettings(object()).thrust == 30000.0f, "what it does");
        Check(run(R"({"key":"draft","value":0.5})", stack, status) == false && status.find("thrust") != std::string::npos &&
                  status.find("draft") == std::string::npos,
              "how it floats is the hull's, not a copy's -- the keys a copy may say do not hold it: " + status);
        Check(run(R"({"key":"rudderForce","value":180})", stack, status), status);
        Check(stack.HistorySize() == 2 && object().properties["vessel"].size() == 2, "two numbers, two undo entries");
        Check(run(R"({"key":"thrust","value":25500})", stack, status) && !object().properties["vessel"].contains("thrust"),
              "back at the asset's number the copy says nothing of its own: " + object().properties.dump());
        Check(run(R"({"key":"rudderForce","value":180})", stack, status) == false && status.find("Nothing changes") != std::string::npos,
              "the same number again changes nothing and leaves no undo entry: " + status);
        Check(run(R"({"reset":true})", stack, status) && !object().properties.contains("vessel"), "reset takes every number back: " + status);
        Check(run(R"({"key":"mass","value":2000000})", stack, status) && object().properties["vessel"]["mass"] == 1000000.0f &&
                  status.find("clamped") != std::string::npos,
              "a number past its range is clamped and says so: " + status);
        while (stack.CanUndo()) { stack.Undo(ctx); }
        Check(!object().properties.contains("vessel"), "undo all the way: the level as it was -- " + object().properties.dump());
        ctx.document.Remove(police.id);
    }
}

// Plan L: the night lamps' switch on its own -- no editor. Settled at the first frame, a delay and a warm-up after
// the sun crosses, out at once, instant when the clock is set by hand, and the delay continuous in position (a lamp
// and its bulb together).
void TestNightLampsSwitch()
{
    NightLamps lamps;
    NightLamps::Params p;
    p.randomDelaySec = 0.0f;
    p.turnOnFlicker = 0.0f;
    const Math::float3 here(3.0f, 1.0f, -7.0f);
    Check(lamps.Tick(0.016, 20.0f, false, p) && !lamps.Night(), "the first frame settles: day");
    Check(lamps.Level(LampSwitch::Night, here) == 0.0f && lamps.Level(LampSwitch::Day, here) == 1.0f &&
          lamps.Level(LampSwitch::Always, here) == 1.0f, "by day a night lamp is off, a day lamp and an always one on");
    Check(!lamps.Tick(0.016, 0.5f, false, p), "nothing switches while the sun is above the switch elevation");
    Check(lamps.Tick(0.016, -0.5f, false, p) && lamps.Night(), "the sun under the horizon switches to night");
    Check(lamps.Level(LampSwitch::Night, here) == 0.0f, "a night lamp starts its warm-up from 0");
    Check(lamps.Level(LampSwitch::Day, here) == 0.0f, "a day lamp goes out at once");
    lamps.Tick(0.75, -1.0f, false, p);
    const float half = lamps.Level(LampSwitch::Night, here);
    Check(std::fabs(half - std::pow(0.5f, p.turnOnExponent)) < 1.0e-4f,
          "half-way through Turn On it stands at 0.5^exponent: " + std::to_string(half));
    lamps.Tick(1.0, -1.5f, false, p);
    Check(lamps.Level(LampSwitch::Night, here) == 1.0f, "and is full once Turn On has passed");
    Check(lamps.Tick(0.016, 5.0f, true, p) && !lamps.Night() && lamps.Level(LampSwitch::Night, here) == 0.0f &&
          lamps.Level(LampSwitch::Day, here) == 1.0f, "a clock set by hand switches everything at once");

    // The delay: up to randomDelaySec, a smooth function of where the lamp stands.
    NightLamps delayed;
    p.randomDelaySec = 1.0f;
    delayed.Tick(0.016, 10.0f, false, p);
    delayed.Tick(0.016, -1.0f, false, p);
    delayed.Tick(1.0, -1.0f, false, p); // 1 s in: mid warm-up for most
    float maxLevelAfterTurnOn = 1.0f, maxGap = 0.0f;
    for (int i = 0; i < 40; ++i)
    {
        const Math::float3 lamp(static_cast<float>(i) * 7.3f, 0.0f, static_cast<float>(i) * -3.1f);
        const Math::float3 bulb = lamp + Math::float3(0.2f, 0.25f, 0.1f);
        maxGap = std::max(maxGap, std::fabs(delayed.Level(LampSwitch::Night, lamp) - delayed.Level(LampSwitch::Night, bulb)));
    }
    float spread = 0.0f; // do lamps along a street come on at different moments?
    {
        NightLamps probe;
        probe.Tick(0.016, 10.0f, false, p);
        probe.Tick(0.016, -1.0f, false, p);
        probe.Tick(1.2, -1.0f, false, p); // 1.2 s in: each lamp is somewhere in its warm-up
        float lo = 1.0f, hi = 0.0f;
        for (int i = 0; i < 40; ++i)
        {
            const float l = probe.Level(LampSwitch::Night, Math::float3(static_cast<float>(i) * 20.0f, 0.0f, 0.0f));
            lo = std::min(lo, l);
            hi = std::max(hi, l);
        }
        spread = hi - lo;
        probe.Tick(1.5, -1.0f, false, p); // 2.7 s: past the longest delay (1) plus Turn On (1.5)
        for (int i = 0; i < 40; ++i)
        {
            maxLevelAfterTurnOn = std::min(maxLevelAfterTurnOn,
                probe.Level(LampSwitch::Night, Math::float3(static_cast<float>(i) * 20.0f, 0.0f, 0.0f)));
        }
    }
    Check(maxGap < 0.1f, "a lamp and the bulb 0.3 m from it warm up together: gap " + std::to_string(maxGap));
    Check(spread > 0.3f, "a street's lamps 20 m apart do not: spread " + std::to_string(spread));
    Check(maxLevelAfterTurnOn == 1.0f, "every lamp is full after the longest delay and the warm-up");

    // The time of day's hand-set flag survives the zero-length Ticks SetTimeOfDay / ApplyTimeOfDay make.
    TimeOfDay tod;
    TimeOfDaySettings s;
    s.present = true;
    s.timeHours = 17.0f;
    s.animate = true;
    DirectionalLight scene, sky;
    tod.Reset(s, TimeOfDaySettingsJson::DefaultSun());
    tod.Tick(0.0f, scene, sky);
    Check(tod.TakeClockSetByHand(), "a level load is a clock set by hand -- seen after the load's own zero Tick");
    tod.Tick(0.016f, scene, sky);
    Check(!tod.TakeClockSetByHand(), "a running clock is not");
    tod.SettingsRef().timeHours = 21.0f;
    tod.Tick(0.016f, scene, sky);
    Check(tod.TakeClockSetByHand(), "a time written from outside (--set, the slider) is");
}

// Plan L: setOnAt writes "onAt" on lights (their environment properties) and only there it means something here --
// the palms do not glow, so they are refused and the refusal says why; one undo entry; undo takes the key away.
// Lights are environment objects: an action reaches them through the selection, as every other one does.
void TestLampsComeOnAtNight(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    Check(EditorActionRegistry::Builtin().Find("setOnAt") != nullptr, "setOnAt is a registered action");
    ctx.selection.SetOrdered({ EditorObjectId{ 920 }, EditorObjectId{ 921 } }, EditorObjectId{ 920 });
    std::string error;
    EditorIntent intent;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"setOnAt","target":{"scope":"selected"},"params":{"onAt":"night"}})",
        intent, error), "a setOnAt answer parses: " + error);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable && preview.targets.size() == 2, "setOnAt previews the two lights: " + preview.problem);
    EditorCommandStack stack;
    std::string status;
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(stack.HistorySize() == 1, "two lamps are ONE history entry");
    Check(status.find("2 light") != std::string::npos, "and it says what it switched: " + status);
    for (const EditorObject& light : ctx.document.Environment())
    {
        Check(light.properties.value("onAt", std::string()) == "night", "each light now comes on at night: " + light.name);
    }
    stack.Undo(ctx);
    for (const EditorObject& light : ctx.document.Environment())
    {
        Check(light.properties.find("onAt") == light.properties.end(), "undo takes the key away: " + light.name);
    }

    ctx.selection.Clear();
    EditorIntent palms;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"setOnAt","target":{"filter":["palm"]},"params":{"onAt":"night"}})",
        palms, error), "setOnAt on the palms parses: " + error);
    const EditorIntentPreview palmPreview = BuildIntentPreview(actionCtx, palms);
    status.clear();
    Check(!ExecuteIntent(actionCtx, stack, palmPreview, status) && status.find("glow") != std::string::npos,
          "palms that do not glow are refused, and the refusal says why: " + status);
}

// EditorActionDesc::reachesLights: `move` reaches a light by its NAME (nothing over MCP can select one), writes its
// "position" property through the Inspector's command, a light and a palm in one phrase are ONE history entry, and undo
// puts the light back. Every other verb still does not see lights: a "Porch" delete finds nothing.
void TestMoveReachesLights(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    ctx.selection.Clear();
    const auto position = [&](std::uint64_t id)
    {
        for (const EditorObject& light : ctx.document.Environment())
        {
            if (light.id.value == id) { return light.properties.at("position"); }
        }
        return Json();
    };
    const auto preview = [&](const char* answer)
    {
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(answer, intent, error), std::string("parses: ") + error);
        return BuildIntentPreview(actionCtx, intent);
    };

    const EditorIntentPreview porch = preview(
        R"({"kind":"command","action":"move","target":{"filter":["Porch"]},"params":{"value":[0.5,0,-1]}})");
    Check(porch.executable && porch.targets.size() == 1 && porch.targets[0].value == 920,
          "move reaches the porch light by its name: " + porch.problem);
    EditorCommandStack stack;
    std::string status;
    Check(ExecuteIntent(actionCtx, stack, porch, status), status);
    Check(stack.HistorySize() == 1 && status.find("1 light") != std::string::npos, "one entry, and it says so: " + status);
    Check(position(920) == Json::array({ 1.5, 2.0, 2.0 }), "the porch light moved by the value: " + position(920).dump());
    Check(position(921) == Json::array({ 1.0, 2.0, 3.0 }), "the street light stayed");
    stack.Undo(ctx);
    Check(position(920) == Json::array({ 1.0, 2.0, 3.0 }), "undo puts the porch light back: " + position(920).dump());

    const EditorIntentPreview both = preview(
        R"({"kind":"command","action":"move","target":{"filter":["Light","palm"]},"params":{"value":[0,1,0]}})");
    Check(both.executable && both.targets.size() == 5, "two lights and three palms: " + both.problem);
    EditorCommandStack bothStack;
    status.clear();
    Check(ExecuteIntent(actionCtx, bothStack, both, status), status);
    Check(bothStack.HistorySize() == 1 && status.find("2 lights and 3 objects") != std::string::npos,
          "lights and palms are ONE history entry: " + status);
    Check(position(921) == Json::array({ 1.0, 3.0, 3.0 }), "the street light rose a metre");
    bothStack.Undo(ctx);
    Check(position(921) == Json::array({ 1.0, 2.0, 3.0 }), "and undo brings it down");

    // A light's level name lives in its properties (the entity is "Spot Light 3"); the filter finds it by that too.
    const EditorIntentPreview ring = preview(
        R"({"kind":"command","action":"move","target":{"filter":["ring spot"]},"params":{"value":[0,0,1]}})");
    Check(ring.executable && ring.targets.size() == 1 && ring.targets[0].value == 921,
          "move reaches a light by the name the level gave it: " + ring.problem);

    const EditorIntentPreview remove = preview(R"({"kind":"command","action":"delete","target":{"filter":["Porch"]}})");
    Check(!remove.executable, "delete does not reach lights by name");
}

// setLight retunes lights that exist, reached by name: absolute lumens and a reach on one, a scale on two that keeps
// their own ratio (one history entry, undo puts both back), a spot's reach is its range, and a palm is refused.
void TestSetLightRetunes(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    ctx.selection.Clear();
    Check(EditorActionRegistry::Builtin().Find("setLight") != nullptr, "setLight is a registered action");
    const auto property = [&](std::uint64_t id, const char* key)
    {
        for (const EditorObject& light : ctx.document.Environment())
        {
            if (light.id.value == id) { return light.properties.value(key, Json()); }
        }
        return Json();
    };
    const auto preview = [&](const char* answer)
    {
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(answer, intent, error), std::string("parses: ") + error);
        return BuildIntentPreview(actionCtx, intent);
    };

    EditorCommandStack stack;
    std::string status;
    const EditorIntentPreview porch = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Porch"]},"params":{"lumens":12,"radius":9}})");
    Check(porch.executable && porch.targets.size() == 1 && porch.targets[0].value == 920,
          "setLight reaches the porch light by its name: " + porch.problem);
    Check(ExecuteIntent(actionCtx, stack, porch, status), status);
    Check(property(920, "luminousFluxLm") == Json(12.0f) && property(920, "radius") == Json(9.0f),
          "the porch light is a candle reaching 9 m: " + property(920, "luminousFluxLm").dump());
    Check(property(921, "luminousFluxLm") == Json(3000.0), "the street light stayed");
    stack.Undo(ctx);
    Check(property(920, "luminousFluxLm") == Json(3000.0) && property(920, "radius") == Json(6.0), "undo puts it back");

    const EditorIntentPreview both = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Light"]},"params":{"scale":0.5,"radius":20}})");
    Check(both.executable && both.targets.size() == 2, "the two lights: " + both.problem);
    EditorCommandStack bothStack;
    status.clear();
    Check(ExecuteIntent(actionCtx, bothStack, both, status), status);
    Check(bothStack.HistorySize() == 1 && status.find("2 light") != std::string::npos, "ONE entry, and it says so: " + status);
    Check(property(920, "luminousFluxLm") == Json(1500.0f) && property(921, "luminousFluxLm") == Json(1500.0f),
          "each at half its own flux");
    Check(property(921, "range") == Json(20.0f) && property(921, "radius") == Json(6.0), "a spot's reach is its range");
    bothStack.Undo(ctx);
    Check(property(921, "luminousFluxLm") == Json(3000.0) && property(921, "range") == Json(14.0), "undo puts the spot back");

    const EditorIntentPreview palms = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["palm"]},"params":{"lumens":12}})");
    status.clear();
    Check(!ExecuteIntent(actionCtx, stack, palms, status) && status.find("point and spot") != std::string::npos,
          "palms are not lights, and the refusal says so: " + status);
    const EditorIntentPreview nothing = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Porch"]},"params":{}})");
    status.clear();
    Check(!ExecuteIntent(actionCtx, stack, nothing, status) && status.find("needs") != std::string::npos,
          "a setLight that changes nothing is refused: " + status);
    // A point light's flicker: the amplitude given, a candle's 3 Hz when no frequency is, its own seed; a spot has none.
    const EditorIntentPreview flick = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Light"]},"params":{"flicker":0.15}})");
    EditorCommandStack flickStack;
    status.clear();
    Check(ExecuteIntent(actionCtx, flickStack, flick, status) && status.find("flicker") != std::string::npos,
          "setLight flicker runs and says so: " + status);
    const Json porchFlicker = property(920, "flicker");
    Check(porchFlicker.is_object() && porchFlicker.value("amplitude", 0.0f) == 0.15f &&
          porchFlicker.value("frequencyHz", 0.0f) == 3.0f && porchFlicker.value("seed", 0) > 0,
          "the porch light flickers +/-15 % at 3 Hz with its own seed: " + porchFlicker.dump());
    Check(property(921, "flicker").is_null(), "the spot does not flicker");
    flickStack.Undo(ctx);
    Check(property(920, "flicker").is_null(), "undo takes the flicker away");

    // UE's Source Radius: how big the light is for VSM's rays. On point and spot alike, in the object's own key, and a negative one refused.
    const EditorIntentPreview sized = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Light"]},"params":{"sourceRadius":0.02}})");
    EditorCommandStack sizedStack;
    status.clear();
    Check(ExecuteIntent(actionCtx, sizedStack, sized, status) && status.find("source radius") != std::string::npos,
          "setLight sourceRadius runs and says so: " + status);
    Check(property(920, "sourceRadius").is_number() && property(921, "sourceRadius").is_number(), "both lights carry the source radius");
    sizedStack.Undo(ctx);
    Check(property(920, "sourceRadius").is_null(), "undo takes the source radius away");
    const EditorIntentPreview negative = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Light"]},"params":{"sourceRadius":-1}})");
    status.clear();
    Check(!ExecuteIntent(actionCtx, sizedStack, negative, status), "a negative source radius is refused: " + status);

    // The values a light already has: said so, not "Changed ... -- failed".
    const EditorIntentPreview same = preview(
        R"({"kind":"command","action":"setLight","target":{"filter":["Porch"]},"params":{"radius":6}})");
    status.clear();
    Check(!ExecuteIntent(actionCtx, stack, same, status) && status.find("already have") != std::string::npos,
          "a light already as asked is reported as such: " + status);
}

// addLights creates point and spot lights where it is told, with the fields it is given and the
// Create > Light defaults for the rest, as ONE undo entry -- the candles of a dressed room were the
// first thing MCP could place and not light.
void TestAddLightsIsExact(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    const EditorActionDesc& addLights = *EditorActionRegistry::Builtin().Find("addLights");
    std::string error;

    EditorIntent intent;
    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"addLights","target":{},"params":{"group":"Candles","items":[)"
        R"({"position":[1,1.4,2],"name":"candle 1","lumens":12,"radius":3,"color":[1,0.55,0.2],"shadows":true,"onAt":"night"},)"
        R"({"position":[4,3,4],"type":"spot","direction":[0,-1,0],"outerAngleDeg":40}]}})",
        intent, error), "an addLights answer parses: " + error);

    Json noPosition = Json{ { "items", Json::array({ Json{ { "lumens", 12 } } }) } };
    Check(!ValidateParams(addLights, noPosition, error) && error.find("light 1") != std::string::npos,
        "a light without a position is refused BY NUMBER: " + error);
    Json invented = Json{ { "items", Json::array({ Json{ { "position", Json::array({ 1, 2, 3 }) }, { "flicker", 1 } } }) } };
    Check(!ValidateParams(addLights, invented, error) && error.find("flicker") != std::string::npos,
        "a field a light does not take is refused, not dropped: " + error);
    Json badType = Json{ { "items", Json::array({ Json{ { "position", Json::array({ 1, 2, 3 }) }, { "type", "area" } } }) } };
    Check(!ValidateParams(addLights, badType, error), "a light type the engine has not got is refused");

    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable && preview.summary.find("2 lights") != std::string::npos,
        "addLights previews how many lights it makes: " + preview.summary + " " + preview.problem);

    const std::size_t before = ctx.document.Environment().size();
    EditorCommandStack stack;
    std::string status;
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(stack.HistorySize() == 1 && status.find("1 point and 1 spot") != std::string::npos,
        "one undo entry, and it says what it made: " + status);
    Check(ctx.document.Environment().size() == before + 2, "two lights reached the document");
    const EditorObject* candle = nullptr;
    const EditorObject* spot = nullptr;
    for (const EditorObject& env : ctx.document.Environment())
    {
        if (env.properties.value("name", std::string()) == "candle 1") { candle = &env; }
        if (env.type == "spotLight" && env.properties.value("outerAngleDeg", 0.0f) == 40.0f) { spot = &env; }
    }
    Check(candle && candle->type == "pointLight", "the candle is a point light under its name");
    if (candle)
    {
        const Json& p = candle->properties;
        Check(p["position"] == Json::array({ 1.0, 1.4f, 2.0 }) && p["luminousFluxLm"] == 12.0f && p["radius"] == 3.0f &&
              p["shadowsEnabled"] == true && p["onAt"] == "night" && p["group"] == "Candles",
              "and carries exactly what it was given: " + p.dump());
    }
    Check(spot && spot->properties["shadowsEnabled"] == true && spot->properties["range"] == 14.0f &&
          spot->properties["direction"] == Json::array({ 0.0, -1.0, 0.0 }) && !spot->properties.contains("onAt"),
          "the spot takes the menu's defaults for what it was not given (always on = no onAt key)");
    stack.Undo(ctx);
    Check(ctx.document.Environment().size() == before, "undo takes both lights away again");
}

// setSurface and setColor go through the Inspector's live path (InspectorMultiEdit::ApplySnapshot),
// not a document-only property edit: the document carries the value, ONE undo entry covers the
// group, and undo takes the keys away again. (The runtime half is checked live over MCP -- this
// harness has no GPU objects.)
void TestSurfaceAndColourUndo(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    Check(EditorActionRegistry::Builtin().Find("setSurface") != nullptr, "setSurface is a registered action");
    const auto run = [&](const char* answer, EditorCommandStack& stack, std::string& status)
    {
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(answer, intent, error), std::string("parses: ") + error);
        const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
        Check(preview.executable && preview.targets.size() == 3, "previews the three palms: " + preview.problem);
        Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    };

    EditorCommandStack stack;
    std::string status;
    run(R"({"kind":"command","action":"setSurface","target":{"filter":["palm"]},"params":{"metal":1,"roughness":0.02}})",
        stack, status);
    Check(stack.HistorySize() == 1, "a shiny group is ONE history entry");
    Check(status.find("TEXTURE is off") != std::string::npos, "and it says the MR texture went: " + status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const auto mr = object.properties.find("metalRough");
        const bool shiny = mr != object.properties.end() && mr->is_array() && mr->size() == 2 &&
            (*mr)[0].get<float>() == 1.0f && std::abs((*mr)[1].get<float>() - 0.02f) < 1.0e-6f &&
            object.properties.value("useMR", true) == false;
        Check(shiny == (object.id.value <= 3), "the palms are chrome and the rock is not");
    }
    stack.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.properties.find("metalRough") == object.properties.end() &&
            object.properties.find("useMR") == object.properties.end(),
            "undo takes metalRough and useMR away -- the level saves exactly as before");
    }

    // normalStrength alone touches only that key: the metal/rough pair stays as it was.
    EditorCommandStack normals;
    run(R"({"kind":"command","action":"setSurface","target":{"filter":["palm"]},"params":{"normalStrength":0}})",
        normals, status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const bool flat = object.properties.value("normalStrength", 1.0f) == 0.0f;
        Check(flat == (object.id.value <= 3) && object.properties.find("metalRough") == object.properties.end(),
            "normalStrength 0 on the palms only, and no metal/rough written with it");
    }
    normals.Undo(ctx);

    // albedo: a flat colour -- baseColor written and the texture switched off; undo takes both away.
    EditorCommandStack albedos;
    run(R"({"kind":"command","action":"setSurface","target":{"filter":["palm"]},"params":{"albedo":[0.95,0.93,0.88]}})",
        albedos, status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const bool flatColour = object.properties.contains("baseColor") &&
            object.properties.value("useAlbedo", true) == false;
        Check(flatColour == (object.id.value <= 3), "albedo makes the palms a flat colour and nothing else");
    }
    albedos.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(!object.properties.contains("useAlbedo") && !object.properties.contains("baseColor"),
            "undo takes useAlbedo and baseColor away");
    }

    // tint: the colour times the texture -- baseColor written, the texture left on (a white-albedo buoy takes it).
    EditorCommandStack tints;
    run(R"({"kind":"command","action":"setSurface","target":{"filter":["palm"]},"params":{"tint":[0.9,0.1,0.1]}})", tints, status);
    for (const EditorObject& object : ctx.document.Objects())
    {
        const bool tinted = object.properties.contains("baseColor") && object.properties.value("useAlbedo", false) == true;
        Check(tinted == (object.id.value <= 3), "tint colours the palms over their texture and nothing else");
    }
    tints.Undo(ctx);
    {
        EditorCommandStack both;
        std::string bothStatus;
        std::string error;
        EditorIntent intent;
        Check(intentschema::ParseAnswer(R"({"kind":"command","action":"setSurface","target":{"filter":["palm"]},"params":{"tint":[1,0,0],"albedo":[1,0,0]}})",
                                        intent, error), "parses: " + error);
        Check(!ExecuteIntent(actionCtx, both, BuildIntentPreview(actionCtx, intent), bothStatus) && both.HistorySize() == 0 &&
                  bothStatus.find("not both") != std::string::npos,
              "albedo and tint at once are refused: " + bothStatus);
    }

    EditorCommandStack colours;
    run(R"({"kind":"command","action":"setColor","target":{"filter":["palm"]},"params":{"color":[1,0,0]}})",
        colours, status);
    Check(colours.HistorySize() == 1, "a red group is ONE history entry");
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(object.properties.contains("baseColor") == (object.id.value <= 3), "the palms carry the colour");
    }
    colours.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(!object.properties.contains("baseColor"), "undo takes the colour away");
    }
}

void TestReplace(const EditorActionContext& actionCtx, GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    const EditorActionDesc& replace = *EditorActionRegistry::Builtin().Find("replace");
    std::string whyNot;

    const EditorIntent intent =
        grammar.Parse("replace all date_palm with coconut_palm", whyNot);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "replace previews: " + preview.problem);
    Check(preview.targets.size() == 1 && preview.targets[0].value == 3,
        "it selected by the first noun");
    Check(preview.resolved.target.asset.find("coconut_palm") != std::string::npos,
        "and resolved the second to an asset key");
    Check(preview.summary.find("->") != std::string::npos,
        "the preview shows what they become: " + preview.summary);

    std::string status;
    std::unique_ptr<EditorCommand> command =
        replace.build(actionCtx, preview.targets, preview.resolved, status);
    Check(command != nullptr, "replace built a command: " + status);
}


// ------------------------------------------------- the contract with the model
//
// The grammar and the reader are two statements of one contract. Neither needs the model
// present to be checked, which is the point: almost everything that can go wrong between
// the editor and llama.cpp is a pure function of the registry and the level.

void TestGeneratedGrammar(const EditorSceneDocument& document, const AssetRegistry& assets)
{
    const intentschema::Vocabulary vocabulary = intentschema::BuildVocabulary(document, assets);
    Check(!vocabulary.needles.empty(), "the level contributes filter names");
    Check(!vocabulary.assets.empty(), "the asset registry contributes spawnable assets");

    const std::string gbnf = intentschema::BuildGbnf(vocabulary);
    Check(!gbnf.empty(), "a grammar was generated");

    // Every action id must appear literally. This is the whole guarantee of E3: an action
    // the registry does not have cannot be sampled, because the grammar never offers it.
    for (const EditorActionDesc& action : EditorActionRegistry::Builtin().Actions())
    {
        Check(gbnf.find(std::string(action.id)) != std::string::npos,
            std::string("grammar lists action ") + std::string(action.id));
    }
    // Names are NOT nailed into the grammar -- see IntentSchema.cpp for why a closed name
    // list recreates E3.1's forced-wrong-choice one level down. They are guidance in the
    // prompt, and the resolver is what refuses an unknown one (covered by TestAssetResolution).
    Check(gbnf.find("needle ::= string") != std::string::npos,
        "names are free text in the grammar, not a closed list");
    Check(gbnf.find("scope ::=") != std::string::npos && gbnf.find("selected") != std::string::npos,
        "the genuinely closed sets are still closed");

    // The three branches, including the two that execute nothing.
    Check(gbnf.find("needs_api") != std::string::npos, "grammar allows an honest refusal");
    Check(gbnf.find("unclear") != std::string::npos, "grammar allows a question");
    Check(gbnf.find("root ::=") != std::string::npos, "grammar has a root rule");

    const std::string prompt = intentprompt::BuildSystemPrompt(document, assets, vocabulary);
    // The instruction that the whole three-branch design rests on. Instruct models reach
    // for a near-miss unless told, in words, that refusing is better.
    Check(prompt.find("PREFER needs_api") != std::string::npos,
        "the prompt tells the model to refuse rather than approximate");
    // The names live here instead: guidance, so the right answer is the cheap one.
    Check(prompt.find("coconut_palm") != std::string::npos,
        "the prompt lists the level's palm asset");
    for (const EditorActionDesc& action : EditorActionRegistry::Builtin().Actions())
    {
        Check(prompt.find(std::string(action.description).substr(0, 24)) != std::string::npos,
            std::string("the prompt carries the description of ") + std::string(action.id));
    }

    // The prefix must be byte-identical between requests or the server's prefill cache
    // never hits and every phrase pays for the whole vocabulary again (E4).
    const std::string a = intentprompt::ApplyChatTemplate(prompt, "one", "chatml");
    const std::string b = intentprompt::ApplyChatTemplate(prompt, "two", "chatml");
    const std::size_t split = a.find("one");
    Check(split != std::string::npos && a.substr(0, split) == b.substr(0, split),
        "two requests share a byte-identical prompt prefix");

    // A follow-up answer to an `unclear` question carries the earlier exchange, and must
    // append it AFTER the system block -- otherwise the cached prefix moves and every
    // follow-up pays for the whole vocabulary again.
    std::vector<IntentTurn> history;
    history.push_back({ "udali derevya", R"({"kind":"unclear","question":"Which trees?"})" });
    const std::string followUp = intentprompt::ApplyChatTemplate(prompt, "coconut", "chatml", history);
    Check(followUp.substr(0, split) == a.substr(0, split),
        "a follow-up keeps the same cached prefix");
    Check(followUp.find("udali derevya") != std::string::npos &&
        followUp.find("Which trees?") != std::string::npos,
        "and carries the earlier exchange so the answer is read as an answer");
}

void TestModelAnswersAreRead()
{
    EditorIntent intent;
    std::string error;

    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"spawn","target":{"asset":"models/coconut_palm/coconut_palm.mesh.json"},"params":{"count":10}})",
        intent, error), error);
    Check(intent.kind == EditorIntentKind::Command, "a command answer is a command");
    Check(intent.action == "spawn" && intent.target.asset == "models/coconut_palm/coconut_palm.mesh.json",
        "the asset survived the trip");
    Check(intent.target.kind == EditorTargetKind::Asset,
        "the target kind comes from the registry, not from the model");
    Check(intent.params["count"].get<int>() == 10, "the count survived");
    Check(intent.sourceLabel == "llm", "the answer knows where it came from");

    Check(intentschema::ParseAnswer(
        R"({"kind":"command","action":"bury","target":{"filter":["models/coconut_palm/coconut_palm.mesh.json"],"scope":"all","where":{"anchor":"camera","radius":50}}})",
        intent, error), error);
    Check(intent.target.scope == EditorIntentScope::All, "scope survived");
    Check(intent.target.where.anchor == EditorSpatialAnchor::Camera &&
        intent.target.where.radius > 49.0f, "the spatial filter survived");

    // The branch that executes nothing, by definition.
    Check(intentschema::ParseAnswer(
        // A custom delimiter, because the proposed signature contains `)"` and the
        // default one would end the literal in the middle of the JSON.
        R"json({"kind":"needs_api","requested":"paint red","proposed":"setBaseColor(objects, rgba)","why_existing_dont_fit":"replace swaps the whole mesh"})json",
        intent, error), error);
    Check(intent.kind == EditorIntentKind::NeedsApi && !intent.proposed.empty(),
        "an honest refusal is carried through intact");

    Check(intentschema::ParseAnswer(R"({"kind":"unclear","question":"Which trees?"})",
        intent, error), error);
    Check(intent.kind == EditorIntentKind::Unclear, "a question is a question");

    // The grammar makes these impossible, which is exactly why they are checked: if one
    // ever gets through, the grammar and the reader have drifted apart.
    Check(!intentschema::ParseAnswer(R"({"kind":"command","action":"setBaseColor"})",
        intent, error), "an action outside the registry is refused");
    Check(!intentschema::ParseAnswer("not json at all", intent, error),
        "a non-JSON answer is refused");
    Check(!intentschema::ParseAnswer(R"({"action":"bury"})", intent, error),
        "an answer with no kind is refused");
}

// ----------------------------------------------------------------- files and replies of any shape
//
// The code review of 2026-11-18 (docs/architecture_review_plan.md 10.13-10.17): nlohmann's value() returns its
// fallback only when the key is ABSENT. A key that is there with another type throws -- out of a frame or a detached
// thread that is std::terminate, the editor gone with the level in it. Each test below is one place where that was so.

// docs/gameplay_activities_plan.md J1: the player's profile (game::Profile) in a folder of the check's own
// (game::SetProfileFolder): its slot 0 is not the player's data/save/player.json. The folder (under the gitignored
// data/save/) goes when the check ends, and profile.slot back to 0.
struct ProfileCheckFolder
{
    std::string folder;

    explicit ProfileCheckFolder(const char* name)
        : folder("data/save/" + std::string(name) + "_" + std::to_string(::GetCurrentProcessId()) + "/")
    {
        game::SetProfileFolder(folder);
        Clean();
    }
    ~ProfileCheckFolder()
    {
        Clean();
        game::SetProfileFolder({});
        game::RequestProfileSlot(0, nullptr);
    }
    void Clean() const
    {
        std::error_code ec;
        std::filesystem::remove_all(Disk(folder), ec);
    }
    static std::filesystem::path Disk(const std::string& path) { return vfs::WritablePath(vfs::Writable::Saved, path); }
    static std::string Bytes(const std::string& path) // "<none>" when there is no file
    {
        std::ifstream in(Disk(path), std::ios::binary);
        if (!in) { return "<none>"; }
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    static void Write(const std::string& path, const std::string& text)
    {
        std::error_code ec;
        std::filesystem::create_directories(Disk(path).parent_path(), ec);
        std::ofstream(Disk(path), std::ios::binary | std::ios::trunc) << text;
    }
};

std::string JoinedProblems(const game::Profile& profile)
{
    std::string text;
    for (const std::string& p : profile.Problems()) { text += (text.empty() ? "" : "; ") + p; }
    return text;
}

// The file: written and read back the same; a field of another type, a file that is no object, one that does not parse
// -- defaults and a Warning each, never a throw; a write an exception breaks between the temp and the rename leaves the
// file as it was. Each with its trap shown first (the reader / writer it must not be).
void TestPlayerProfile()
{
    const ProfileCheckFolder where("profile_check");
    game::RequestProfileSlot(1, nullptr); // a check's slot, as a script names it
    const auto throws = [](const auto& read)
    {
        try { read(); }
        catch (const Json::exception&) { return true; }
        return false;
    };

    // Written, read back: equal (times to the millisecond, as kept).
    game::Profile saved;
    saved.Open(1);
    Check(saved.IsOpen() && saved.Slot() == 1 && saved.Path() == where.folder + "tmp_1.json" && saved.Data() == game::ProfileData{} &&
              saved.Problems().empty(),
          "slot 1 with no file yet: an empty profile kept at tmp_1.json -- " + saved.Path());
    {
        game::ProfileData& d = saved.Edit();
        d.coins = 1234;
        d.jobs["wind_test#4012"] = game::JobRecord{ true, 117.88f, game::Medal::Gold, { 10.5f, 31.125f, 117.88f } };
        d.jobs["wind_test#4013"] = game::JobRecord{ false, 0.0f, game::Medal::None, {} };
        d.jobs["reef#9"] = game::JobRecord{ true, 0.0f, game::Medal::Bronze, {} };
        d.unlocked = { "north", "camp" };
        d.collected = { "wind_test#123", "wind_test#77" };
    }
    Check(saved.Dirty() && saved.Save() && !saved.Dirty(), "written");
    const game::ProfileData written = saved.Data();
    saved.Close();
    Check(!saved.IsOpen() && saved.Data() == game::ProfileData{} && saved.Path().empty(), "closed: nothing in memory");
    game::Profile read;
    read.Open(1);
    Check(read.Data() == written && read.Problems().empty(), "read back the same: " + JoinedProblems(read));
    read.Close();

    // A field of another type: its default and a problem each (a Warning naming the file). The trap: value() throws here.
    const std::string odd = R"({"version": 1, "coins": null, "jobs": {"a": {"done": 1, "best": "fast", "medal": "platinum", "splits": [1, "x"]}, "b": 7},
                               "unlocked": "north", "collected": ["k", 3]})";
    const Json oddJson = Json::parse(odd);
    Check(throws([&] { (void)oddJson.value("coins", 0); }) && throws([&] { (void)oddJson["unlocked"].get<std::vector<std::string>>(); }),
          "the trap: value() / get() throw on \"coins\": null and on a name where a list is");
    where.Write(game::ProfilePath(2), odd);
    game::Profile oddProfile;
    oddProfile.Open(2);
    const game::ProfileData& o = oddProfile.Data();
    Check(o.coins == 0 && o.jobs.size() == 1 && o.jobs.count("a") == 1 && !o.jobs.at("a").done && o.jobs.at("a").best == 0.0f &&
              o.jobs.at("a").medal == game::Medal::None && o.jobs.at("a").splits.empty() && o.unlocked.empty() &&
              o.collected == std::set<std::string>{ "k" },
          "every wrong field read as its default, the rest kept");
    Check(oddProfile.Problems().size() == 8 && JoinedProblems(oddProfile).find("coins is null") != std::string::npos,
          "eight problems, each its Warning: " + JoinedProblems(oddProfile));
    oddProfile.Close();
    Check(where.Bytes(game::ProfilePath(2)) == odd, "reading it wrote nothing");

    // A file that is no object, one that does not parse: set aside (<name>.unreadable.json), the profile empty.
    Check(throws([] { (void)Json::parse("[1, 2, 3]").value("coins", 0); }), "the trap: value() throws on what is not an object");
    where.Write(game::ProfilePath(3), "[1, 2, 3]");
    where.Write(game::ProfilePath(4), "{\"coins\": 5,");
    for (const int slot : { 3, 4 })
    {
        const std::string text = slot == 3 ? "[1, 2, 3]" : "{\"coins\": 5,";
        game::Profile bad;
        bad.Open(slot);
        const std::string aside = where.folder + "tmp_" + std::to_string(slot) + ".unreadable.json";
        Check(bad.IsOpen() && bad.Data() == game::ProfileData{} && bad.Problems().size() == 1 && where.Bytes(game::ProfilePath(slot)) == "<none>" &&
                  where.Bytes(aside) == text,
              "slot " + std::to_string(slot) + ": an empty profile, the file set aside as it was -- " + JoinedProblems(bad));
        bad.Close();
    }

    // A write an exception breaks between the temp and the rename: the old file stays, no temp is left. The exception is
    // a real one -- a name that is not UTF-8: the dump throws once the temp is open. The trap: a writer in place (the file
    // truncated, then the dump) loses the file to the same exception.
    game::Profile keep;
    keep.Open(1);
    const std::string before = where.Bytes(game::ProfilePath(1));
    {
        where.Write(game::ProfilePath(5), before);
        bool thrown = false;
        try
        {
            std::ofstream inPlace(where.Disk(game::ProfilePath(5)), std::ios::binary | std::ios::trunc);
            inPlace << Json{ { "unlocked", { "\xff\xfe" } } }.dump();
        }
        catch (const Json::exception&) { thrown = true; }
        Check(thrown && where.Bytes(game::ProfilePath(5)).empty(), "the trap: the same exception in an in-place write leaves the file empty");
    }
    keep.Edit().unlocked.insert("\xff\xfe");
    Check(!keep.Save(), "the write the exception broke says so");
    Check(where.Bytes(game::ProfilePath(1)) == before && !std::filesystem::exists(std::filesystem::path(where.Disk(game::ProfilePath(1))).concat(L".tmp")),
          "the file as it was, no temp left");
    keep.Edit().unlocked.erase("\xff\xfe");
    keep.Close(); // the same data: written again, the same bytes
    Check(where.Bytes(game::ProfilePath(1)) == before, "written again whole: the same bytes");
}

// The slot is the session's (§3.2): the review's road -- a session on slot 1, a grant, profile.slot back to 0 (what
// reset_settings does in the middle of one), another grant, a job's result, Stop: slot 0's file byte for byte as it was,
// everything earned in slot 1's. profile.reset and profile.grant refuse on slot 0, twice in a row too. Each with its
// trap: a profile that takes the slot at the write, a reset that does not ask the slot -- both change slot 0's file.
void TestProfileSlotIsTheSessions()
{
    const ProfileCheckFolder where("profile_slot_check");
    const std::string playerFile = game::ProfilePath(0);
    Check(playerFile == where.folder + "player.json", "this check's slot 0 is its own file: " + playerFile);
    where.Write(playerFile, "{\n \"coins\": 777,\n \"unlocked\": [\"north\"],\n \"version\": 1\n}\n");
    const std::string player = where.Bytes(playerFile);

    game::Profile profile;
    game::ProfileSystem system{ profile };
    game::RequestProfileSlot(1, nullptr);
    Check(game::ResetProfile(nullptr) && where.Bytes(game::ProfilePath(1)) != "<none>", "profile.reset outside a session: slot 1's file written empty");
    system.Begin();
    Check(profile.IsOpen() && profile.Slot() == 1 && profile.Data().coins == 0, "the session opened slot 1");
    Check(game::GrantProfileCoins(&profile, 30), "grant 30");
    game::RequestProfileSlot(0, &profile); // reset_settings putting back the value before its series
    Check(game::RequestedProfileSlot() == 0 && profile.Slot() == 1, "slot 0 waits for the next session; this one keeps slot 1");
    Check(game::GrantProfileCoins(&profile, 20), "grant 20");
    profile.Edit().jobs["wind_test#1"] = game::JobRecord{ true, 120.5f, game::Medal::Silver, {} }; // a job's result, as J2 writes it
    Check(profile.Save(), "the job's result written");
    system.Begin(); // the session goes on in another level
    Check(profile.Slot() == 1, "a session going on in another level keeps its slot");
    system.End();
    Check(!profile.IsOpen(), "Stop: nothing in memory");
    Check(where.Bytes(playerFile) == player, "slot 0's file byte for byte as it was");
    {
        game::Profile one;
        one.Open(1);
        Check(one.Data().coins == 50 && one.Data().jobs.count("wind_test#1") == 1, "everything earned is in slot 1's file: " + std::to_string(one.Data().coins));
        one.Close();
    }
    {
        // The trap: a write that takes profile.slot as it is now -- slot 0 -- changes slot 0's file.
        game::Profile naive;
        naive.Open(game::RequestedProfileSlot());
        naive.Edit().coins += 20;
        naive.Save();
        naive.Close();
        Check(where.Bytes(playerFile) != player, "the trap: a profile that follows profile.slot at the write changes slot 0's file");
        where.Write(playerFile, player);
    }

    // The next session opens slot 0; reset and grant refuse there, twice too, and outside a session.
    system.Begin();
    Check(profile.Slot() == 0 && profile.Data().coins == 777, "the next session opens slot 0");
    for (int i = 0; i < 2; ++i)
    {
        Check(!game::GrantProfileCoins(&profile, 50), "profile.grant refused on slot 0");
        Check(!game::ResetProfile(&profile), "profile.reset refused on slot 0 in a session");
    }
    system.End();
    Check(where.Bytes(playerFile) == player, "slot 0's file as it was after the refusals in a session");
    for (int i = 0; i < 2; ++i) { Check(!game::ResetProfile(nullptr), "profile.reset refused on slot 0 outside a session"); }
    Check(where.Bytes(playerFile) == player, "... and outside one, twice");
    Check(!game::GrantProfileCoins(nullptr, 5), "profile.grant outside a session: refused");
    {
        // The trap: a reset that does not ask the slot empties slot 0's file.
        game::Profile naive;
        naive.Open(0);
        naive.Clear();
        naive.Save();
        naive.Close();
        Check(where.Bytes(playerFile) != player, "the trap: a reset that does not ask the slot changes slot 0's file");
    }
}

// docs/gameplay_activities_plan.md J3: a job made in the editor -- placeJob, setJob, setGameKey, the roads the Create menu,
// the Inspector's Job section and its Game section take -- changed, undone, saved, and read back by the level's loader
// (JsonLevel, into a document as the editor opens a level) and by the game (PlayWorld) without a key lost. The arm: a
// JsonLevel.cpp with no branch for the type -- a Debug run stops on "Unknown object type", and a Release one loses the job.
void TestJobsInTheEditor(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    for (const char* id : { "placeJob", "setJob", "setGameKey" })
    {
        Check(EditorActionRegistry::Builtin().Find(id) != nullptr, std::string(id) + " is a registered action");
    }
    EditorCommandStack stack;
    const auto run = [&](const std::string& answer, std::string& status)
    {
        std::string error;
        EditorIntent intent;
        if (!intentschema::ParseAnswer(answer, intent, error))
        {
            status = "does not parse: " + error;
            return false;
        }
        const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
        if (!preview.executable)
        {
            status = preview.problem;
            return false;
        }
        return ExecuteIntent(actionCtx, stack, preview, status);
    };
    const auto setJob = [](const char* job, const std::string& params)
    {
        return std::string(R"({"kind":"command","action":"setJob","target":{"filter":[")") + job + R"("]},"params":)" + params + "}";
    };
    std::string status;
    bool ok = false; // a Check's message reads `status` after the call: the call goes first, on its own
    const std::size_t objectsBefore = ctx.document.Objects().size();

    // ---- made: one undo entry each, the race named by its kind's next number ----
    ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"timeTrial","at":[100,0,500],"name":"Reef sprint","track":"reef","reward":120}})",
              status);
    Check(ok, "placeJob places a time trial: " + status);
    ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"race","at":[3,0,4],"title":"The classic","laps":30}})", status) &&
              status.find("clamped") != std::string::npos;
    Check(ok, "placeJob places a race, the laps it was given clamped and said: " + status);
    Check(stack.AppliedCount() == 2 && ctx.document.Objects().size() == objectsBefore + 2, "two jobs, two undo entries");
    const EditorObject* sprint = editorjob::FindByName(ctx.document, "Reef sprint");
    const EditorObject* race = editorjob::FindByName(ctx.document, "Race 1");
    Check(sprint && race && sprint->transform.position.z == 500.0f && race->properties["laps"] == 20 && race->properties["title"] == "The classic" &&
              race->properties["reward"] == 100 && sprint->properties["reward"] == 120 && sprint->properties["track"] == "reef",
          "the document has both, their keys as the file will hold them");
    ok = !run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"race","name":"Reef sprint"}})", status) &&
              status.find("already") != std::string::npos;
    Check(ok, "a second job of one name is refused (a requires could not tell them apart): " + status);

    // ---- changed: one key, through the table, all or none ----
    ok = run(setJob("Reef sprint", R"({"key":"par","value":{"small_yacht":172.5,"police_boat":5000}})"), status) &&
              status.find("clamped") != std::string::npos;
    Check(ok, "setJob writes par, a time over its range clamped and said: " + status);
    ok = run(setJob("Reef sprint", R"({"key":"medals","value":[1.0,1.05,1.2]})"), status);
    Check(ok, "setJob writes medals: " + status);
    ok = run(setJob("Race 1", R"({"key":"requires","value":"Reef sprint"})"), status);
    Check(ok, "setJob writes requires: " + status);
    ok = run(setJob("Race 1", R"({"key":"rivals","value":[{"kind":"police_boat","level":"hard"},"small_yacht"]})"), status);
    Check(ok, "setJob writes rivals: " + status);
    ok = run(setJob("Race 1", R"({"key":"hours","value":[20,5]})"), status);
    Check(ok, "setJob writes hours: " + status);
    sprint = editorjob::FindByName(ctx.document, "Reef sprint");
    race = editorjob::FindByName(ctx.document, "Race 1");
    Check(sprint->properties["par"] == Json{ { "small_yacht", 172.5f }, { "police_boat", 3600.0f } } &&
              sprint->properties["medals"] == Json::array({ 1.0f, 1.05f, 1.2f }),
          "par and medals as the file holds them: " + sprint->properties.dump());
    Check(race->properties["requires"] == Json::array({ "Reef sprint" }) && race->properties["hours"] == Json::array({ 20.0f, 5.0f }) &&
              race->properties["rivals"] == Json::parse(R"([{"kind":"police_boat","level":"hard"},{"kind":"small_yacht","level":"medium"}])"),
          "one name a list of one, a rival by its boat alone at medium: " + race->properties.dump());
    const std::size_t entries = stack.AppliedCount();
    ok = !run(setJob("Race 1", R"({"key":"par","value":{"small_yacht":100}})"), status) && status.find("not a key of a race job") != std::string::npos;
    Check(ok, "a key the job's kind does not take is refused: " + status);
    ok = !run(setJob("Reef sprint", R"({"key":"medals","value":[1.2,1.1,1.0]})"), status) && status.find("each at least") != std::string::npos;
    Check(ok, "medals out of order are refused: " + status);
    ok = !run(setJob("Race 1", R"({"key":"rivals","value":["a","b","c","d"]})"), status) && status.find("at most 3") != std::string::npos;
    Check(ok, "a fourth rival is refused (the grid has four places): " + status);
    ok = !run(setJob("Race 1", R"({"key":"reward","value":"lots"})"), status) && status.find("takes a number") != std::string::npos;
    Check(ok, "a reward that is not a number is refused: " + status);
    Check(stack.AppliedCount() == entries, "and a refusal leaves no undo entry");
    // The kind: the keys the new kind does not take go with it, one entry, back by undo.
    ok = run(setJob("Reef sprint", R"({"key":"kind","value":"race"})"), status) && status.find("par, medals") != std::string::npos;
    Check(ok, "a time trial made a race loses par and medals, and says so: " + status);
    sprint = editorjob::FindByName(ctx.document, "Reef sprint");
    Check(sprint->properties["kind"] == "race" && !sprint->properties.contains("par") && !sprint->properties.contains("medals") &&
              sprint->properties["track"] == "reef",
          "and keeps what a race takes");
    stack.Undo(ctx);
    sprint = editorjob::FindByName(ctx.document, "Reef sprint");
    Check(sprint->properties["kind"] == "timeTrial" && sprint->properties.contains("par") && sprint->properties.contains("medals"), "undo puts them back");
    ok = run(setJob("Race 1", R"({"key":"hours","reset":true})"), status) && !editorjob::FindByName(ctx.document, "Race 1")->properties.contains("hours");
    Check(ok, "reset takes the key away (any time): " + status);
    stack.Undo(ctx);
    Check(editorjob::FindByName(ctx.document, "Race 1")->properties.contains("hours"), "and undo puts it back");

    // J9: a chase -- its boat and pace through the table; a race made one loses its rivals, and back by undo.
    const std::size_t beforeChase = stack.AppliedCount();
    ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"chase","at":[0,0,0],"boat":"ghost_ship","pace":3,"laps":2}})", status) &&
         status.find("pace is 0.3-1") != std::string::npos && status.find("no boat") != std::string::npos;
    Check(ok, "placeJob places a chase, its pace clamped and said, a boat the level has not said too: " + status);
    {
        const EditorObject* chase = editorjob::FindByName(ctx.document, "Chase 1");
        Check(chase && chase->properties["kind"] == "chase" && chase->properties["boat"] == "ghost_ship" && chase->properties["pace"] == 1.0f && chase->properties["laps"] == 2,
              "its keys as the file will hold them: " + (chase ? chase->properties.dump() : std::string("no such job")));
        const game::Job read = chase ? editorjob::Read(*chase) : game::Job{};
        Check(read.kind == game::JobKind::Chase && read.boat == "ghost_ship" && read.pace == 1.0f && read.laps == 2 && read.problems.empty(), "and as Play reads them");
    }
    ok = !run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"race","boat":"police_boat"}})", status) && status.find("takes no boat") != std::string::npos;
    Check(ok, "a race runs from nobody: placeJob refuses it a boat: " + status);
    ok = !run(setJob("Chase 1", R"({"key":"timeLimit","value":60})"), status) && status.find("not a key of a chase job") != std::string::npos;
    Check(ok, "a chase's limit is its laps, not a time: " + status);
    ok = run(setJob("Race 1", R"({"key":"kind","value":"chase"})"), status) && status.find("rivals") != std::string::npos;
    Check(ok, "a race made a chase loses its rivals, and says so: " + status);
    while (stack.AppliedCount() > beforeChase) { stack.Undo(ctx); }
    Check(!editorjob::FindByName(ctx.document, "Chase 1") && editorjob::FindByName(ctx.document, "Race 1")->properties.contains("rivals"), "undo takes the chase away and gives the race its rivals");

    // ---- a game key on the selection's things, never on a job ----
    ok = !run(R"({"kind":"command","action":"setGameKey","target":{"filter":["Reef sprint"]},"params":{"key":"jobBoard"}})", status) &&
              status.find("Nothing to mark") != std::string::npos;
    Check(ok, "a job is no board: " + status);
    const std::size_t beforeBoards = stack.AppliedCount();
    ok = run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"jobBoard","value":true}})", status) &&
         stack.AppliedCount() == beforeBoards + 1;
    Check(ok, "setGameKey marks the palms, one entry: " + status);
    game::LevelGameData boards;
    for (const EditorObject& object : ctx.document.Objects())
    {
        if (object.enabled) { game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, game::ObjectPlace{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale }, boards); }
    }
    Check(boards.boards.size() == 3 && boards.jobs.size() == 2, "the game reads three boards and the two jobs off the document");
    stack.Undo(ctx);
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(!object.properties.contains(game::kJobBoardKey), "undo takes the key away -- the level saves as before");
    }

    // ---- saved, and read back by the level's loader and by the game ----
    const std::string path = "data/levels/tmp_j3_jobs.json";
    {
        EditorSceneDocument saved;
        saved.ResetFromLevelJson(path, Json{ { "objects", Json::array() } });
        for (const EditorObject* job : { editorjob::FindByName(ctx.document, "Reef sprint"), editorjob::FindByName(ctx.document, "Race 1") })
        {
            saved.Objects().push_back(*job);
        }
        Check(LevelDocumentSerializer::SaveToFile(saved, path), "the level with the two jobs saves");
    }
    EditorSceneDocument loaded;
    game::PlayWorld world;
    {
        auto scene = std::make_unique<Scene>();
        UploadBatch uploads; // never begun: a level of jobs alone has nothing to upload
        JsonLevel level(path);
        level.Load(LevelLoadContext{ uploads, ctx.renderer, *scene, &world, &loaded });
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    for (const char* name : { "Reef sprint", "Race 1" })
    {
        const EditorObject* before = editorjob::FindByName(ctx.document, name);
        const EditorObject* after = editorjob::FindByName(loaded, name);
        Check(after && after->id.value == before->id.value && after->properties == before->properties &&
                  after->transform.position.x == before->transform.position.x && after->transform.position.z == before->transform.position.z,
              std::string("'") + name + "' comes back from the file into the editor's document, every key: " +
                  (after ? after->properties.dump() : std::string("missing")));
    }
    const std::vector<game::Job>& played = world.LevelData().jobs;
    Check(played.size() == 2, "and the game reads both jobs off the file");
    for (const game::Job& job : played)
    {
        const game::Job doc = editorjob::Read(*editorjob::FindByName(ctx.document, job.name));
        Check(job.kind == doc.kind && job.reward == doc.reward && job.track == doc.track && job.laps == doc.laps && job.par == doc.par &&
                  job.medals[1] == doc.medals[1] && job.required == doc.required && job.hoursFrom == doc.hoursFrom && job.title == doc.title &&
                  job.rivals.size() == doc.rivals.size() && job.id == doc.id && job.problems.empty(),
              "'" + job.name + "' reads the same from the file as from the editor");
    }

    // ---- undone: every entry, and the document as it was ----
    while (stack.CanUndo()) { stack.Undo(ctx); }
    Check(ctx.document.Objects().size() == objectsBefore && !editorjob::FindByName(ctx.document, "Reef sprint"), "undo takes both jobs away again");
}

// docs/gameplay_activities_plan.md J2: the level's jobs. A level with two courses, two bot boats, a board and six jobs
// reads the same from its file (PlayWorld::LevelObject) and from the editor's document (EditorController::FindGameData's
// road); what can be taken and why not (requires done, requires a name the level lacks, hours over midnight, a kind of a
// later step); taken -> its grid armed; a race's result paid by §3.4's table -- not finished 0, the same medal again 0,
// a better one the difference, a race again pays again, a race without the job and the race of a job abandoned nothing;
// a job renamed keeps its progress (the trap: a key by name loses it). The interact key: each Interactable does one of
// the two -- the helm hands control, the board opens.
void TestJobs(const EditorActionContext& actionCtx)
{
    Scene& scene = actionCtx.editor.scene;
    const ProfileCheckFolder where("jobs_check");
    game::RequestProfileSlot(1, nullptr);
    const std::string path = "data/levels/jobs_check.json";
    const std::string yacht = "models/small_yacht/small_yacht.mesh.json";
    const std::string police = "models/police_boat/police_boat.mesh.json";

    // ---- the level ----
    Json level = Json::array();
    std::uint64_t nextId = 100;
    const auto mark = [&](float x, float z, int gate, const char* track)
    {
        Json o = { { "id", nextId++ }, { "name", "buoy" }, { "type", "staticMesh" }, { "mesh", "models/box/box.mesh.json" }, { "position", { x, 0.0f, z } },
                   { "raceGate", gate } };
        if (track[0] != '\0') { o["raceTrack"] = track; }
        level.push_back(o);
    };
    for (int i = 0; i < 3; ++i)
    {
        const float x = 100.0f * static_cast<float>(i);
        mark(x, -10.0f, i + 1, "");
        mark(x, 10.0f, i + 1, "");
        mark(x, 490.0f, i + 1, "reef");
        mark(x, 510.0f, i + 1, "reef");
    }
    level.push_back({ { "id", 200 }, { "name", "Yacht" }, { "type", "staticMesh" }, { "mesh", yacht }, { "position", { 0.0f, 0.0f, -60.0f } }, { "raceBot", true } });
    level.push_back({ { "id", 201 }, { "name", "Police" }, { "type", "staticMesh" }, { "mesh", police }, { "position", { 20.0f, 0.0f, -60.0f } }, { "raceBot", true } });
    level.push_back({ { "id", 300 }, { "name", "Board" }, { "type", "staticMesh" }, { "mesh", "models/box/box.mesh.json" }, { "position", { 35.0f, 1.1f, 84.0f } },
                      { "jobBoard", true } });
    for (const char* job : {
             R"({"id": 401, "name": "Reef sprint", "type": "job", "kind": "timeTrial", "position": [100, 0, 500], "track": "reef", "laps": 1,
                 "reward": 120, "par": {"fast_boat_13": 100.0, "small_yacht": 110.0}, "medals": [1.0, 1.06, 1.15]})",
             R"({"id": 402, "name": "Classic race", "type": "job", "kind": "race", "position": [0, 0, 0], "title": "The classic", "track": "classic", "laps": 2, "reward": 200,
                 "requires": ["Reef sprint"], "rivals": [{"kind": "police_boat", "level": "hard"}, {"kind": "small_yacht", "level": "easy"}]})",
             R"({"id": 403, "name": "Night run", "type": "job", "kind": "race", "position": [0, 0, 0], "reward": 50, "hours": [20, 5]})",
             R"({"id": 404, "name": "Ghost", "type": "job", "kind": "race", "position": [0, 0, 0], "reward": 10, "requires": "Nobody"})",
             R"({"id": 405, "name": "Haul", "type": "job", "kind": "escort", "position": [0, 0, 0], "reward": 30, "par": 5})",
             R"({"id": 406, "name": "Off", "type": "job", "kind": "race", "enabled": false, "position": [0, 0, 0]})",
             // J6: zones for a job to name -- a circle stretched by its scale, a turned rectangle, a spline, two of one name.
             R"({"id": 501, "name": "Dock", "type": "zone", "shape": "circle", "radius": 10, "position": [0, 0, 0], "rotationDeg": [0, 0, 0], "scale": [2, 1, 1]})",
             R"({"id": 502, "name": "Pier", "type": "zone", "shape": "rect", "halfX": 10, "halfZ": 2, "position": [100, 0, 0], "rotationDeg": [0, 90, 0], "scale": [1, 1, 1]})",
             R"({"id": 503, "name": "Coast", "type": "zone", "shape": "spline", "points": [[0, 0, 0], [10, 0, 0]], "position": [0, 0, 300]})",
             R"({"id": 504, "name": "Twin", "type": "zone", "position": [0, 0, 400]})",
             R"({"id": 505, "name": "twin", "type": "zone", "position": [0, 0, 450]})" })
    {
        level.push_back(Json::parse(job));
    }

    // ---- read from the file and from the document: the same ----
    game::PlayWorld world;
    world.BeginLevel(path);
    for (const Json& o : level) { world.LevelObject(o, o.value("enabled", true)); }
    world.EndLevel();
    const game::LevelGameData& fromFile = world.LevelData();
    EditorSceneDocument document;
    for (const Json& o : level) { document.Objects().push_back(EditorSceneDocument::ObjectFromJson(EditorObjectId{ o["id"].get<std::uint64_t>() }, o)); }
    game::LevelGameData fromDocument;
    for (const EditorObject& object : document.Objects())
    {
        if (!object.enabled) { continue; }
        const game::ObjectPlace place{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale };
        game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, place, fromDocument);
    }
    const auto sameJob = [](const game::Job& a, const game::Job& b)
    {
        bool rivals = a.rivals.size() == b.rivals.size();
        for (std::size_t i = 0; rivals && i < a.rivals.size(); ++i) { rivals = a.rivals[i].kind == b.rivals[i].kind && a.rivals[i].level == b.rivals[i].level; }
        return rivals && a.id == b.id && a.name == b.name && a.kind == b.kind && a.kindName == b.kindName && a.title == b.title && a.reward == b.reward &&
               a.required == b.required && a.hoursFrom == b.hoursFrom && a.hoursTo == b.hoursTo && a.timeLimit == b.timeLimit && a.track == b.track &&
               a.laps == b.laps && a.par == b.par && a.medals[0] == b.medals[0] && a.medals[1] == b.medals[1] && a.medals[2] == b.medals[2] &&
               a.problems == b.problems && a.position.x == b.position.x && a.position.y == b.position.y && a.position.z == b.position.z;
    };
    Check(fromFile.jobs.size() == 5 && fromDocument.jobs.size() == 5, "five enabled jobs, from the file and from the document (the disabled one not)");
    for (std::size_t i = 0; i < fromFile.jobs.size(); ++i)
    {
        Check(sameJob(fromFile.jobs[i], fromDocument.jobs[i]), "'" + fromFile.jobs[i].name + "' reads the same from the file and from the document");
    }
    Check(fromFile.boards.size() == 1 && fromDocument.boards.size() == 1 && fromFile.boards[0].z == 84.0f && fromDocument.boards[0].z == 84.0f, "one board, where it stands");
    {
        // J6 step 2: a zone by the world's reader (app/levels/LevelZone.h) -- the file's, the document's and the editor's
        // own (editorzone::FromObject / Contains) the same footprint and the same answer.
        const auto sameZone = [](const game::GameZone& a, const game::GameZone& b)
        {
            return a.id == b.id && a.name == b.name && a.footprint.shape == b.footprint.shape && a.footprint.centre.x == b.footprint.centre.x &&
                   a.footprint.centre.z == b.footprint.centre.z && a.footprint.yawDeg == b.footprint.yawDeg && a.footprint.halfX == b.footprint.halfX &&
                   a.footprint.halfZ == b.footprint.halfZ;
        };
        bool same = fromFile.zones.size() == 5 && fromDocument.zones.size() == 5;
        for (std::size_t i = 0; same && i < fromFile.zones.size(); ++i) { same = sameZone(fromFile.zones[i], fromDocument.zones[i]); }
        Check(same, "five zones, the same from the file and from the document (" + std::to_string(fromFile.zones.size()) + ", " +
                        std::to_string(fromDocument.zones.size()) + ")");
        std::string why;
        const game::GameZone* dock = game::FindZone(fromFile, "dock", why);
        Check(dock && dock->footprint.halfX == 20.0f && dock->footprint.halfZ == 10.0f && levelzone::Contains(dock->footprint, { 19.0f, 5.0f, 0.0f }) &&
                  !levelzone::Contains(dock->footprint, { 21.0f, 0.0f, 0.0f }) && !levelzone::Contains(dock->footprint, { 0.0f, 0.0f, 11.0f }),
              "a circle by its name (case aside), stretched by its scale: 19 m along x inside, 21 m and 11 m across outside");
        const game::GameZone* pier = game::FindZone(fromFile, "Pier", why);
        Check(pier && levelzone::Contains(pier->footprint, { 100.0f, 0.0f, 9.0f }) && !levelzone::Contains(pier->footprint, { 109.0f, 0.0f, 0.0f }),
              "a rectangle turned 90 deg: its long side lies along z (9 m along z inside, 9 m along x outside)");
        levelzone::Footprint unturned = pier ? pier->footprint : levelzone::Footprint{};
        unturned.yawDeg = 0.0f;
        Check(!levelzone::Contains(unturned, { 100.0f, 0.0f, 9.0f }) && levelzone::Contains(unturned, { 109.0f, 0.0f, 0.0f }),
              "the arm: the same rectangle unturned answers the other way round");
        const EditorObject* pierObject = nullptr;
        for (const EditorObject& object : document.Objects()) { pierObject = object.id.value == 502 ? &object : pierObject; }
        editorzone::Zone editorPier;
        Check(pierObject && editorzone::FromObject(*pierObject, editorPier) && editorzone::Contains(editorPier, { 100.0f, 0.0f, 9.0f }) &&
                  !editorzone::Contains(editorPier, { 109.0f, 0.0f, 0.0f }) && editorPier.halfX == 10.0f && editorPier.yawDeg == 90.0f,
              "the editor reads and tests the same rectangle the same way");
        Check(!game::FindZone(fromFile, "Coast", why) && why.find("Coast") != std::string::npos && why.find("spline") != std::string::npos,
              "a spline zone named by a job is refused, naming it: " + why);
        Check(!game::FindZone(fromFile, "Twin", why) && why.find("2 zones") != std::string::npos, "two zones of one name are refused: " + why);
        Check(!game::FindZone(fromFile, "Nowhere", why) && why.find("Nowhere") != std::string::npos, "a zone that is not there is refused: " + why);
    }
    Check(fromFile.course.marks.size() == 12 && fromDocument.course.marks.size() == 12 && fromFile.course.fleet == fromDocument.course.fleet &&
              fromFile.course.fleet == std::vector<std::string>{ yacht, police } && fromFile.course.level == path,
          "and the race's course the same: twelve marks, the fleet, the level's file");
    const game::Job& sprint = fromFile.jobs[0];
    const game::Job& classic = fromFile.jobs[1];
    Check(sprint.kind == game::JobKind::TimeTrial && sprint.track == "reef" && sprint.laps == 1 && sprint.par.at("small_yacht") == 110.0f && sprint.problems.empty(),
          "the time trial's keys");
    Check(classic.kind == game::JobKind::Race && classic.Title() == "The classic" && classic.laps == 2 && classic.rivals.size() == 2 && classic.rivals[0].level == 2 &&
              classic.rivals[1].level == 0 && classic.required == std::vector<std::string>{ "Reef sprint" } && classic.problems.empty(),
          "the race's keys: its title, two rivals at their levels, what it requires");
    {
        // J4: "classic" is the unnamed course, as the board calls it -- read so, and written as no key (placeJob, setJob).
        Json written;
        std::string why;
        const bool keyed = game::JobKeyValue(*game::FindJobKey("track"), Json("classic"), written, why, nullptr);
        Check(classic.track.empty() && keyed && written.is_null(), "track 'classic' is the unnamed course: read as it, written as no key");
    }
    Check(fromFile.jobs[3].required == std::vector<std::string>{ "Nobody" }, "\"requires\": one name is a list of one");
    {
        std::string problems;
        for (const std::string& p : fromFile.jobs[4].problems) { problems += p + "; "; }
        Check(fromFile.jobs[4].kind == game::JobKind::Unknown && problems.find("'kind' escort") != std::string::npos && problems.find("'par'") != std::string::npos,
              "a kind of a later step, and a key of the wrong type, are problems, not a throw: " + problems);
    }

    // ---- a session: the profile on slot 1, the race on the level's courses, the jobs ----
    game::Profile profile;
    game::ProfileSystem profiles{ profile };
    game::Race race;
    game::CargoSystem cargo;
    game::JobSystem jobs{ profile, race, cargo };
    const auto begin = [&](const game::LevelGameData& data)
    {
        profiles.Begin();
        race.Begin(data.course);
        jobs.Begin(data);
        jobs.Tick(12.0f, 0.0f); // noon
    };
    begin(fromFile);
    Check(profile.IsOpen() && profile.Slot() == 1, "the session's profile: slot 1");
    Check(jobs.Jobs()[0].key == "jobs_check#401" && jobs.Jobs()[1].key == "jobs_check#402", "a job's key: the level file's stem and the object's id -- " + jobs.Jobs()[0].key);
    const Json readout = Json::parse("{" + jobs.ReadoutJson().substr(1) + "}");
    Check(readout["job"]["state"] == "none" && readout["job"]["jobs"].size() == 5 && readout["job"]["jobs"][0]["n"] == 1, "get_readouts' job block is JSON: the board's five");

    std::string why;
    Check(jobs.Available(0, &why), "the sprint can be taken: " + why);
    Check(!jobs.Available(1, &why) && why.find("Reef sprint") != std::string::npos, "the classic needs the sprint done first: " + why);
    Check(!jobs.Accept(2, &why) && jobs.GetState() == game::JobSystem::State::None && !race.NextGridArmed(), "and job.accept refuses it, nothing armed: " + why);
    Check(!jobs.Available(2, &why) && why.find("from 20:00 to 05:00") != std::string::npos, "the night run, not at noon: " + why);
    jobs.Tick(22.0f, 0.0f);
    Check(jobs.Available(2, &why), "at 22:00 it can be: " + why);
    jobs.Tick(3.0f, 0.0f);
    Check(jobs.Available(2, &why), "and at 03:00, over midnight: " + why);
    jobs.Tick(12.0f, 0.0f);
    Check(!jobs.Available(3, &why) && why.find("'Nobody', which this level does not have") != std::string::npos, "a job that requires a name the level lacks: never: " + why);
    Check(!jobs.Available(4, &why) && why.find("not in this version") != std::string::npos, "a kind of a later step: on the board, not taken: " + why);

    // The interact key: the helm hands control and Uses nothing; the board hands none and its key opens the window.
    {
        game::BoatHelm helm{ world, [](std::string, double) {} };
        Check(helm.Controls() != nullptr && !helm.Use(scene, nullptr), "the helm: its key hands control, it Uses nothing");
        game::Interactable& board = jobs.Board();
        RenderableObject* target = nullptr;
        Check(board.InReach(scene, Math::float3(36.5f, 1.1f, 85.5f), target) && !board.InReach(scene, Math::float3(39.5f, 1.1f, 84.0f), target),
              "the board within 3 m of it, not 4.5 m");
        Check(board.Controls() == nullptr && board.Use(scene, nullptr) && jobs.WantsCursor(), "the board: no control; its key opens the window, which takes the mouse");
        jobs.CloseWindows();
        Check(!jobs.WantsCursor(), "closed");
    }

    // ---- taken, paid ----
    std::uint32_t serial = 0;
    const auto result = [&](bool finished, int place, float time, const std::string& boat)
    {
        game::RaceResult r;
        r.serial = ++serial;
        r.player = true;
        r.job = jobs.Ticket();
        r.finished = finished;
        r.place = place;
        r.of = 3;
        r.time = finished ? time : -1.0f;
        r.boat = boat;
        r.laps = 1;
        r.splits = { 0.5f, 0.5f * time, time };
        return r;
    };
    const auto coins = [&] { return profile.Data().coins; };
    const auto record = [&](std::size_t index) { return jobs.RecordOf(jobs.Jobs()[index]); };
    Check(jobs.Accept(1, &why), "job.accept:1 takes the sprint: " + why);
    {
        const Json grid = Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"]["nextGrid"];
        Check(jobs.GetState() == game::JobSystem::State::Taken && grid["armed"] == true && grid["track"] == "reef" && grid["laps"] == 1 && grid["boats"] == 0 &&
                  grid["job"] == jobs.Ticket(),
              "taken: its grid armed on reef, one lap, nobody beside the player, its ticket -- " + grid.dump());
        const Json raceBlock = Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"];
        Check(raceBlock.contains("splitsNow") && raceBlock["result"].contains("splits") && !raceBlock["result"].contains("splitsNow"),
              "the race's block: splitsNow beside the last result, not in it");
    }
    Check(!jobs.Accept(3, &why) && why.find("one job at a time") != std::string::npos, "one job at a time: " + why);
    jobs.Settle(result(false, 1, 0.0f, "small_yacht"));
    Check(coins() == 0 && !record(0).done && jobs.GetState() == game::JobSystem::State::Result && !race.NextGridArmed(),
          "not finished: nothing paid, not done; the job is over, its grid gone, its result up");
    jobs.CloseWindows();
    Check(jobs.Accept(1, &why), "taken again: " + why);
    jobs.Settle(result(true, 1, 120.0f, "small_yacht")); // par 110: bronze up to 126.5
    Check(coins() == 42 && record(0).done && record(0).medal == game::Medal::Bronze && record(0).best == 120.0f, "bronze: 120 x 0.35 = 42, done");
    Check(jobs.Accept(1, &why), "the sprint again");
    jobs.Settle(result(true, 1, 121.0f, "small_yacht"));
    Check(coins() == 42 && record(0).best == 120.0f, "bronze again: nothing, the best kept");
    Check(jobs.Accept(1, &why), "and again");
    jobs.Settle(result(true, 1, 108.0f, "small_yacht"));
    Check(coins() == 120 && record(0).medal == game::Medal::Gold && record(0).best == 108.0f && record(0).splits.size() == 3 && record(0).splits[1] == 54.0f,
          "gold: the difference, 120 - 42 = 78 -- 120 in all; the best run's splits kept");
    {
        const Json listed = Json::parse("{" + jobs.ReadoutJson().substr(1) + "}")["job"]["jobs"][0];
        Check(listed["done"] == true && listed["medal"] == "gold" && listed["splits"] == 3 && listed["best"].get<float>() == 108.0f,
              "get_readouts' board list holds it: done, gold, the best and its splits -- " + listed.dump());
    }
    Check(jobs.Accept(1, &why), "and again");
    jobs.Settle(result(true, 1, 112.0f, "small_yacht"));
    Check(coins() == 120 && record(0).medal == game::Medal::Gold, "silver under a gold: nothing");
    Check(jobs.Accept(1, &why), "on a boat it has no par for");
    jobs.Settle(result(true, 1, 50.0f, "police_boat"));
    Check(coins() == 120 && record(0).medal == game::Medal::Gold &&
              Json::parse("{" + jobs.ReadoutJson().substr(1) + "}")["job"]["result"]["why"].get<std::string>().find("no par") != std::string::npos,
          "no par for the boat: no medal, nothing");
    Check(record(0).best == 50.0f, "the job's best is its best run on any boat (the splits a later run is held to)");

    // The race: open now (the sprint is done). Its rivals as the grid's boats, at their levels.
    Check(jobs.Available(1, &why), "the classic is open once the sprint is done: " + why);
    Check(jobs.Accept(2, &why), "job.accept:2 takes it: " + why);
    {
        const Json grid = Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"]["nextGrid"];
        Check(grid["track"] == "" && grid["laps"] == 2 && grid["boats"] == 2, "its grid: the level's first course, two laps, two boats -- " + grid.dump());
    }
    jobs.Settle(result(true, 2, 300.0f, "small_yacht"));
    Check(coins() == 120 + 126, "P2: 200 x 0.6 x 1.05 (hard and easy rivals) = 126");
    Check(jobs.Accept(2, &why), "the race again");
    jobs.Settle(result(true, 1, 290.0f, "small_yacht"));
    Check(coins() == 246 + 210, "P1 again pays again: 200 x 1.0 x 1.05 = 210");
    Check(jobs.Accept(2, &why), "and again");
    jobs.Settle(result(false, 3, 0.0f, "small_yacht"));
    Check(coins() == 456, "not finished: nothing");
    jobs.CloseWindows();

    // A race without a job pays nothing; nor does a job's race the player abandoned -- each settled while the same job is
    // taken again (its ticket a new one), so only the ticket tells them apart. Both faster than the best: kept, were they paid.
    Check(jobs.Accept(1, &why), "the sprint taken once more");
    const game::RaceResult abandoned = result(true, 1, 40.0f, "fast_boat_13");
    Check(jobs.Abandon("the check") && jobs.GetState() == game::JobSystem::State::None && !race.NextGridArmed(), "abandoned: no job, no grid");
    Check(jobs.Accept(1, &why) && jobs.Ticket() != abandoned.job, "and taken again: a new ticket");
    jobs.Settle(abandoned);
    Check(coins() == 456 && record(0).best == 50.0f && jobs.GetState() == game::JobSystem::State::Taken, "the abandoned job's race: nothing paid, nothing kept");
    game::RaceResult free = result(true, 1, 30.0f, "fast_boat_13");
    free.job = 0;
    jobs.Settle(free);
    Check(coins() == 456 && record(0).best == 50.0f && jobs.GetState() == game::JobSystem::State::Taken, "a race without a job: nothing");
    Check(jobs.Abandon("the check"), "dropped");

    // ---- the session ends; the level's sprint is renamed (its id kept): its progress stays ----
    jobs.End();
    race.Forget();
    profiles.End();
    game::LevelGameData renamed = fromFile;
    renamed.jobs[0].name = "Reef dash";
    renamed.jobs[1].required = { "Reef dash" };
    begin(renamed);
    Check(coins() == 456, "the coins came back from the file");
    const game::JobRecord kept = record(0);
    Check(kept.done && kept.medal == game::Medal::Gold && kept.best == 50.0f && jobs.Available(1, &why), "renamed: its progress kept -- the key is the id's");
    game::Job byName = jobs.Jobs()[0];
    byName.id = 0;
    Check(game::JobKeyOf(path, byName) == "jobs_check#Reef dash" && profile.Data().jobs.count(game::JobKeyOf(path, byName)) == 0,
          "the trap: a key by name finds nothing for the renamed job");
    jobs.End();
    race.Forget();
    profiles.End();

    // §3.4's place table, alone: a race's fourth with the fleet's rivals (medium) earns 0.15 of it.
    game::Job night = fromFile.jobs[2];
    game::RaceResult fourth;
    fourth.finished = true;
    fourth.place = 4;
    Check(game::PayFor(night, fourth, {}).coins == 8, "P4 of a race with the fleet's rivals: 50 x 0.15 x 1.0 = 7.5 -> 8");
}

// docs/gameplay_activities_plan.md J5: NightLamps' label table, the one a play session holds (§3.6). Released, every lamp
// burns as the level says (1); held, a label not switched on is dark and a lamp without one untouched; a label on at once
// is 1, one bought warms up as the evening's switch-on does (0.5^exponent half-way through Turn On); released again, all 1;
// held again, the table forgotten (the next session starts from the profile).
void TestNightLampLabels()
{
    const LampLabel a = LampLabelOf("t5_a");
    const LampLabel b = LampLabelOf("t5_b");
    Check(LampLabelOf("") == 0 && a != 0 && a == LampLabelOf("t5_a") && a != b && LampLabelName(a) == "t5_a" && LampLabelName(0).empty() &&
              LampLabelName(0xfffe).empty(),
          "a label is interned: one number a name, 0 for none, \"\" for a number never given out");
    NightLamps lamps;
    NightLamps::Params p;
    p.randomDelaySec = 0.0f;
    p.turnOnFlicker = 0.0f;
    const Math::float3 here(3.0f, 1.0f, -7.0f);
    lamps.Tick(0.016, 20.0f, false, p);
    Check(!lamps.LabelsHeld() && lamps.LabelLevel(a, here) == 1.0f && lamps.LabelLevel(0, here) == 1.0f, "outside a session a labelled lamp burns as the level says");
    lamps.HoldLabels(true);
    Check(lamps.LabelsHeld() && lamps.LabelLevel(a, here) == 0.0f && lamps.LabelLevel(b, here) == 0.0f && lamps.LabelLevel(0, here) == 1.0f,
          "held: a label not bought is dark, a lamp without one untouched");
    lamps.SetLabel(a, true, true);
    Check(lamps.LabelOn(a) && lamps.LabelLevel(a, here) == 1.0f && lamps.LabelLevel(b, here) == 0.0f, "a label bought before, as the session begins: lit at once");
    lamps.SetLabel(b, true, false);
    Check(lamps.LabelLevel(b, here) == 0.0f, "bought now: it warms up from 0");
    lamps.Tick(0.75, 20.0f, false, p);
    const float half = lamps.LabelLevel(b, here);
    Check(std::fabs(half - std::pow(0.5f, p.turnOnExponent)) < 1.0e-4f, "half-way through Turn On: 0.5^exponent, as the evening's switch-on: " + std::to_string(half));
    lamps.Tick(1.0, 20.0f, false, p);
    Check(lamps.LabelLevel(b, here) == 1.0f && lamps.LabelLevel(a, here) == 1.0f, "and full once Turn On has passed");
    lamps.HoldLabels(false);
    Check(!lamps.LabelsHeld() && lamps.LabelLevel(LampLabelOf("t5_c"), here) == 1.0f, "released (Stop): every lamp as the level says");
    lamps.HoldLabels(true);
    Check(!lamps.LabelOn(a) && lamps.LabelLevel(a, here) == 0.0f, "held again: the table forgotten -- the next session starts from the profile");
}

// J5: lights bought on the board. A purchase reads its unlock and price (a reward is not its key: a problem); one without an
// unlock sells nothing; without the coins refused, nothing taken; bought -- while a job is taken -- the price out, the
// label in the profile (on disk at once), done (a requires names it), its lamps ordered on with the warm-up; a second time
// refused. Stop -> Play by the session's hooks on a scene: still bought, its lamps held and the bought label lit, the
// level's lamps counted (a label no lamp carries is not for sale); Stop releases them.
void TestLightsForSale(const EditorActionContext& actionCtx)
{
    Scene& scene = actionCtx.editor.scene;
    const ProfileCheckFolder where("lights_check");
    game::RequestProfileSlot(1, nullptr);
    const std::string path = "data/levels/lights_check.json";
    Json level = Json::array();
    std::uint64_t nextId = 100;
    for (int i = 0; i < 3; ++i)
    {
        for (const float z : { -10.0f, 10.0f })
        {
            level.push_back({ { "id", nextId++ }, { "name", "buoy" }, { "type", "staticMesh" }, { "mesh", "models/box/box.mesh.json" },
                              { "position", { 100.0f * static_cast<float>(i), 0.0f, z } }, { "raceGate", i + 1 } });
        }
    }
    level.push_back({ { "id", 300 }, { "name", "Board" }, { "type", "staticMesh" }, { "mesh", "models/box/box.mesh.json" }, { "position", { 35.0f, 1.1f, 84.0f } },
                      { "jobBoard", true } });
    level.push_back({ { "id", 310 }, { "name", "Tent" }, { "type", "staticMesh" }, { "mesh", "models/box/box.mesh.json" }, { "position", { 10.0f, 0.5f, 20.0f } },
                      { "sleep", true } });
    for (const char* job : {
             R"({"id": 501, "name": "Harbour lights", "type": "job", "kind": "purchase", "position": [0, 0, 0], "unlock": "harbour", "price": 150})",
             R"({"id": 502, "name": "Pier lights", "type": "job", "kind": "purchase", "position": [0, 0, 0], "unlock": "pier", "price": 40, "requires": "Harbour lights"})",
             R"({"id": 503, "name": "Nothing", "type": "job", "kind": "purchase", "position": [0, 0, 0], "price": 10})",
             R"({"id": 504, "name": "Paid", "type": "job", "kind": "purchase", "position": [0, 0, 0], "unlock": "x", "reward": 50})",
             R"({"id": 505, "name": "Sprint", "type": "job", "kind": "timeTrial", "position": [0, 0, 0], "reward": 10})" })
    {
        level.push_back(Json::parse(job));
    }
    game::PlayWorld world;
    world.BeginLevel(path);
    for (const Json& o : level) { world.LevelObject(o, o.value("enabled", true)); }
    world.EndLevel();
    const game::LevelGameData& data = world.LevelData();
    Check(data.tents.size() == 1 && data.tents[0].z == 20.0f && data.boards.size() == 1, "the level's tent (\"sleep\": true) and board, where they stand");
    Check(data.jobs.size() == 5, "five jobs");
    const game::Job& harbour = data.jobs[0];
    Check(harbour.kind == game::JobKind::Purchase && harbour.Title() == "Harbour lights" && harbour.unlock == "harbour" && harbour.price == 150 && harbour.reward == 0 &&
              harbour.problems.empty(),
          "a purchase's keys: unlock, price -- no reward");
    {
        std::string problems;
        for (const std::string& one : data.jobs[2].problems) { problems += one + "; "; }
        for (const std::string& one : data.jobs[3].problems) { problems += one + "; "; }
        Check(problems.find("has no 'unlock'") != std::string::npos && problems.find("'reward' is not a key of a purchase job") != std::string::npos,
              "a purchase without an unlock, one with a reward: problems, not a throw -- " + problems);
    }

    game::Profile profile;
    game::ProfileSystem profiles{ profile };
    game::Race race;
    game::CargoSystem cargo;
    game::JobSystem jobs{ profile, race, cargo };
    const auto coins = [&] { return profile.Data().coins; };
    profiles.Begin();
    race.Begin(data.course);
    jobs.Begin(data);
    jobs.Tick(12.0f, 0.0f);
    std::string why;
    Check(!jobs.Accept(1, &why) && why.find("costs 150, 0 in hand") != std::string::npos && coins() == 0 && !jobs.Bought(jobs.Jobs()[0]) && jobs.TakeLampOrders().empty(),
          "without the coins: refused, nothing taken, no lamp ordered -- " + why);
    Check(!jobs.Available(1, &why) && why.find("Harbour lights") != std::string::npos, "the pier's lights need the harbour's bought first: " + why);
    Check(!jobs.Available(2, &why) && why.find("sells no lamp") != std::string::npos, "one without an unlock is not for sale: " + why);
    Check(game::GrantProfileCoins(&profile, 200) && coins() == 200, "200 coins granted");
    Check(jobs.Accept(5, &why) && jobs.GetState() == game::JobSystem::State::Taken, "the sprint taken: " + why);
    Check(jobs.Accept(1, &why) && coins() == 50 && profile.Data().unlocked.count("lights_check:harbour") == 1 && jobs.RecordOf(jobs.Jobs()[0]).done &&
              jobs.GetState() == game::JobSystem::State::Taken && jobs.Active() == &jobs.Jobs()[4],
          "bought while the sprint is taken: 150 out, the label in the profile, done; the sprint goes on -- " + why);
    {
        const std::vector<game::JobSystem::LampOrder> orders = jobs.TakeLampOrders();
        Check(orders.size() == 1 && orders[0].label == "harbour" && orders[0].on && !orders[0].instant && jobs.TakeLampOrders().empty(),
              "its lamps ordered on, warming up -- once");
    }
    Check(ProfileCheckFolder::Bytes(profile.Path()).find("lights_check:harbour") != std::string::npos, "on disk at once: " + profile.Path());
    const bool again = jobs.Accept(1, &why); // apart: a Check's message is built in any order with its condition
    Check(!again && why == "'Harbour lights' bought" && coins() == 50, "a second time: refused, nothing taken -- " + why);
    Check(jobs.Available(1, &why), "the pier's lights for sale now: " + why);
    {
        const Json block = Json::parse("{" + jobs.ReadoutJson().substr(1) + "}")["job"];
        Check(block["jobs"][0]["bought"] == true && block["jobs"][0]["price"] == 150 && block["jobs"][0]["lamps"] == -1 && block["boughtLabels"] == Json::array({ "harbour" }) &&
                  block["lampsHeld"] == false,
              "get_readouts' job block: bought, its price, its lamps not counted (no scene), the labels bought -- " + block.dump());
    }
    Check(jobs.Abandon("the check"), "the sprint dropped");
    jobs.End();
    race.Forget();
    profiles.End();

    // ---- Stop -> Play, by the session's hooks on a scene with a lamp sold as "harbour" ----
    LightManager& lm = scene.GetLightManager();
    PointLightDesc lamp;
    lamp.luminousFluxLm = 800.0f;
    lamp.unlock = LampLabelOf("harbour");
    lm.PointLights().push_back({});
    lm.PointLights().back().SetDesc(lamp);
    profiles.Begin();
    race.Begin(data.course);
    jobs.OnSessionBegin(scene, data);
    jobs.Tick(12.0f, 0.0f);
    const NightLamps& lamps = scene.GetNightLamps();
    Check(coins() == 50 && jobs.Bought(jobs.Jobs()[0]) && jobs.BoughtLabels() == std::vector<std::string>{ "harbour" }, "Play again: still bought, the coins as they were");
    Check(lamps.LabelsHeld() && lamps.LabelOn(LampLabelOf("harbour")) && !lamps.LabelOn(LampLabelOf("pier")) &&
              lamps.LabelLevel(LampLabelOf("harbour"), lamp.position) == 1.0f && lamps.LabelLevel(LampLabelOf("pier"), lamp.position) == 0.0f,
          "the session's lamps: held, the bought label lit at once, the other dark");
    Check(jobs.LampsOf(0) == 1 && scene.CountLampsLabelled("harbour") == 1 && jobs.LampsOf(1) == 0, "the level's lamps counted: one sold as harbour, none as pier");
    Check(!jobs.Available(1, &why) && why.find("no lamp of the level carries 'pier'") != std::string::npos, "a label no lamp carries is not for sale: " + why);
    jobs.OnSessionEnd(scene);
    Check(!lamps.LabelsHeld() && lamps.LabelLevel(LampLabelOf("pier"), lamp.position) == 1.0f, "Stop: every lamp as the level says");
    race.Forget();
    profiles.End();
    lm.PointLights().pop_back();
}

// J5: the tent. Dawn and dusk where the sun crosses the lamps' switch on the level's day (the minute before on the other
// side), noon and midnight; the tent within 3 m, not 4.5, only in a session; its key opens the window; a sleep is the clock
// the next frame sets, once; the session's end puts the level's time back -- only when slept; a level without a time of
// day refuses.
void TestTentSleep(const EditorActionContext& actionCtx)
{
    Scene& scene = actionCtx.editor.scene;
    TimeOfDaySettings s;
    s.present = true;
    s.timeHours = 23.0f;
    const float dawn = game::SleepHours(s, game::SleepUntil::Dawn);
    const float dusk = game::SleepHours(s, game::SleepUntil::Dusk);
    const double minute = 1.0 / 60.0;
    const double edge = s.lampSunElevationDeg;
    Check(dawn > 2.0f && dawn < 11.0f && dusk > 13.0f && dusk < 22.0f, "dawn " + std::to_string(dawn) + " and dusk " + std::to_string(dusk) + " on the level's day");
    Check(SunElevationAtHours(s, dawn) >= edge && SunElevationAtHours(s, dawn - minute) < edge && SunElevationAtHours(s, dusk) < edge &&
              SunElevationAtHours(s, dusk - minute) >= edge,
          "each the first minute past the lamps' switch: woken at dawn they are out, at dusk they burn");
    Check(game::SleepHours(s, game::SleepUntil::Noon) == 12.0f && game::SleepHours(s, game::SleepUntil::Midnight) == 0.0f, "noon 12:00, midnight 0:00");

    game::LevelGameData data;
    data.tents = { Math::float3(10.0f, 0.5f, 20.0f) };
    game::SleepSystem sleep;
    game::Interactable& tent = sleep.TentRef();
    RenderableObject* target = nullptr;
    Check(!tent.InReach(scene, Math::float3(11.0f, 0.5f, 21.0f), target) && !sleep.OpenWindow() && !sleep.Sleep(game::SleepUntil::Noon), "outside a session: no tent, no sleep");
    sleep.Begin(data, &s);
    Check(tent.InReach(scene, Math::float3(11.5f, 0.5f, 22.0f), target) && !tent.InReach(scene, Math::float3(14.5f, 0.5f, 20.0f), target), "the tent within 3 m, not 4.5");
    Check(tent.Controls() == nullptr && tent.Use(scene, nullptr) && sleep.WindowOpen() && sleep.WantsCursor(), "its key opens the window, which takes the mouse");
    Check(sleep.ChoiceHours(game::SleepUntil::Dawn) == dawn && sleep.Sleep(game::SleepUntil::Dawn) && !sleep.WindowOpen(), "sleep until dawn: the window closes");
    Check(sleep.TakeWanted() == dawn && sleep.TakeWanted() < 0.0f, "the clock the next frame sets is dawn's -- once");
    {
        const Json block = Json::parse("{" + sleep.ReadoutJson().substr(1) + "}")["sleep"];
        Check(block["slept"] == true && block["tents"] == 1 && std::fabs(block["hours"].get<float>() - dawn) < 1.0e-3f && block["levelHours"].get<float>() == 23.0f,
              "get_readouts' sleep block: slept, the clock now dawn's, the level's 23:00 -- " + block.dump());
    }
    Check(sleep.End() == 23.0f, "the session's end: the level's 23:00 back");
    sleep.Begin(data, &s);
    Check(sleep.End() < 0.0f, "not slept: nothing put back");
    sleep.Begin(data, nullptr);
    std::string why;
    Check(!sleep.Sleep(game::SleepUntil::Dawn, &why) && why.find("no time of day") != std::string::npos && sleep.End() < 0.0f, "a level without a time of day: " + why);
}

// J8 (docs/gameplay_activities_plan.md §3.6): the finds. Read the same from the file and the document; picked up within
// 1.5 m, the nearest first; its object out of the level's sight at the hand-over, its key and coins in the profile's file;
// the whole set pays its worth once more; Stop shows every one, the next session hides what the profile holds, and an
// emptied profile gives them back.
void TestFinds(const EditorActionContext& actionCtx)
{
    const ProfileCheckFolder folder("finds_check");
    Scene& scene = actionCtx.editor.scene;
    const std::string path = "data/levels/finds_check.json";
    std::vector<Json> level;
    for (const char* o : { R"({"id": 9801, "name": "star A", "type": "staticMesh", "position": [0, 0.2, 0], "collect": "starfish"})",
                           R"({"id": 9802, "name": "star B", "type": "staticMesh", "position": [1, 0.2, 0], "collect": "starfish"})",
                           R"({"id": 9803, "name": "shell", "type": "staticMesh", "position": [50, 1, 50], "collect": "shells"})",
                           R"({"id": 9804, "name": "star off", "type": "staticMesh", "position": [0, 0.2, 0], "collect": "starfish", "enabled": false})",
                           R"({"id": 9805, "name": "a number", "type": "staticMesh", "position": [0, 0.2, 0], "collect": 5})",
                           R"({"name": "no id", "type": "staticMesh", "position": [0, 0.2, 0], "collect": "starfish"})" })
    {
        level.push_back(Json::parse(o));
    }
    game::PlayWorld world;
    world.BeginLevel(path);
    for (const Json& o : level) { world.LevelObject(o, o.value("enabled", true)); }
    world.EndLevel();
    const game::LevelGameData& data = world.LevelData();
    game::LevelGameData fromDocument;
    for (const Json& o : level)
    {
        const EditorObject object = EditorSceneDocument::ObjectFromJson(EditorObjectId{ o.value("id", std::uint64_t{ 0 }) }, o);
        if (!object.enabled) { continue; }
        game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, game::ObjectPlace{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale }, fromDocument);
    }
    bool same = data.finds.size() == 4 && fromDocument.finds.size() == 4;
    for (std::size_t i = 0; same && i < data.finds.size(); ++i)
    {
        const game::LevelFind& a = data.finds[i];
        const game::LevelFind& b = fromDocument.finds[i];
        same = a.id == b.id && a.name == b.name && a.set == b.set && a.position.x == b.position.x && a.position.y == b.position.y && a.position.z == b.position.z;
    }
    Check(same, "four finds, the same from the file and from the document (not the disabled one, not the number)");

    // Their objects in the world, as the loader puts them there.
    struct NoObjects final : RuntimeObjects
    {
        RenderableObjectBase* Spawn(std::unique_ptr<RenderableObjectBase>, Lifetime) override { return nullptr; }
        std::size_t Despawn(const std::vector<const RenderableObjectBase*>&) override { return 0; }
    } noObjects;
    threading::RoleScope sync(threading::ThreadRole::Sync);
    for (const std::uint64_t id : { 9801, 9802, 9803 }) { scene.AddObjectWithEditorId(std::make_unique<StaticMesh>("", "", "", L""), id); }
    const auto seen = [&] // which of A, B and the shell the level shows
    {
        std::string text;
        for (const std::uint64_t id : { 9801, 9802, 9803 }) { text += scene.FindEditorObject(id)->IsVisibleGame() && scene.FindEditorObject(id)->IsVisible() ? '+' : '-'; }
        return text;
    };

    game::Profile profile;
    profile.Open(3);
    game::FindsSystem finds(profile);
    game::Interactable& hand = finds.AtHand();
    RenderableObject* target = nullptr;
    const Math::float3 byA(0.4f, 0.0f, 0.0f);
    const auto handOver = [&] { finds.OnHandOver(scene, nullptr, noObjects); };
    const auto counts = [&]
    {
        std::string text;
        for (const game::FindsSystem::Set& set : finds.Sets()) { text += set.name + " " + std::to_string(set.found) + "/" + std::to_string(set.total) + " "; }
        return text;
    };
    Check(!hand.InReach(scene, byA, target) && !hand.Use(scene, nullptr), "outside a session: nothing to pick up");
    finds.Begin(data);
    handOver();
    Check(finds.Finds().size() == 3 && counts() == "starfish 0/2 shells 0/1 " && seen() == "+++", "two sets, the one without an id left out: " + counts() + seen());
    Check(!hand.InReach(scene, Math::float3(2.6f, 0.0f, 0.0f), target) && !hand.InReach(scene, Math::float3(0.0f, 2.0f, 0.0f), target), "1.6 m away, and 1.8 m over it: out of reach");
    Check(hand.InReach(scene, byA, target) && hand.Controls() == nullptr && finds.ReadoutJson().find("\"atHand\":\"star A\"") != std::string::npos, "the nearer of two within reach: " + finds.ReadoutJson());
    const std::uint32_t casters = scene.GetStaticSetVersion();
    Check(hand.Use(scene, nullptr) && !hand.Use(scene, nullptr) && profile.Data().coins == 5 && profile.Data().collected.count("finds_check#9801") == 1,
          "the key picks it up, once: 5 coins, its key in the profile (" + std::to_string(profile.Data().coins) + ")");
    {
        // In the file at once: a crash after it costs no find.
        std::string file;
        Check(vfs::ReadText(profile.Path(), file) && file.find("finds_check#9801") != std::string::npos, "the profile's file holds it before the session ends: " + profile.Path());
    }
    handOver();
    Check(seen() == "-++" && scene.GetStaticSetVersion() != casters, "gone from the level at the hand-over, and the casters told: " + seen());
    Check(finds.HudLine() == L"STARFISH 1/2   +5 COINS", "the HUD's line says the set's count and the coins");
    Check(hand.InReach(scene, byA, target) && hand.Use(scene, nullptr) && profile.Data().coins == 20 && finds.HudLine() == L"STARFISH 2/2 ALL FOUND   +15 COINS",
          "the other from the same spot; the whole set pays its worth once more: 20 coins (" + std::to_string(profile.Data().coins) + ")");
    Check(!hand.InReach(scene, byA, target), "nothing left there");
    handOver();
    finds.End();
    handOver();
    Check(seen() == "+++" && finds.HudLine().empty(), "Stop shows them all again: " + seen());
    profile.Close();

    // Play again, from the file.
    game::Profile again;
    again.Open(3);
    game::FindsSystem next(again);
    next.Begin(data);
    next.OnHandOver(scene, nullptr, noObjects);
    Check(again.Data().coins == 20 && next.Sets()[0].found == 2 && next.Sets()[1].found == 0 && seen() == "--+" && !next.AtHand().InReach(scene, byA, target),
          "the next session: the two out of the level from its first frame, the count the same -- " + seen());
    // Stop and Play with no hand-over between them, over a profile emptied meanwhile: what is hidden is still known.
    Check(game::ResetProfile(&again), "profile.reset in the session");
    next.End();
    next.Begin(data);
    next.OnHandOver(scene, nullptr, noObjects);
    Check(seen() == "+++" && next.Sets()[0].found == 0, "an emptied profile: they lie where they lay -- " + seen());
    Check(next.AtHand().InReach(scene, byA, target) && next.AtHand().Use(scene, nullptr), "picked up anew");
    next.OnHandOver(scene, nullptr, noObjects);
    Check(seen() == "-++" && game::ResetProfile(&again), "hidden, and the profile emptied under the session");
    next.Tick();
    next.OnHandOver(scene, nullptr, noObjects);
    Check(seen() == "+++", "back the next frame -- " + seen());
    // The level goes: nothing of it is held, or shown again.
    Check(next.AtHand().InReach(scene, byA, target) && next.AtHand().Use(scene, nullptr), "one more");
    next.OnHandOver(scene, nullptr, noObjects);
    next.OnLevelGone();
    next.End();
    const game::FindsSystem::Orders orders = next.TakeOrders();
    Check(orders.hide.empty() && orders.show.empty(), "its level gone: no object of it to show");
    again.Close();
    for (const std::uint64_t id : { 9801, 9802, 9803 }) { scene.RemoveEditorObject(id); }
}

// J6 (docs/gameplay_activities_plan.md §3.5): the cargo. The loss rule (game::CargoHolds) on step 1's measured rows
// (tools/cargo_rows.txt, tools/cargo_measure.py --extract: the moving rows, thinned without changing the rule) -- below the
// hump nothing is shed, full throttle into the waves sheds off the light boats, and the arm: the slam's threshold x10 sheds
// nothing there. The slots and the slot a box is shed from. A box shed off a boat at 15 m/s in a physics world: a second
// later no faster than the boat, no jerk on the way (the arm: one put in its slot, inside the hull's box -- Jolt throws it
// out). A delivery without a scene: loaded in `from` slow, a box shed by a slam and picked up off the water, shed again,
// handed over in `to` -- paid the share; out of time -- nothing; a boat without slots loads nothing. (A zone's inside,
// outside and a turned rectangle: TestJobs, step 2.)
void TestCargo()
{
    // ---- the rule on the measured rows ----
    struct CargoRun
    {
        std::string boat;
        std::string arm;
        int rep = 0;
        int measured = 0; // the script's count at 0.75 / 30 deg x 0.75 s
        std::vector<std::array<float, 4>> rows; // seconds, slamUncapped, tiltDeg, planing
    };
    std::vector<CargoRun> runs;
    {
        std::ifstream in("tools/cargo_rows.txt"); // vfs-ok: a check reading the repository's tools
        std::string line;
        while (std::getline(in, line))
        {
            if (line.empty() || line[0] == '#') { continue; }
            std::istringstream fields(line);
            if (line.rfind("run ", 0) == 0)
            {
                CargoRun run;
                std::string word;
                fields >> word >> run.boat >> run.arm >> run.rep >> run.measured;
                runs.push_back(std::move(run));
                continue;
            }
            std::array<float, 4> row{};
            if (!runs.empty() && (fields >> row[0] >> row[1] >> row[2] >> row[3])) { runs.back().rows.push_back(row); }
        }
    }
    std::size_t rowCount = 0;
    for (const CargoRun& run : runs) { rowCount += run.rows.size(); }
    Check(runs.size() >= 12 && rowCount > 1000, "tools/cargo_rows.txt: " + std::to_string(runs.size()) + " runs, " + std::to_string(rowCount) + " rows");
    const auto shed = [](const CargoRun& run, const game::CargoRule& rule, bool planingCounts = true)
    {
        game::CargoWatch watch;
        int boxes = 0;
        float previous = run.rows.empty() ? 0.0f : run.rows[0][0];
        for (const std::array<float, 4>& row : run.rows)
        {
            boxes += game::CargoHolds(watch, row[1], planingCounts ? row[3] : 1.0f, row[2], row[0] - previous, rule) != game::CargoLoss::None ? 1 : 0;
            previous = row[0];
        }
        return boxes;
    };
    const game::CargoRule rule; // the owner's: 0.75 of the weight, 30 deg for 0.75 s
    Check(rule.slam == 0.75f && rule.tiltDeg == 30.0f && rule.tiltSeconds == 0.75f, "the rule's numbers are the owner's (В6)");
    int careful = 0;
    int carefulBySlam = 0; // the arm: the slam alone, whatever the speed -- the rule until 2026-12-22
    std::map<std::string, int> full;
    bool asScript = true;
    std::string table;
    for (const CargoRun& run : runs)
    {
        const int boxes = shed(run, rule);
        asScript = asScript && std::abs(boxes - run.measured) <= 1; // a float's tie against the script's double, at most
        if (run.arm == "t25")
        {
            careful += boxes;
            carefulBySlam += shed(run, rule, false);
        }
        if (run.arm == "full_into") { full[run.boat] += boxes; }
        table += run.boat + " " + run.arm + " #" + std::to_string(run.rep) + ": " + std::to_string(boxes) + " (script " + std::to_string(run.measured) + "); ";
    }
    Check(asScript, "the game's rule counts as the measurement's script does: " + table);
    Check(careful == 0, "below the hump (25 % throttle) no boat sheds a box: " + table);
    Check(carefulBySlam > 0, "the arm: the same rows by the slam alone shed " + std::to_string(carefulBySlam) + " -- it is the planing share that keeps them");
    // Two runs of 25 s each: the yacht sheds 4-6 boxes from series to series, the fast boat 13-16.
    Check(full["small_yacht"] >= 3 && full["fast_boat_13"] >= 5, "full throttle into the waves sheds boxes off the light boats: " + table);
    game::CargoRule tenfold = rule;
    tenfold.slam *= 10.0f;
    int fullTenfold = 0;
    for (const CargoRun& run : runs) { fullTenfold += run.arm == "full_into" ? shed(run, tenfold) : 0; }
    Check(fullTenfold == 0, "the arm: the slam's threshold x10 -- full throttle sheds nothing (" + std::to_string(fullTenfold) + "): the slam part is what sheds");
    {
        // The rule's own shape: a slam is judged once it stops rising, once; a capsize sheds a box each tiltSeconds.
        game::CargoWatch watch;
        std::string order;
        for (const float slam : { 0.0f, 0.0f, 0.4f, 0.9f, 0.85f, 0.8f, 0.78f })
        {
            order += game::CargoLossName(game::CargoHolds(watch, slam, 1.0f, 0.0f, 1.0f / 60.0f, rule));
            order += ' ';
        }
        Check(order == "none none none none slam none none ", "a fresh slam to 0.9: one box, the frame it stops rising -- " + order);
        // Below the hump the same slam sheds nothing; a boat that comes onto the plane while it fades sheds nothing either.
        game::CargoWatch slow;
        int slowly = 0;
        const float slams[] = { 0.0f, 0.0f, 0.4f, 1.9f, 1.8f, 1.7f, 1.6f };
        for (int i = 0; i < 7; ++i) { slowly += game::CargoHolds(slow, slams[i], i < 4 ? 0.0f : 1.0f, 0.0f, 1.0f / 60.0f, rule) != game::CargoLoss::None ? 1 : 0; }
        Check(slowly == 0, "a slam of 1.9 below the hump: no box");
        const physics::VesselSettings yacht;
        Check(game::PlaningShare(yacht, yacht.humpSpeed) == 0.0f && game::PlaningShare(yacht, yacht.planeSpeed) == 1.0f && game::PlaningShare(yacht, -20.0f) == 0.0f,
              "the planing share: 0 up to the hump, 1 on the plane, 0 astern");
        game::CargoWatch tilt;
        int tilts = 0;
        for (int i = 0; i < 96; ++i) { tilts += game::CargoHolds(tilt, 0.0f, 0.0f, 35.0f, 1.0f / 60.0f, rule) == game::CargoLoss::Tilt ? 1 : 0; }
        Check(tilts == 2, "on its side for 1.6 s: a box at 0.75 s and one at 1.5 s (" + std::to_string(tilts) + ")");
        game::CargoWatch rolls;
        int rolled = 0;
        for (int i = 0; i < 400; ++i) { rolled += game::CargoHolds(rolls, 0.0f, 0.0f, i % 50 < 40 ? 35.0f : 10.0f, 1.0f / 60.0f, rule) != game::CargoLoss::None ? 1 : 0; }
        Check(rolled == 0, "rolls past 30 deg of 0.67 s each shed nothing (" + std::to_string(rolled) + ")");
    }

    // ---- the slots ----
    physics::VesselSettings boat; // forward +x: its starboard is -z
    boat.cargoCount = 5.0f;
    boat.cargoX = 1.0f;
    boat.cargoY = 0.5f;
    boat.cargoZ = 0.6f;
    boat.cargoSpacing = 0.8f;
    const std::vector<Math::float3> slots = game::CargoSlots(boat);
    const auto at = [](const Math::float3& a, float x, float y, float z) { return std::fabs(a.x - x) < 1.0e-4f && std::fabs(a.y - y) < 1.0e-4f && std::fabs(a.z - z) < 1.0e-4f; };
    Check(slots.size() == 5 && at(slots[0], 1.0f, 0.5f, 0.6f) && at(slots[1], 1.0f, 0.5f, -0.6f) && at(slots[2], 0.2f, 0.5f, 0.6f) && at(slots[4], -0.6f, 0.5f, 0.6f),
          "two rows toward the stern, the second the first's mirror across the centreline");
    Check(game::CargoSlotSide(boat, slots[0]) == -1.0f && game::CargoSlotSide(boat, slots[1]) == 1.0f, "the first row is the port one here (+z of a bow along +x)");
    {
        physics::VesselSettings row = boat;
        row.cargoZ = 0.0f;
        row.cargoCount = 3.0f;
        const std::vector<Math::float3> one = game::CargoSlots(row);
        Check(one.size() == 3 && at(one[1], 0.2f, 0.5f, 0.0f) && at(one[2], -0.6f, 0.5f, 0.0f) && game::CargoSlotSide(row, one[0]) == 0.0f, "on the centreline: one row");
        physics::VesselSettings none;
        Check(game::CargoSlots(none).empty() && game::CargoSlotCount(none) == 0, "a boat without cargo keys has no slots");
    }
    {
        std::vector<bool> held(5, true);
        Check(game::CargoShedSlot(boat, held, 1.0f) == 3 && game::CargoShedSlot(boat, held, -1.0f) == 4, "the aftmost box on the low side goes");
        held = { true, false, true, false, false };
        Check(game::CargoShedSlot(boat, held, 1.0f) == 2, "the low side empty: the aftmost of the others");
        Check(game::CargoShedSlot(boat, std::vector<bool>(5, false), 1.0f) == -1, "none held: none");
    }

    // ---- a box shed at 15 m/s: as fast as the boat, no jerk ----
    class CargoBody final : public RenderableObject
    {
    public:
        explicit CargoBody(std::string path) : RenderableObject("", L""), path_(std::move(path)) {}
        const std::string& GetGeometryPath() const override { return path_; }
        bool IsSimpleRender() const override { return false; }

    private:
        std::string path_; // a custom shape reads no file; the world only wants a name
    };
    const auto shaped = [](CargoBody& object, const Math::float3& half, float mass)
    {
        physics::CollisionSettings shape;
        shape.shape = physics::ShapeKind::Custom;
        physics::CollisionPrimitive part;
        part.kind = physics::PrimitiveKind::Box;
        part.halfExtents = half;
        shape.primitives.push_back(part);
        shape.mass = mass;
        physics::SetCollision(object, shape);
        physics::SetMotion(object, physics::Motion::Dynamic);
    };
    const auto centreOf = [](const RenderableObject& object)
    {
        const Math::mat4 model = object.HasRenderOffset() ? object.GetAuthoredModelMatrix() * object.GetRenderOffset() : object.GetAuthoredModelMatrix();
        return Math::float3(model.m._41, model.m._42, model.m._43);
    };
    physics::VesselHull hull;
    hull.settings = &boat;
    hull.position = Math::float3(0.0f, 0.0f, 0.0f);
    hull.forward = Math::float3(1.0f, 0.0f, 0.0f);
    hull.up = Math::float3(0.0f, 1.0f, 0.0f);
    hull.scale = Math::float3(1.0f, 1.0f, 1.0f);
    hull.velocity = Math::float3(15.0f, 0.0f, 0.0f);
    hull.angularVelocity = Math::float3(0.0f, 0.0f, 0.0f);
    hull.speed = 15.0f;
    hull.halfLength = 3.0f;
    hull.halfBeam = 1.2f;
    const game::CargoDrop drop = game::DropPlace(hull, slots[1], 1.0f);
    Check(at(drop.position, 1.0f, 0.75f, -1.65f) && at(drop.velocity, 15.0f, 0.0f, 0.0f),
          "over the starboard side, out of the hull's box by half a box and 0.2 m, at the slot's along and height, at the boat's speed");
    {
        physics::VesselHull turning = hull;
        turning.angularVelocity = Math::float3(0.0f, 1.0f, 0.0f); // turning to port at 1 rad/s
        const game::CargoDrop swung = game::DropPlace(turning, slots[1], 1.0f);
        Check(at(swung.velocity, 15.0f - 1.65f, 0.0f, -1.0f), "turning: the hull's point there moves at v + w x r");
    }
    // In a world of its own, no water: the hull (6 x 1 x 2.4 m, 2 t) and the box both fall -- only what they do to each
    // other parts them. Each frame's relative speed and the box's change of speed besides gravity.
    const auto run = [&](const Math::float3& boxAt, float& worstRelative, float& worstJerk, float& endBox, float& endHull)
    {
        threading::RoleScope role(threading::ThreadRole::Game);
        physics::World world;
        CargoBody hullBody("j6-hull");
        CargoBody boxBody("j6-box");
        hullBody.SetPosition(hull.position);
        boxBody.SetPosition(boxAt);
        shaped(hullBody, Math::float3(hull.halfLength, 0.5f, hull.halfBeam), 2000.0f);
        shaped(boxBody, Math::float3(0.5f * game::kCargoBox, 0.5f * game::kCargoBox, 0.5f * game::kCargoBox), game::kCargoBoxMass);
        constexpr float kDt = 1.0f / 60.0f;
        const auto frame = [&world]()
        {
            world.Tick(kDt);
            world.KickStep();
            world.FinishStep();
            world.SyncPoses();
        };
        frame(); // the bodies are built
        world.SetBodyVelocity(world.BodyOf(&hullBody), hull.velocity, Math::float3(0.0f, 0.0f, 0.0f));
        world.SetBodyVelocity(world.BodyOf(&boxBody), drop.velocity, Math::float3(0.0f, 0.0f, 0.0f));
        Math::float3 lastBox = centreOf(boxBody);
        Math::float3 lastHull = centreOf(hullBody);
        Math::float3 lastBoxVelocity = drop.velocity;
        worstRelative = worstJerk = 0.0f;
        for (int i = 0; i < 60; ++i)
        {
            frame();
            const Math::float3 box = centreOf(boxBody);
            const Math::float3 hullAt = centreOf(hullBody);
            const Math::float3 boxVelocity = (box - lastBox) / kDt;
            const Math::float3 hullVelocity = (hullAt - lastHull) / kDt;
            worstRelative = std::max(worstRelative, (boxVelocity - hullVelocity).Length());
            // From the third frame: a pose is the step before's (SyncPoses), so the first frame still shows the body at rest.
            if (i > 1) { worstJerk = std::max(worstJerk, (boxVelocity - lastBoxVelocity - Math::float3(0.0f, -9.81f * kDt, 0.0f)).Length()); }
            endBox = std::sqrt(boxVelocity.x * boxVelocity.x + boxVelocity.z * boxVelocity.z);
            endHull = std::sqrt(hullVelocity.x * hullVelocity.x + hullVelocity.z * hullVelocity.z);
            lastBox = box;
            lastHull = hullAt;
            lastBoxVelocity = boxVelocity;
        }
    };
    char text[256];
    float relative = 0.0f, jerk = 0.0f, boxSpeed = 0.0f, hullSpeed = 0.0f;
    run(drop.position, relative, jerk, boxSpeed, hullSpeed);
    std::snprintf(text, sizeof(text), "relative %.2f m/s at worst, jerk %.2f m/s, after 1 s the box %.2f m/s, the boat %.2f", relative, jerk, boxSpeed, hullSpeed);
    Check(relative < 0.5f && jerk < 0.5f && boxSpeed <= hullSpeed + 0.1f, std::string("a box shed at 15 m/s goes with the boat, no jerk: ") + text);
    // The arm: in its slot, inside the hull's box -- the way a body made there would start.
    run(game::HullPoint(hull, Math::float3(1.0f, 0.0f, -0.6f)), relative, jerk, boxSpeed, hullSpeed);
    std::snprintf(text, sizeof(text), "relative %.2f m/s at worst, jerk %.2f m/s, after 1 s the box %.2f m/s, the boat %.2f", relative, jerk, boxSpeed, hullSpeed);
    Check(relative >= 0.5f || jerk >= 0.5f, std::string("the arm: a box made inside the hull is thrown out -- the check sees it: ") + text);

    // ---- a delivery, no scene ----
    const ProfileCheckFolder where("cargo_check");
    game::RequestProfileSlot(1, nullptr);
    game::LevelGameData data;
    for (const char* object : {
             R"({"id": 601, "name": "Dock", "type": "zone", "shape": "circle", "radius": 10, "position": [0, 0, 0]})",
             R"({"id": 602, "name": "Pier", "type": "zone", "shape": "rect", "halfX": 10, "halfZ": 5, "position": [200, 0, 0], "rotationDeg": [0, 30, 0]})",
             R"({"id": 603, "name": "Coast", "type": "zone", "shape": "spline", "points": [[0, 0, 0], [10, 0, 0]], "position": [0, 0, 300]})",
             R"({"id": 701, "name": "Haul", "type": "job", "kind": "delivery", "position": [0, 0, 0], "from": "Dock", "to": "Pier", "cargo": 4, "reward": 100, "timeLimit": 120})",
             R"({"id": 702, "name": "Lost", "type": "job", "kind": "delivery", "position": [0, 0, 0], "from": "Nowhere", "to": "Pier", "reward": 10})",
             R"({"id": 703, "name": "Shore", "type": "job", "kind": "delivery", "position": [0, 0, 0], "from": "Dock", "to": "Coast", "reward": 10})",
             R"({"id": 704, "name": "Odd", "type": "job", "kind": "delivery", "position": [0, 0, 0], "cargo": 40, "laps": 2})" })
    {
        const Json o = Json::parse(object);
        game::ObjectPlace place;
        place.position = Math::float3(o["position"][0].get<float>(), o["position"][1].get<float>(), o["position"][2].get<float>());
        place.yawDeg = o.contains("rotationDeg") ? o["rotationDeg"][1].get<float>() : 0.0f;
        game::ReadGameKeys(o, o["type"].get<std::string>(), o["id"].get<std::uint64_t>(), o["name"].get<std::string>(), place, data);
    }
    Check(data.jobs.size() == 4 && data.zones.size() == 3, "four jobs, three zones");
    const game::Job& haul = data.jobs[0];
    Check(haul.kind == game::JobKind::Delivery && haul.from == "Dock" && haul.to == "Pier" && haul.cargo == 4 && haul.reward == 100 && haul.timeLimit == 120.0f && haul.problems.empty(),
          "a delivery's keys: from, to, cargo, reward, timeLimit");
    {
        std::string problems;
        for (const std::string& p : data.jobs[3].problems) { problems += p + "; "; }
        Check(data.jobs[3].cargo == 16 && problems.find("no 'from'") != std::string::npos && problems.find("no 'to'") != std::string::npos &&
                  problems.find("'cargo' is out of 1-16") != std::string::npos && problems.find("'laps' is not a key of a delivery job") != std::string::npos,
              "no zones, 40 boxes, laps: problems, not a throw -- " + problems);
    }
    game::Profile profile;
    game::ProfileSystem profiles{ profile };
    game::Race race;
    game::CargoSystem cargo;
    game::JobSystem jobs{ profile, race, cargo };
    profiles.Begin();
    race.Begin(data.course);
    jobs.Begin(data);
    jobs.Tick(12.0f, 0.0f);
    std::string why;
    Check(jobs.Available(0, &why), "the delivery between two zones can be taken: " + why);
    Check(!jobs.Available(1, &why) && why.find("no zone called 'Nowhere'") != std::string::npos, "one naming a zone the level has not cannot: " + why);
    Check(!jobs.Available(2, &why) && why.find("spline") != std::string::npos, "nor one whose zone is a spline: " + why);
    Check(jobs.Accept(1) && jobs.GetState() == game::JobSystem::State::Taken && cargo.Status().phase == game::CargoStatus::Phase::Waiting && cargo.Status().wanted == 4,
          "taken: its four boxes wait in the dock");
    CargoBody yacht("models/small_yacht/small_yacht.mesh.json");
    hull.object = &yacht;
    hull.atHelm = true;
    hull.velocity = Math::float3(0.0f, 0.0f, 0.0f);
    std::vector<Math::float3> afloat;
    const auto frames = [&](float seconds)
    {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f + 0.5f); ++i)
        {
            cargo.Step({ hull }, afloat, 1.0f / 60.0f);
            jobs.Tick(12.0f, 1.0f / 60.0f);
        }
    };
    hull.position = Math::float3(50.0f, 0.0f, 0.0f);
    hull.speed = 0.5f;
    frames(2.0f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Waiting, "a boat still outside the dock loads nothing");
    hull.position = Math::float3(5.0f, 0.0f, 0.0f);
    hull.speed = 3.0f;
    frames(2.0f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Waiting && cargo.Status().inZone, "in it at 3 m/s: nothing");
    hull.speed = 0.5f;
    frames(0.9f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Waiting, "slow for 0.9 s: not yet");
    frames(0.2f);
    const game::CargoStatus loaded = cargo.Status();
    Check(loaded.phase == game::CargoStatus::Phase::Loaded && loaded.loaded == 4 && loaded.held == 4 && loaded.slots == 5 && loaded.boat == "small_yacht" &&
              jobs.GetState() == game::JobSystem::State::Running,
          "slow for a second in the dock: four boxes aboard (of five slots), the clock runs");
    // A slam: below the hump the boxes hold, on the plane one goes over the low side.
    for (const float speed : { 4.0f, 12.0f })
    {
        Check(cargo.Status().held == 4, "a slam of 1.1 of the weight at 4 m/s sheds nothing");
        hull.speed = speed;
        for (const float slam : { 0.1f, 0.1f, 0.6f, 1.1f, 1.0f, 0.1f })
        {
            hull.slamUncapped = slam;
            frames(1.0f / 60.0f);
        }
    }
    Check(cargo.Status().held == 3 && cargo.Status().afloat == 1 && cargo.Status().shed == 1, "and at 12 m/s one box");
    // Lying still by it: back into its slot (every box's place given: only the one afloat is read).
    hull.slamUncapped = 0.0f;
    hull.speed = 0.5f;
    afloat.assign(4, Math::float3(hull.position.x, 0.0f, hull.position.z + hull.halfBeam + 1.5f));
    frames(1.1f);
    Check(cargo.Status().held == 4 && cargo.Status().afloat == 0, "lying still within reach of it for a second: picked up");
    afloat.assign(4, Math::float3(hull.position.x, 0.0f, hull.position.z + hull.halfBeam + 3.0f));
    hull.speed = 12.0f;
    for (const float slam : { 0.1f, 0.1f, 0.9f, 0.8f })
    {
        hull.slamUncapped = slam;
        frames(1.0f / 60.0f);
    }
    afloat.assign(4, Math::float3(hull.position.x, 0.0f, hull.position.z + hull.halfBeam + 3.0f));
    hull.speed = 0.5f;
    hull.slamUncapped = 0.0f;
    frames(2.0f);
    Check(cargo.Status().held == 3 && cargo.Status().afloat == 1, "one shed again, 3 m off the side: out of reach, left");
    {
        // get_readouts names where it lies (a script puts the boat beside it).
        const Json block = Json::parse("{" + cargo.StatusJson().substr(1) + "}")["cargo"];
        const Math::float3 at = afloat[0];
        Check(block["afloatAt"].size() == 1 && std::fabs(block["afloatAt"][0][0].get<float>() - at.x) < 0.01f &&
                  std::fabs(block["afloatAt"][0][2].get<float>() - at.z) < 0.01f,
              "the readout's afloatAt: the one box afloat, where it lies -- " + block.dump());
    }
    const std::int64_t coinsBefore = profile.Data().coins;
    hull.position = Math::float3(206.0f, 0.0f, 4.0f); // in the turned pier, near its far end
    frames(1.1f);
    Check(jobs.GetState() == game::JobSystem::State::Result && cargo.Status().phase == game::CargoStatus::Phase::Idle && jobs.Active() == nullptr,
          "slow for a second in the pier: handed over, the job is over, its boxes disarmed");
    Check(profile.Data().coins - coinsBefore == 75 && jobs.RecordOf(jobs.Jobs()[0]).done, "three of four boxes: 75 of 100 coins, done (" + std::to_string(profile.Data().coins - coinsBefore) + " paid)");
    {
        const Json block = Json::parse("{" + jobs.ReadoutJson().substr(1) + "}")["job"];
        Check(block["result"]["delivered"] == 3 && block["result"]["cargo"] == 4 && block["result"]["shed"] == 2 && block["result"]["inTime"] == true &&
                  block["cargo"]["phase"] == "idle" && block["cargo"]["objects"] == 0,
              "get_readouts' job block: the result's delivery, the cargo idle -- " + block.dump());
    }
    // Out of time: aboard, then two minutes go by.
    jobs.CloseWindows();
    Check(jobs.Accept(1), "taken again: a delivery pays every time");
    hull.position = Math::float3(0.0f, 0.0f, 0.0f);
    frames(1.1f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Loaded, "loaded again");
    // All four shed, out of reach: still in the pier, an empty boat hands over nothing -- the job goes on.
    hull.speed = 12.0f;
    afloat.assign(4, Math::float3(hull.position.x, 0.0f, hull.position.z + hull.halfBeam + 3.0f));
    for (int box = 0; box < 4; ++box)
    {
        for (const float slam : { 0.1f, 0.9f, 0.8f })
        {
            hull.slamUncapped = slam;
            frames(1.0f / 60.0f);
        }
    }
    hull.slamUncapped = 0.0f;
    Check(cargo.Status().held == 0 && cargo.Status().afloat == 4, "four slams: all four afloat");
    hull.position = Math::float3(206.0f, 0.0f, 4.0f);
    hull.speed = 0.5f;
    frames(1.5f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Loaded && jobs.GetState() == game::JobSystem::State::Running &&
              cargo.Status().note.find("NOTHING ABOARD") != std::string::npos && jobs.HudLine().find(L"NOTHING ABOARD") != std::wstring::npos,
          "an empty boat still in the pier hands over nothing: the job goes on, and the HUD says why");
    hull.position = Math::float3(100.0f, 0.0f, 0.0f);
    hull.speed = 6.0f;
    frames(117.0f);
    Check(jobs.GetState() == game::JobSystem::State::Running, "118.7 s: still running");
    frames(2.0f);
    Check(jobs.GetState() == game::JobSystem::State::Result && profile.Data().coins - coinsBefore == 75 && cargo.Status().phase == game::CargoStatus::Phase::Idle,
          "past 120 s: over, nothing paid");
    // A boat without slots: nothing to load; abandoned, its boxes go.
    jobs.CloseWindows();
    Check(jobs.Accept(1), "taken a third time");
    physics::VesselSettings bare;
    hull.settings = &bare;
    hull.position = Math::float3(0.0f, 0.0f, 0.0f);
    hull.speed = 0.0f;
    frames(2.0f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Waiting && cargo.Status().note.find("NO CARGO") != std::string::npos, "a boat with no slots loads nothing, and says so");
    hull.settings = &boat;
    frames(1.1f);
    Check(cargo.Status().phase == game::CargoStatus::Phase::Loaded && jobs.Abandon("the check") && cargo.Status().phase == game::CargoStatus::Phase::Idle,
          "abandoned aboard: the boxes are disarmed");
    jobs.End();
    profiles.End();
}

// J7 (docs/gameplay_activities_plan.md): a salvage. Its keys; where its boxes lie (game::SalvagePlaces: in the zone, apart,
// the same by the same seed, off what is not open water); without a scene -- a pass at full throttle takes nothing up, nor
// does lying by one at 2.1 m/s, at 1.9 m/s a second does; a full deck takes no more; handed over for the share; a box
// carried off, or under physics.killY, comes back once each time; another boat goes on while nothing is aboard; the
// hand-over waits for a box being taken up; out of time; a zone with no open water says so. And the editor's road: placeJob
// with its zone, setJob at.
void TestSalvage(const EditorActionContext& actionCtx)
{
    // ---- the places ----
    levelzone::Footprint rect;
    rect.shape = levelzone::Shape::Rect;
    rect.centre = Math::float3(100.0f, 0.0f, -40.0f);
    rect.yawDeg = 30.0f;
    rect.halfX = 40.0f;
    rect.halfZ = 6.0f;
    levelzone::Footprint disc;
    disc.halfX = disc.halfZ = 20.0f;
    const auto apart = [](const std::vector<Math::float3>& places)
    {
        float nearest = 1.0e9f;
        for (std::size_t i = 0; i < places.size(); ++i)
        {
            for (std::size_t j = i + 1; j < places.size(); ++j) { nearest = std::min(nearest, std::hypot(places[i].x - places[j].x, places[i].z - places[j].z)); }
        }
        return nearest;
    };
    const auto allIn = [](const levelzone::Footprint& zone, const std::vector<Math::float3>& places)
    { return std::all_of(places.begin(), places.end(), [&](const Math::float3& p) { return levelzone::Contains(zone, p); }); };
    const std::vector<Math::float3> inRect = game::SalvagePlaces(rect, 16, 7, nullptr);
    const std::vector<Math::float3> inDisc = game::SalvagePlaces(disc, 16, 7, nullptr);
    levelzone::Footprint unturned = rect;
    unturned.yawDeg = 0.0f;
    Check(inRect.size() == 16 && inDisc.size() == 16 && allIn(rect, inRect) && allIn(disc, inDisc), "sixteen boxes lie in a turned rectangle, sixteen in a circle");
    Check(!allIn(unturned, inRect), "the arm: the same rectangle unturned does not hold them");
    Check(apart(inRect) >= game::kSalvageApart && apart(inDisc) >= game::kSalvageApart,
          "none nearer another than 1.5 m: " + std::to_string(apart(inRect)) + ", " + std::to_string(apart(inDisc)));
    const auto same = [](const std::vector<Math::float3>& a, const std::vector<Math::float3>& b)
    { return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const Math::float3& p, const Math::float3& q) { return p.x == q.x && p.z == q.z; }); };
    Check(same(inRect, game::SalvagePlaces(rect, 16, 7, nullptr)) && !same(inRect, game::SalvagePlaces(rect, 16, 8, nullptr)), "one seed, one set of places; another, others");
    const auto eastOnly = [](const Math::float3& p) { return p.x > 10.0f; };
    const std::vector<Math::float3> east = game::SalvagePlaces(disc, 4, 7, eastOnly);
    Check(east.size() == 4 && std::all_of(east.begin(), east.end(), eastOnly), "a shore over the zone's west: the boxes lie in its east");
    Check(game::SalvagePlaces(disc, 4, 7, [](const Math::float3&) { return false; }).empty(), "no open water at all: none");
    levelzone::Footprint puddle;
    puddle.halfX = puddle.halfZ = 1.0f;
    const std::size_t fit = game::SalvagePlaces(puddle, 16, 7, nullptr).size();
    Check(fit >= 1 && fit < 16, "a zone 2 m across has no room for sixteen: " + std::to_string(fit));

    // ---- a box on the water ----
    // Calm water at 0 in a world of its own: how deep the box lies, and the way back from under physics.killY.
    class Calm final : public physics::WaterSurface
    {
    public:
        bool Present() const override { return true; }
        bool HasWaves() const override { return false; }
        float Level() const override { return 0.0f; }
        float SampleHeight(float, float, float) const override { return 0.0f; }
    };
    class Crate final : public RenderableObject
    {
    public:
        Crate() : RenderableObject("", L"")
        {
            physics::CollisionSettings shape;
            shape.shape = physics::ShapeKind::Custom;
            physics::CollisionPrimitive part;
            part.kind = physics::PrimitiveKind::Box;
            part.halfExtents = Math::float3(0.5f * game::kCargoBox, 0.5f * game::kCargoBox, 0.5f * game::kCargoBox);
            shape.primitives.push_back(part);
            shape.mass = game::kCargoBoxMass;
            physics::SetCollision(*this, shape);
        }
        const std::string& GetGeometryPath() const override { return path_; }
        bool IsSimpleRender() const override { return false; }
        Math::float3 At() const
        {
            const Math::mat4 model = HasRenderOffset() ? GetAuthoredModelMatrix() * GetRenderOffset() : GetAuthoredModelMatrix();
            return Math::float3(model.m._41, model.m._42, model.m._43);
        }

    private:
        std::string path_ = "j7-crate";
    };
    {
        threading::RoleScope role(threading::ThreadRole::Game);
        const Calm calm;
        physics::World world;
        world.SetWater(&calm);
        Crate crate;
        Crate byDefault;
        crate.SetPosition(Math::float3(0.0f, 0.3f, 0.0f));
        byDefault.SetPosition(Math::float3(20.0f, 0.3f, 0.0f));
        game::SetCargoAfloat(crate);
        physics::SetBuoyant(byDefault, true); // the arm: the same kilograms, the assets' default factor
        physics::SetMotion(byDefault, physics::Motion::Dynamic);
        const auto run = [&world](int frames)
        {
            for (int i = 0; i < frames; ++i)
            {
                world.Tick(1.0f / 60.0f);
                world.KickStep();
                world.FinishStep();
                world.SyncPoses();
            }
        };
        run(1200);
        const auto under = [](const Crate& box) { return (0.5f * game::kCargoBox - box.At().y) / game::kCargoBox; }; // the share of its height
        Check(std::fabs(under(crate) - 0.31f) < 0.03f, "40 kg in half a metre: a third of the box under water: " + std::to_string(under(crate)));
        Check(under(byDefault) > 0.85f, "the arm: by the assets' default factor nine tenths are: " + std::to_string(under(byDefault)));
        // physics.killY above it: the world lets it lie asleep where it fell; put back on the water it floats again.
        const float killY = physics::GameSettings().killY;
        world.PlaceBody(world.BodyOf(&crate), Math::float3(0.0f, -30.0f, 0.0f), Math::quat());
        physics::GameSettings().killY = -20.0f;
        run(30);
        const float fell = crate.At().y;
        world.PlaceBody(world.BodyOf(&crate), Math::float3(5.0f, 0.0f, 0.0f), Math::quat());
        run(600);
        physics::GameSettings().killY = killY;
        Check(world.GetStats().fellOut >= 1 && fell < -20.0f && std::fabs(under(crate) - 0.31f) < 0.03f && std::fabs(crate.At().x - 5.0f) < 0.5f,
              "from under physics.killY (" + std::to_string(fell) + " m) back to its place: afloat again, " + std::to_string(under(crate)) + " under");
        world.SetWater(nullptr);
    }

    // ---- the keys, the routes ----
    const ProfileCheckFolder where("salvage_check");
    game::RequestProfileSlot(1, nullptr);
    game::LevelGameData data;
    for (const char* object : {
             R"({"id": 601, "name": "Wreck", "type": "zone", "shape": "circle", "radius": 40, "position": [0, 0, 0]})",
             R"({"id": 602, "name": "Pier", "type": "zone", "shape": "circle", "radius": 10, "position": [300, 0, 0]})",
             R"({"id": 701, "name": "Flotsam", "type": "job", "kind": "salvage", "position": [0, 0, 0], "at": "Wreck", "to": "Pier", "cargo": 3, "reward": 90, "timeLimit": 120})",
             R"({"id": 702, "name": "Odd", "type": "job", "kind": "salvage", "position": [0, 0, 0], "from": "Wreck", "to": "Pier"})" })
    {
        const Json o = Json::parse(object);
        game::ObjectPlace place;
        place.position = Math::float3(o["position"][0].get<float>(), o["position"][1].get<float>(), o["position"][2].get<float>());
        game::ReadGameKeys(o, o["type"].get<std::string>(), o["id"].get<std::uint64_t>(), o["name"].get<std::string>(), place, data);
    }
    const game::Job& flotsam = data.jobs[0];
    Check(flotsam.kind == game::JobKind::Salvage && flotsam.at == "Wreck" && flotsam.to == "Pier" && flotsam.cargo == 3 && flotsam.reward == 90 && flotsam.timeLimit == 120.0f &&
              flotsam.problems.empty(),
          "a salvage's keys: at, to, cargo, reward, timeLimit");
    {
        std::string problems;
        for (const std::string& p : data.jobs[1].problems) { problems += p + "; "; }
        Check(problems.find("no 'at'") != std::string::npos && problems.find("'from' is not a key of a salvage job") != std::string::npos,
              "no zone for its boxes, a delivery's key: problems -- " + problems);
    }
    game::Profile profile;
    game::ProfileSystem profiles{ profile };
    game::Race race;
    game::CargoSystem cargo;
    game::JobSystem jobs{ profile, race, cargo };
    profiles.Begin();
    race.Begin(data.course);
    jobs.Begin(data);
    jobs.Tick(12.0f, 0.0f);
    std::string why;
    Check(jobs.Available(0, &why) && !jobs.Available(1, &why) && why.find("'at'") != std::string::npos, "the one with both zones can be taken, the other says why: " + why);

    // ---- a salvage, no scene ----
    class Boat final : public RenderableObject
    {
    public:
        explicit Boat(std::string path) : RenderableObject("", L""), path_(std::move(path)) {}
        const std::string& GetGeometryPath() const override { return path_; }
        bool IsSimpleRender() const override { return false; }

    private:
        std::string path_;
    };
    Boat yacht("models/small_yacht/small_yacht.mesh.json");
    Boat police("models/police_boat/police_boat.mesh.json");
    physics::VesselSettings two; // two slots
    two.cargoCount = 2.0f;
    two.cargoY = 0.5f;
    two.cargoZ = 0.4f;
    two.cargoSpacing = 0.6f;
    physics::VesselHull hull;
    hull.settings = &two;
    hull.object = &yacht;
    hull.atHelm = true;
    hull.forward = Math::float3(1.0f, 0.0f, 0.0f);
    hull.up = Math::float3(0.0f, 1.0f, 0.0f);
    hull.scale = Math::float3(1.0f, 1.0f, 1.0f);
    hull.velocity = Math::float3(0.0f, 0.0f, 0.0f);
    hull.angularVelocity = Math::float3(0.0f, 0.0f, 0.0f);
    hull.halfLength = 3.0f;
    hull.halfBeam = 1.2f;
    const std::vector<Math::float3> lie = { { -20.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, { 20.0f, 0.0f, 0.0f } };
    std::vector<Math::float3> afloat = lie;
    const auto frames = [&](float seconds)
    {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f + 0.5f); ++i)
        {
            cargo.Step({ hull }, afloat, 1.0f / 60.0f);
            jobs.Tick(12.0f, 1.0f / 60.0f);
        }
    };
    const auto beside = [&](const Math::float3& box) { hull.position = Math::float3(box.x, 0.0f, box.z - hull.halfBeam - 1.0f); };
    using Phase = game::CargoStatus::Phase;
    using State = game::JobSystem::State;
    hull.position = Math::float3(200.0f, 0.0f, 0.0f);
    hull.speed = 0.0f;
    Check(jobs.Accept(1) && jobs.GetState() == State::Taken && cargo.Status().phase == Phase::Waiting && cargo.Status().salvage, "taken: a salvage waits for a boat");
    cargo.Lay(lie);
    frames(2.0f);
    Check(cargo.Status().phase == Phase::Waiting && cargo.Status().afloat == 3 && cargo.Status().held == 0 && jobs.DeliveryClock() == 0.0f &&
              jobs.HudLine().find(L"3 box(es) afloat in 'Wreck'") != std::wstring::npos,
          "its three boxes afloat, a boat 200 m off: it waits, no clock");
    // Through the zone at 15 m/s, along the three boxes.
    hull.speed = 15.0f;
    hull.velocity = Math::float3(15.0f, 0.0f, 0.0f);
    for (int i = 0; i < 480; ++i)
    {
        hull.position = Math::float3(-60.0f + 15.0f * static_cast<float>(i) / 60.0f, 0.0f, -2.0f);
        frames(1.0f / 60.0f);
    }
    Check(cargo.Status().phase == Phase::Loaded && jobs.GetState() == State::Running && cargo.Status().held == 0 && cargo.Status().afloat == 3 && cargo.Status().boat == "small_yacht",
          "a pass through them at full throttle: the clock runs, nothing is taken up");
    hull.velocity = Math::float3(0.0f, 0.0f, 0.0f);
    beside(lie[0]);
    hull.speed = 2.1f;
    frames(3.0f);
    Check(cargo.Status().held == 0, "3 s beside one at 2.1 m/s: nothing");
    hull.speed = 1.9f;
    frames(0.9f);
    Check(cargo.Status().held == 0, "0.9 s at 1.9 m/s: not yet");
    frames(0.2f);
    Check(cargo.Status().held == 1 && cargo.Status().afloat == 2, "a second at 1.9 m/s: taken up");
    // Another boat's helm with a box aboard the first: the box's boat stays the carrying one.
    physics::VesselHull other = hull;
    other.object = &police;
    other.position = Math::float3(0.0f, 0.0f, 60.0f);
    hull.atHelm = false;
    for (int i = 0; i < 60; ++i) { cargo.Step({ hull, other }, afloat, 1.0f / 60.0f); }
    Check(cargo.Status().boat == "small_yacht" && cargo.Status().held == 1, "another boat's helm, a box aboard the first: it stays the first's");
    hull.atHelm = true;
    beside(lie[1]);
    frames(1.1f);
    Check(cargo.Status().held == 2 && cargo.Status().afloat == 1, "the second: both slots full");
    beside(lie[2]);
    frames(3.0f);
    Check(cargo.Status().held == 2 && cargo.Status().afloat == 1 && cargo.Status().note.find("NO ROOM") != std::string::npos &&
              jobs.HudLine().find(L"the deck is full") != std::wstring::npos,
          "a full deck takes no more, and the HUD says so");
    // The one left is carried off: back once, though the pose says far for frames yet; then again from under the world.
    const float stray = game::CargoRuleRef().stray;
    afloat[2] = Math::float3(lie[2].x + stray - 1.0f, 0.0f, 0.0f);
    frames(0.5f);
    Check(cargo.Status().returned == 0, "carried 149 m off: left");
    afloat[2] = Math::float3(lie[2].x + stray + 1.0f, 0.0f, 0.0f);
    frames(0.5f);
    Check(cargo.Status().returned == 1, "151 m off: put back, once");
    afloat[2] = lie[2];
    frames(0.1f);
    afloat[2] = Math::float3(lie[2].x, physics::GameSettings().killY - 1.0f, 0.0f);
    frames(0.5f);
    Check(cargo.Status().returned == 2, "under physics.killY: put back, once");
    afloat[2] = lie[2];
    {
        const Json block = Json::parse("{" + jobs.ReadoutJson().substr(1) + "}")["job"];
        Check(block["cargo"]["salvage"] == true && block["cargo"]["returned"] == 2 && block["cargo"]["afloatAt"].size() == 1 && block["jobs"][0]["at"] == "Wreck" &&
                  block["jobs"][0]["to"] == "Pier",
              "get_readouts: the salvage's boxes, its zones -- " + block.dump());
    }
    const std::int64_t coinsBefore = profile.Data().coins;
    hull.position = Math::float3(300.0f, 0.0f, 0.0f);
    frames(1.1f);
    Check(jobs.GetState() == State::Result && profile.Data().coins - coinsBefore == 60 && jobs.RecordOf(jobs.Jobs()[0]).done && cargo.Status().phase == Phase::Idle,
          "two of three handed over: 60 of 90 coins, done (" + std::to_string(profile.Data().coins - coinsBefore) + " paid)");

    // Again: nothing aboard -- whichever boat is at the helm goes on. A box that drifted into the pier: the hand-over waits
    // for it. Then out of time.
    jobs.CloseWindows();
    afloat = lie;
    hull.position = Math::float3(0.0f, 0.0f, -10.0f);
    hull.speed = 5.0f;
    Check(jobs.Accept(1), "taken again: a salvage pays every time");
    cargo.Lay(lie);
    frames(0.1f);
    Check(cargo.Status().phase == Phase::Loaded && cargo.Status().boat == "small_yacht", "the yacht comes for them");
    hull.object = &police;
    frames(0.1f);
    Check(cargo.Status().boat == "police_boat" && cargo.Status().slots == 2, "nothing aboard: the police boat at the helm goes on");
    beside(lie[0]);
    hull.speed = 0.5f;
    frames(1.1f);
    afloat[1] = Math::float3(300.0f, 0.0f, 0.0f);
    afloat[2] = Math::float3(300.0f, 0.0f, 100.0f);
    beside(afloat[1]);
    frames(0.5f);
    Check(cargo.Status().held == 1 && cargo.Status().phase == Phase::Loaded, "in the pier beside a box that drifted there: it is being taken up");
    frames(0.6f);
    Check(cargo.Status().held == 2 && cargo.Status().phase == Phase::Loaded, "taken up, the hand-over waited for it");
    hull.position = Math::float3(100.0f, 0.0f, 0.0f);
    hull.speed = 5.0f;
    frames(119.0f);
    Check(jobs.GetState() == State::Result && profile.Data().coins - coinsBefore == 60, "past its 120 s: over, nothing paid");

    // A boat with no slots; a zone with room for one box; with none.
    jobs.CloseWindows();
    physics::VesselSettings bare;
    hull.settings = &bare;
    hull.position = Math::float3(0.0f, 0.0f, -10.0f);
    afloat = { lie[0] };
    Check(jobs.Accept(1), "taken a third time");
    cargo.Lay(afloat);
    frames(0.5f);
    Check(cargo.Status().phase == Phase::Waiting && cargo.Status().loaded == 1 && cargo.Status().wanted == 3 && cargo.Status().note.find("NO CARGO") != std::string::npos,
          "open water for one box of three; a boat without slots does not start the clock, and says why");
    Check(jobs.Abandon("the check") && cargo.Status().phase == Phase::Idle, "abandoned: the box is disarmed");
    hull.settings = &two;
    Check(jobs.Accept(1), "a fourth time");
    cargo.Lay({});
    frames(0.5f);
    Check(cargo.Status().phase == Phase::Waiting && jobs.HudLine().find(L"NO OPEN WATER") != std::wstring::npos, "a zone on land: no boxes, the HUD says why");
    jobs.End();
    profiles.End();
    Check(cargo.Status().phase == Phase::Idle, "the session's end disarms it");

    // ---- the editor's road ----
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    const auto run = [&](const std::string& answer, std::string& status)
    {
        std::string error;
        EditorIntent intent;
        if (!intentschema::ParseAnswer(answer, intent, error))
        {
            status = "does not parse: " + error;
            return false;
        }
        const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
        if (!preview.executable)
        {
            status = preview.problem;
            return false;
        }
        return ExecuteIntent(actionCtx, stack, preview, status);
    };
    const std::size_t applied = stack.AppliedCount();
    std::string status;
    bool ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"salvage","at":[5,0,5],"name":"T7 Flotsam","zone":"T7 Nowhere","to":"T7 Pier","cargo":3}})", status);
    const EditorObject* placed = editorjob::FindByName(ctx.document, "T7 Flotsam");
    Check(ok && placed && placed->properties.value("at", std::string()) == "T7 Nowhere" && placed->transform.position.x == 5.0f && status.find("zone: no zone called") != std::string::npos,
          "placeJob places a salvage: its zone in the key `at`, its beacon at the action's `at`, a zone the level has not said: " + status);
    ok = run(R"({"kind":"command","action":"setJob","target":{"filter":["T7 Flotsam"]},"params":{"key":"at","value":"T7 Reef"}})", status);
    placed = editorjob::FindByName(ctx.document, "T7 Flotsam");
    Check(ok && placed && editorjob::Read(*placed).at == "T7 Reef", "setJob at: " + status);
    ok = !run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"race","zone":"T7 Reef"}})", status) && status.find("takes no zone") != std::string::npos;
    Check(ok, "a race takes no zone: " + status);
    ok = run(R"({"kind":"command","action":"setJob","target":{"filter":["T7 Flotsam"]},"params":{"key":"kind","value":"delivery"}})", status) && status.find("takes no at") != std::string::npos;
    Check(ok, "a delivery in its place: `at` goes, to and cargo stay: " + status);
    while (stack.AppliedCount() > applied) { stack.Undo(ctx); }
    Check(editorjob::FindByName(ctx.document, "T7 Flotsam") == nullptr, "undone: gone");
}

// J5 in the editor: lights for sale -- setGameKey unlock on the two lights (their environment properties; the runtime light
// rebuilt from them carries the label the scene counts), refused on what does not glow and for a value that is no label;
// sleep on a palm (a tent), refused for a value that is no flag; a purchase job placed, counting the lamps it sells; a key
// of another kind refused at placeJob; kind race drops unlock and price. Undo takes it all away.
void TestLightsForSaleInTheEditor(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    const auto run = [&](const std::string& answer, std::string& status)
    {
        std::string error;
        EditorIntent intent;
        if (!intentschema::ParseAnswer(answer, intent, error))
        {
            status = "does not parse: " + error;
            return false;
        }
        const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
        if (!preview.executable)
        {
            status = preview.problem;
            return false;
        }
        return ExecuteIntent(actionCtx, stack, preview, status);
    };
    const auto lightLabel = [&](std::uint64_t id) {
        for (const EditorObject& light : ctx.document.Environment())
        {
            if (light.id.value == id) { return jsonfield::Value(light.properties, "unlock", std::string("<none>")); }
        }
        return std::string("<no light>");
    };
    std::string status;
    bool ok = false;
    // The two lights' runtime, as a level load makes it (EnvironmentRuntime: a point light, a spot light, in the
    // document's order) -- the lamp document was put together by hand.
    LightManager& lm = ctx.scene.GetLightManager();
    Check(lm.PointLights().empty() && lm.SpotLights().empty(), "the lamp document's scene holds no runtime light yet");
    lm.PointLights().push_back({});
    lm.SpotLights().push_back({});
    // And its ids past the hand-made ones (a level load's road, EditorSceneDocument::Insert): a job placed here took the
    // first palm's id 1, and setJob reached the palm.
    while (ctx.document.AllocateId().value <= 921) {}
    ctx.selection.SetOrdered({ EditorObjectId{ 920 }, EditorObjectId{ 921 } }, EditorObjectId{ 920 });
    ok = run(R"({"kind":"command","action":"setGameKey","target":{"scope":"selected"},"params":{"key":"unlock","value":"t5_harbour"}})", status) &&
         status.find("2 light") != std::string::npos && status.find("no purchase job sells") != std::string::npos;
    Check(ok, "setGameKey unlock sells the two lights, one entry, and says no purchase sells them yet: " + status);
    Check(stack.AppliedCount() == 1 && lightLabel(920) == "t5_harbour" && lightLabel(921) == "t5_harbour", "both lights carry it in the document");
    const std::size_t runtimeSold = ctx.scene.CountLampsLabelled("t5_harbour");
    Check(runtimeSold == 2 && lm.PointLights()[0].GetDesc().unlock == LampLabelOf("t5_harbour"),
          "the runtime lights rebuilt from the document carry the label: " + std::to_string(runtimeSold));
    ctx.selection.Clear();
    ok = !run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"unlock","value":"t5_harbour"}})", status) &&
         status.find("glow") != std::string::npos;
    Check(ok, "palms that do not glow are no lamps to sell: " + status);
    ok = !run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"unlock","value":5}})", status) &&
         status.find("takes a label") != std::string::npos;
    Check(ok, "a number is no label: " + status);
    ok = !run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"sleep","value":"yes"}})", status) &&
         status.find("true or false") != std::string::npos;
    Check(ok, "sleep takes a flag, not a word: " + status);
    ok = run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"sleep"}})", status);
    Check(ok, "setGameKey sleep makes the palms tents: " + status);
    {
        game::LevelGameData tents;
        for (const EditorObject& object : ctx.document.Objects())
        {
            if (object.enabled) { game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, game::ObjectPlace{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale }, tents); }
        }
        Check(tents.tents.size() == 3, "the game reads three tents off the document: " + std::to_string(tents.tents.size()));
    }
    // J8: a find's set is a name, on any mesh.
    for (const char* bad : { R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"collect","value":true}})",
                             R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"collect"}})" })
    {
        ok = !run(bad, status) && status.find("takes a name") != std::string::npos;
        Check(ok, "collect takes a set's name, not a flag: " + status);
    }
    ok = run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"collect","value":"palms"}})", status) &&
         status.find("'palms': 3 object") != std::string::npos;
    Check(ok, "setGameKey collect makes the palms finds of a set: " + status);
    {
        game::LevelGameData level;
        for (const EditorObject& object : ctx.document.Objects())
        {
            if (object.enabled) { game::ReadGameKeys(object.properties, object.type, object.id.value, object.name, game::ObjectPlace{ object.transform.position, object.transform.rotationDeg.y, object.transform.scale }, level); }
        }
        Check(level.finds.size() == 3 && level.finds[0].set == "palms" && level.finds[0].id != 0, "the game reads three finds off the document: " + std::to_string(level.finds.size()));
    }
    ok = run(R"({"kind":"command","action":"setGameKey","target":{"filter":["palm"]},"params":{"key":"collect","value":""}})", status) && status.find("No longer") != std::string::npos;
    Check(ok, "an empty name takes the key away: " + status);
    ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"purchase","at":[1,0,1],"name":"T5 Harbour","unlock":"t5_harbour","price":150}})", status) &&
         status.find("costing 150") != std::string::npos && status.find("2 lamp(s) carry 't5_harbour'") != std::string::npos;
    Check(ok, "placeJob places a purchase, counting the lamps it sells: " + status);
    const EditorObject* sale = editorjob::FindByName(ctx.document, "T5 Harbour");
    Check(sale && sale->properties["price"] == 150 && sale->properties["unlock"] == "t5_harbour" && !sale->properties.contains("reward") &&
              editorjob::Read(*sale).problems.empty(),
          "its keys as the file will hold them: " + (sale ? sale->properties.dump() : std::string("missing")));
    ok = !run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"race","price":10}})", status) && status.find("takes no price") != std::string::npos;
    Check(ok, "a race takes no price: " + status);
    ok = !run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"purchase","reward":10}})", status) && status.find("takes no reward") != std::string::npos;
    Check(ok, "a purchase pays no reward: " + status);
    ok = run(R"({"kind":"command","action":"placeJob","target":{},"params":{"kind":"purchase"}})", status) && status.find("sells no lamp yet") != std::string::npos;
    Check(ok, "a purchase without an unlock is placed, and says it sells nothing yet: " + status);
    Check(editorjob::FindByName(ctx.document, "Lights 1") != nullptr && editorjob::FindByName(ctx.document, "Lights 1")->properties["price"] == 100,
          "named Lights 1 (its kind's first number), costing 100");
    ok = run(R"({"kind":"command","action":"setJob","target":{"filter":["T5 Harbour"]},"params":{"key":"kind","value":"race"}})", status) &&
         status.find("unlock") != std::string::npos && status.find("price") != std::string::npos;
    Check(ok, "made a race, it loses unlock and price, and says so: " + status);
    stack.Undo(ctx);
    sale = editorjob::FindByName(ctx.document, "T5 Harbour");
    Check(sale && sale->properties["kind"] == "purchase" && sale->properties["unlock"] == "t5_harbour", "undo puts them back");
    while (stack.CanUndo()) { stack.Undo(ctx); }
    Check(lightLabel(920) == "<none>" && lightLabel(921) == "<none>" && ctx.scene.CountLampsLabelled("t5_harbour") == 0 && !editorjob::FindByName(ctx.document, "T5 Harbour"),
          "undo takes it all away: the lights not for sale, the runtime's labels gone, the jobs gone");
    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(!object.properties.contains(game::kSleepKey) && !object.properties.contains(game::kCollectKey), "no tent, no find left -- the level saves as before");
    }
    lm.PointLights().clear();
    lm.SpotLights().clear();
}

// MCP's set_settings / reset_settings bookkeeping (core/settings/SettingsSeries; architecture plan R2.n review): a
// fake app with one scalability group "sg.g" over two knobs (a level writes 10 x level into each unpinned one),
// sg.unpin (drops every pin and puts the levels back), a boot --set pin, and an ocean colour readable only while
// there is an ocean.
void TestSettingsSeriesRestores()
{
    struct FakeApp
    {
        std::map<std::string, float> values{ { "sg.g", 2.0f }, { "k1", 7.0f }, { "k2", 15.0f }, { "k3", 5.0f },
                                             { "plain", 1.0f }, { "ocean.c", 0.3f } };
        std::set<std::string> pins{ "k3" }; // k3: a boot --set
        bool ocean = false;
        void Level(float level)
        {
            values["sg.g"] = level;
            for (const char* k : { "k1", "k2" })
            {
                if (pins.count(k) == 0) { values[k] = 10.0f * level; }
            }
        }
    } app;
    settings::SettingsSeries::Host host;
    host.read = [&](const std::string& n, float& out) {
        if (n == "ocean.c" && !app.ocean) { return false; }
        const auto it = app.values.find(n);
        if (it == app.values.end() || n == "sg.unpin") { return false; }
        out = it->second;
        return true;
    };
    host.apply = [&](const std::string& n, float v) {
        if (n == "sg.g") { app.Level(v); return true; }
        if (n == "sg.unpin") { app.pins.clear(); app.Level(app.values["sg.g"]); return true; }
        if (app.values.count(n) == 0) { return false; }
        app.values[n] = v;
        return true;
    };
    host.isAction = [](const std::string& n) { return n == "sg.unpin"; };
    host.rewritesKnobs = [](const std::string& n) { return n.rfind("sg.", 0) == 0; };
    host.knobs = [] { return std::vector<std::string>{ "k1", "k2", "k3" }; };
    host.pins = [&] { return app.pins; };
    host.pin = [&](const std::string& n, bool on) {
        if (n.rfind("k", 0) != 0) { return; } // only the knobs are pinnable (Scalability::Pin)
        if (on) { app.pins.insert(n); } else { app.pins.erase(n); }
    };
    settings::SettingsSeries series;
    Check(series.Set(host, "plain", 2.0f) && series.Set(host, "plain", 3.0f), "set_settings applies, twice");
    Check(series.Set(host, "k3", 9.0f), "a boot-pinned knob is set");
    Check(series.Set(host, "ocean.c", 0.9f), "a name nothing can read yet is still applied");
    app.ocean = true; // a level with an ocean opens; its own colour now
    app.values["ocean.c"] = 0.4f;
    Check(series.Set(host, "ocean.c", 0.5f), "...and set again once it can be read");
    Check(series.Set(host, "k1", 99.0f), "a knob set by hand (pinned now)");
    Check(series.Set(host, "sg.g", 0.0f), "a level change rewrites the unpinned knob");
    Check(app.values["k2"] == 0.0f && app.values["k1"] == 99.0f, "the level wrote k2, the pinned k1 stayed");
    Check(series.Set(host, "sg.unpin", 1.0f), "sg.unpin drops every pin, the boot one too");
    Check(app.pins.empty(), "no pins after sg.unpin");
    const std::string text = series.Restore(host);
    Check(app.values["plain"] == 1.0f, "a name set twice is back at its first value: " + text);
    Check(app.values["k3"] == 5.0f && app.pins.count("k3") == 1, "the boot-pinned knob: its value and its pin back");
    Check(app.values["k1"] == 7.0f && app.pins.count("k1") == 0, "the hand-set knob: its value, unpinned again");
    Check(app.values["k2"] == 15.0f, "a knob only the level rewrote (15 by hand at level 2): 15, not the level's: " + text);
    Check(app.values["sg.g"] == 2.0f, "the group's level back");
    Check(app.values["ocean.c"] == 0.4f, "a name readable only later: back at its value when first readable");
    Check(text.find("Put back") != std::string::npos && text.find("Not readable") == std::string::npos,
          "the answer counts what came back and names nothing left unreadable: " + text);
    // A second series starts clean (the pins as they are now).
    Check(series.Set(host, "k2", 1.0f) && series.Restore(host).find("Put back 1 ") == 0 && app.values["k2"] == 15.0f &&
              app.pins.count("k2") == 0 && app.pins.count("k3") == 1,
          "a second series starts from what the first left");
}

// Architecture plan R9.1: a table of keys reads a section exactly as the hand code did -- an absent key leaves its
// member, a clamped key clamps, a colour is taken only as an array of three, a key of another type throws as value()
// did -- and writes every key back.
void TestKeyTableReadsAsTheHandCodeDid()
{
    struct Section
    {
        bool on = true;
        int steps = 8;
        std::uint32_t count = 3;
        float radius = 1.5f;
        Math::float3 tint{ 1.0f, 1.0f, 1.0f };
        std::string name = "x";
        float a = 0.0f, b = 0.0f; // behind one Custom key
        float glare = 1.0f;
        float arr[3] = { 1.0f, 2.0f, 3.0f };
        float soft = 2.0f;
        float depth = 0.0f;
    };
    static const schema::Table<Section> inner{ { schema::Field("depth", &Section::depth) } };
    const schema::Table<Section> table{ {
        schema::Field("soft", &Section::soft).Tolerant(),
        schema::Nested<Section>("inner", inner),
        schema::Field("on", &Section::on),
        schema::Field("steps", &Section::steps).Clamp(1.0f, 16.0f),
        schema::Field("count", &Section::count),
        schema::Field("radius", &Section::radius).Clamp(0.0f, 10.0f),
        schema::Field("tint", &Section::tint),
        schema::Field("name", &Section::name),
        schema::Custom<Section>("pair",
            [](const Json& j, Section& s) {
                const auto it = j.find("pair");
                if (it != j.end() && it->is_array() && it->size() == 2) { s.a = (*it)[0].get<float>(); s.b = (*it)[1].get<float>(); }
            },
            [](Json& j, const Section& s) { j["pair"] = { s.a, s.b }; }),
        schema::Field("glare", &Section::glare).AtLeast(0.5f),
        schema::Field("arr", &Section::arr),
    } };
    Section s;
    table.Read(Json::parse(R"({"steps": 99, "radius": -2.0, "tint": [0.5, 0.25], "name": "y", "pair": [3, 4],
                               "glare": 0.1, "arr": [7, 8, 9], "soft": "x", "inner": {"depth": 5}})"), s);
    Check(s.soft == 2.0f, "a Tolerant key skips a value of another type, as DirectionalLightJson's Number did");
    Check(s.depth == 5.0f, "a Nested key reads its object through its own table");
    Check(s.glare == 0.5f && s.arr[0] == 7.0f && s.arr[2] == 9.0f, "AtLeast raises to its floor; a float[3] reads its array");
    Check(s.on && s.count == 3u, "an absent key leaves its member as it was");
    Check(s.steps == 16 && s.radius == 0.0f, "a clamped key clamps into its range");
    Check(s.tint.x == 1.0f && s.tint.y == 1.0f && s.tint.z == 1.0f, "a colour is read only as an array of three");
    Check(s.name == "y" && s.a == 3.0f && s.b == 4.0f, "a string and a Custom key are read");
    // R9.6b: a key of another type throws, as value() did, only inside the level loader's scope; the editor's read keeps
    // the member (each kind: a number, a flag, a string, an element of an array of three).
    bool threw = false;
    {
        jsonfield::StrictScope loader;
        try { table.Read(Json::parse(R"({"radius": "far"})"), s); }
        catch (const Json::exception&) { threw = true; }
    }
    Check(threw, "inside the level loader's scope, a key of another type throws, as value() did");
    const Section before = s;
    Section t = s; // the checks below write `s` back
    table.Read(Json::parse(R"({"radius": "far", "on": 1, "steps": "x", "count": null, "name": 3, "arr": [1, "y", 3],
                               "tint": [0.5, true, "z"], "glare": true})"), t);
    Check(t.radius == before.radius && t.on == before.on && t.steps == before.steps && t.count == before.count &&
              t.name == before.name && t.arr[0] == 1.0f && t.arr[1] == before.arr[1] && t.arr[2] == 3.0f &&
              t.tint.x == 0.5f && t.tint.y == 1.0f && t.tint.z == before.tint.z && before.glare == 0.5f && t.glare == 1.0f,
          "outside it (the editor), a key of another type keeps its member: value()'s own conversions still apply "
          "(true is 1 as a float)");
    Section untouched;
    table.Read(Json::parse("[1, 2]"), untouched);
    Check(untouched.steps == 8 && untouched.name == "x", "a section that is not an object is not read");
    const Json written = table.Write(s);
    Check(written.size() == 11 && written["inner"] == Json{ { "depth", 5.0f } } && written["arr"] == Json::array({ 7.0f, 8.0f, 9.0f }) && written["steps"] == 16 && written["tint"] == Json::array({ 1.0f, 1.0f, 1.0f }) &&
          written["pair"] == Json::array({ 3.0f, 4.0f }) && written["name"] == "y",
          "every key is written, the colour as an array, the Custom key by its own write: " + written.dump());
    Section back;
    table.Read(written, back);
    Check(back.steps == s.steps && back.radius == s.radius && back.name == s.name && back.a == s.a && back.b == s.b,
          "what it writes reads back to the same section");
    // R22.c: a Tolerant colour is DirectionalLightJson's Vector -- an array of three numbers or more, its first three
    // all numbers, or nothing -- and never throws, inside the loader's scope too.
    static const schema::Table<Section> vector{ { schema::Field("tint", &Section::tint).Tolerant() } };
    Section longer;
    vector.Read(Json::parse(R"({"tint": [0.5, 0.25, 0.125, 9]})"), longer);
    Section mixed;
    bool vectorThrew = false;
    {
        jsonfield::StrictScope loader;
        try { vector.Read(Json::parse(R"({"tint": [0.5, "a", 0.125]})"), mixed); }
        catch (const Json::exception&) { vectorThrew = true; }
    }
    Section shorter;
    vector.Read(Json::parse(R"({"tint": [0.5, 0.25]})"), shorter);
    Check(longer.tint.x == 0.5f && longer.tint.y == 0.25f && longer.tint.z == 0.125f && !vectorThrew &&
              mixed.tint.x == 1.0f && mixed.tint.z == 1.0f && shorter.tint.x == 1.0f,
          "a Tolerant colour reads three numbers or more; one with another type in it, or too short, is left -- no throw");
}

// Architecture plan R9.2: the seven environment sections write what their hand code wrote. The editor keeps a section's
// JSON as the file has it and writes it back unchanged, so the load / save cycle of R9.0 never reaches a section's
// ToJson; this does. For each section: the defaults written, and a section with every key moved off its default
// (numbers + 0.37 or + 1, booleans flipped, arrays element by element) read and written back -- a key dropped from a
// table, read into the wrong member or written under another name changes a string. The strings were taken from the
// hand code before R9.2 (TC_SECTION_GOLDEN=print prints them).
struct SectionGoldenRow
{
    const char* name;
    const char* text;
};
// From TC_SECTION_GOLDEN=print on the hand code, 2026-11-26, before R9.2 (HEAD e152dc1b + R4).
const SectionGoldenRow kSectionGolden[] = {
    { "gtao",
        R"G({"denoise":true,"enabled":false,"fadeEnd":120.0,"fadeStart":60.0,"filterPlaneTolerance":0.05000000074505806,"filterRadius":2,"hzbMipBias":0,"intensity":1.0,"numAngles":2,"numSteps":6,"skyIntensity":1.0,"skyMipBias":2,"skyRadius":25.0,"strength":1.0,"temporal":true,"temporalBlendWeight":0.10000000149011612,"temporalClampRange":0.3499999940395355,"thickness":0.6000000238418579,"upsampleTolerance":0.019999999552965164,"useGBufferNormal":false,"useHzb":true,"worldRadius":0.75} | {"denoise":false,"enabled":true,"fadeEnd":120.37000274658203,"fadeStart":60.369998931884766,"filterPlaneTolerance":0.41999998688697815,"filterRadius":3,"hzbMipBias":1,"intensity":1.3700000047683716,"numAngles":3,"numSteps":7,"skyIntensity":1.3700000047683716,"skyMipBias":3,"skyRadius":25.3700008392334,"strength":1.3700000047683716,"temporal":false,"temporalBlendWeight":0.4699999988079071,"temporalClampRange":0.7199999690055847,"thickness":0.9700000286102295,"upsampleTolerance":0.38999998569488525,"useGBufferNormal":true,"useHzb":false,"worldRadius":1.1200000047683716})G" },
    { "heightFog",
        R"G({"albedo":1.0,"conservativeDepth":true,"density":0.004000000189989805,"enabled":false,"extinctionScale":1.0,"fullyDirectionalDistance":0.0,"heightFalloff":0.019999999552965164,"historyWeight":0.8999999761581421,"inscatteringLuminance":[0.0,0.0,0.0],"jitter":true,"localDistanceBias":1.0,"localLightScatter":1.0,"localLights":true,"localSoftFading":1.0,"maxOpacity":0.8999999761581421,"nonDirectionalDistance":0.0,"phaseG":0.20000000298023224,"referenceHeight":0.0,"samplesPerCell":2,"skyAmbientContribution":[1.0,1.0,1.0],"skyBlur":0.5,"skyScatter":1.0,"startDistance":25.0,"sunScatter":1.0,"sunScatterColor":[1.0,1.0,1.0],"sunScatterExponent":4.0,"sunScatterStartDistance":100.0,"sunScatterStrength":0.3499999940395355,"temporal":true,"volumetric":false,"volumetricDistance":300.0,"volumetricNearFadeInDistance":0.0,"volumetricStartDistance":0.0} | {"albedo":1.3700000047683716,"conservativeDepth":false,"density":0.37400001287460327,"enabled":true,"extinctionScale":1.3700000047683716,"fullyDirectionalDistance":0.3700000047683716,"heightFalloff":0.38999998569488525,"historyWeight":1.2699999809265137,"inscatteringLuminance":[0.3700000047683716,0.3700000047683716,0.3700000047683716],"jitter":false,"localDistanceBias":1.3700000047683716,"localLightScatter":1.3700000047683716,"localLights":false,"localSoftFading":1.3700000047683716,"maxOpacity":1.2699999809265137,"nonDirectionalDistance":0.3700000047683716,"phaseG":0.5699999928474426,"referenceHeight":0.3700000047683716,"samplesPerCell":3,"skyAmbientContribution":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"skyBlur":0.8700000047683716,"skyScatter":1.3700000047683716,"startDistance":25.3700008392334,"sunScatter":1.3700000047683716,"sunScatterColor":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"sunScatterExponent":4.369999885559082,"sunScatterStartDistance":100.37000274658203,"sunScatterStrength":0.7199999690055847,"temporal":false,"volumetric":true,"volumetricDistance":300.3699951171875,"volumetricNearFad)G"
        R"G(eInDistance":0.3700000047683716,"volumetricStartDistance":0.3700000047683716})G" },
    { "skyAtmosphere",
        R"G({"aerialPerspective":false,"aerialStartDepthMetres":100.0,"aerialViewDistanceScale":1.0,"enabled":false,"environmentLighting":false,"groundAlbedo":0.4019777774810791,"heightFogContribution":1.0,"luminanceScale":2.130000114440918,"mieAnisotropy":0.800000011920929,"mieScale":1.0,"mieTint":[1.0,1.0,1.0],"multiScatteringFactor":1.0,"ozoneScale":1.0,"ozoneTint":[1.0,1.0,1.0],"rayleighScale":1.0,"rayleighTint":[1.0,1.0,1.0],"skyLuminanceFactor":1.0} | {"aerialPerspective":true,"aerialStartDepthMetres":100.37000274658203,"aerialViewDistanceScale":1.3700000047683716,"enabled":true,"environmentLighting":true,"groundAlbedo":0.7719777822494507,"heightFogContribution":1.3700000047683716,"luminanceScale":2.5,"mieAnisotropy":0.9990000128746033,"mieScale":1.3700000047683716,"mieTint":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"multiScatteringFactor":1.3700000047683716,"ozoneScale":1.3700000047683716,"ozoneTint":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"rayleighScale":1.3700000047683716,"rayleighTint":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"skyLuminanceFactor":1.3700000047683716})G" },
    { "volumetricCloud",
        R"G({"albedo":0.949999988079071,"cloudType":0.0,"coverage":0.5,"diffuseLight":0.25,"distanceToSampleCountMaxKm":3.0,"enabled":false,"erosionPower":3.0,"erosionStrength":1.2000000476837158,"erosionTileKm":1.2000000476837158,"extinctionScale":10.0,"floorVariationClear":0.07999999821186066,"floorVariationCloudy":0.6399999856948853,"formationChangeSpeed":1.0,"formationRoughness":0.8500000238418579,"highFrequencyDistanceKm":1.5,"highFrequencyStrength":0.23999999463558197,"historyWeight":0.8999999761581421,"layerBottomKm":0.6000000238418579,"layerHeightKm":0.699999988079071,"macroTileKm":60.0,"macroVariation":0.0,"msContribution":0.8500000238418579,"msEccentricity":0.4000000059604645,"msOcclusion":0.5,"msOctaves":2,"oceanBodyShadow":0.3499999940395355,"overcastEvenness":0.699999988079071,"overcastFrom":0.8500000238418579,"phaseBlend":0.6499999761581421,"phaseG":0.8500000238418579,"phaseG2":0.4000000059604645,"profileBaseErosion":0.20000000298023224,"profileBaseSoftness":0.28999999165534973,"profileBodyDensity":0.6499999761581421,"profileDome":0.6000000238418579,"profileErosionRise":0.5299999713897705,"profileHeavyErosionCut":0.3499999940395355,"profileHeavyThinning":0.6600000262260437,"profileHeight":1.0,"profileSmallDensity":0.09000000357627869,"profileTopSoftness":0.27000001072883606,"reflectionHorizonFadeDeg":5.0,"seed":0,"shadowDepthBiasKm":0.0,"shadowExtentKm":20.0,"shadowHorizonFadeDeg":6.0,"shadowMap":true,"shadowMapSampleCount":16,"shadowSampleCount":4,"shadowSnapKm":2.0,"shadowStrength":1.0,"shadowTracingDistanceKm":0.15600000321865082,"skyLightBottomOcclusion":0.0,"skyLightIntensity":1.0,"stopTracingTransmittance":0.004999999888241291,"temporal":true,"tracingMaxDistanceKm":50.0,"tracingStartMaxDistanceKm":350.0,"viewSampleCountMax":128,"viewSampleCountMin":2,"weatherTileKm":12.0,"windKmH":20.0} | {"albedo":1.0,"cloudType":0.3700000047683716,"coverage":0.8700000047683716,"diffuseLight":0.6200000047683716,"distanceToSampleCountMaxKm":3.369999885559082,"enabled":true,")G"
        R"G(erosionPower":3.369999885559082,"erosionStrength":1.5700000524520874,"erosionTileKm":1.5700000524520874,"extinctionScale":10.369999885559082,"floorVariationClear":0.44999998807907104,"floorVariationCloudy":1.0099999904632568,"formationChangeSpeed":1.3700000047683716,"formationRoughness":0.8999999761581421,"highFrequencyDistanceKm":1.8700000047683716,"highFrequencyStrength":0.6100000143051147,"historyWeight":0.9900000095367432,"layerBottomKm":0.9700000286102295,"layerHeightKm":1.0699999332427979,"macroTileKm":60.369998931884766,"macroVariation":0.3700000047683716,"msContribution":1.0,"msEccentricity":0.7699999809265137,"msOcclusion":0.8700000047683716,"msOctaves":2,"oceanBodyShadow":0.7199999690055847,"overcastEvenness":1.0,"overcastFrom":0.9900000095367432,"phaseBlend":1.0,"phaseG":0.9900000095367432,"phaseG2":0.7699999809265137,"profileBaseErosion":0.5699999928474426,"profileBaseSoftness":0.6599999666213989,"profileBodyDensity":1.0,"profileDome":0.9700000286102295,"profileErosionRise":0.8999999761581421,"profileHeavyErosionCut":0.7199999690055847,"profileHeavyThinning":1.0,"profileHeight":1.3700000047683716,"profileSmallDensity":0.46000000834465027,"profileTopSoftness":0.6399999856948853,"reflectionHorizonFadeDeg":5.369999885559082,"seed":1,"shadowDepthBiasKm":0.3700000047683716,"shadowExtentKm":20.3700008392334,"shadowHorizonFadeDeg":6.369999885559082,"shadowMap":false,"shadowMapSampleCount":17,"shadowSampleCount":5,"shadowSnapKm":2.369999885559082,"shadowStrength":1.0,"shadowTracingDistanceKm":0.5260000228881836,"skyLightBottomOcclusion":0.3700000047683716,"skyLightIntensity":1.3700000047683716,"stopTracingTransmittance":0.375,"temporal":false,"tracingMaxDistanceKm":50.369998931884766,"tracingStartMaxDistanceKm":350.3699951171875,"viewSampleCountMax":129,"viewSampleCountMin":3,"weatherTileKm":12.369999885559082,"windKmH":20.3700008392334})G" },
    { "bloom",
        R"G({"convAnamorphicChroma":0.5,"convAnamorphicIntensity":0.0,"convAnamorphicLength":0.2800000011920929,"convAnamorphicThreshold":1.5,"convAnamorphicTint":[1.0,1.0,1.0],"convAnamorphicWidth":3.0,"convBeforeUpscale":true,"convBlades":6,"convGhostBokeh":3.0,"convGhostIntensity":1.0,"convGhostThreshold":8.0,"convGhosts":0,"convKernel":"textures/BloomKernelStar.dds","convKernelTint":[1.0,1.0,1.0],"convPercent":50.0,"convPreFilterMax":15000.0,"convPreFilterMin":7.0,"convPreFilterMult":15.0,"convSize":1.0,"convSunGhostScale":1.0,"convSunKernelScale":1.0,"convSunSplitRadiusDeg":8.0,"convTemporalWeight":0.10000000149011612,"enabled":false,"fireflyClamp":false,"intensity":0.675000011920929,"method":0,"radius":1.0,"softKnee":0.5,"sunGlareIntensity":0.006500000134110451,"sunGlareLowSunDeg":12.0,"sunGlareLowSunFloor":0.20000000298023224,"sunGlareRadiusDeg":2.0,"sunGlareSmoothingSec":0.10000000149011612,"sunGlareVeil":0.15000000596046448,"sunGlareVeilRadiusDeg":12.0,"sunRaysBundleStrength":0.5,"sunRaysBundleWidthDeg":5.0,"sunRaysBundles":12,"sunRaysCount":100,"sunRaysHalo":0.07999999821186066,"sunRaysHaloRadiusDeg":3.5,"sunRaysIntensity":0.010400000028312206,"sunRaysLengthDeg":2.5,"sunRaysRotationDeg":0.0,"sunRaysSpikeCount":6,"sunRaysSpikeLengthDeg":10.0,"sunRaysSpikeWidthDeg":0.10000000149011612,"sunRaysSpikes":0.0,"sunRaysTexture":"","sunRaysTextureSizeDeg":15.0,"sunRaysVisibleExponent":0.5,"sunRaysWidthDeg":0.15000000596046448,"threshold":-1.0} | {"convAnamorphicChroma":0.8700000047683716,"convAnamorphicIntensity":0.3700000047683716,"convAnamorphicLength":0.6499999761581421,"convAnamorphicThreshold":1.8700000047683716,"convAnamorphicTint":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"convAnamorphicWidth":3.369999885559082,"convBeforeUpscale":false,"convBlades":7,"convGhostBokeh":3.369999885559082,"convGhostIntensity":1.3700000047683716,"convGhostThreshold":8.369999885559082,"convGhosts":1,"convKernel":"textures/BloomKernelStar.dds","convKernelTint":[1.3700000047683)G"
        R"G(716,1.3700000047683716,1.3700000047683716],"convPercent":50.369998931884766,"convPreFilterMax":15000.3701171875,"convPreFilterMin":7.369999885559082,"convPreFilterMult":15.369999885559082,"convSize":1.3700000047683716,"convSunGhostScale":1.3700000047683716,"convSunKernelScale":1.3700000047683716,"convSunSplitRadiusDeg":8.369999885559082,"convTemporalWeight":0.4699999988079071,"enabled":true,"fireflyClamp":true,"intensity":1.0449999570846558,"method":1,"radius":1.3700000047683716,"softKnee":0.8700000047683716,"sunGlareIntensity":0.3765000104904175,"sunGlareLowSunDeg":12.369999885559082,"sunGlareLowSunFloor":0.5699999928474426,"sunGlareRadiusDeg":2.369999885559082,"sunGlareSmoothingSec":0.4699999988079071,"sunGlareVeil":0.5199999809265137,"sunGlareVeilRadiusDeg":12.369999885559082,"sunRaysBundleStrength":0.8700000047683716,"sunRaysBundleWidthDeg":5.369999885559082,"sunRaysBundles":13,"sunRaysCount":101,"sunRaysHalo":0.44999998807907104,"sunRaysHaloRadiusDeg":3.869999885559082,"sunRaysIntensity":0.38040000200271606,"sunRaysLengthDeg":2.869999885559082,"sunRaysRotationDeg":0.3700000047683716,"sunRaysSpikeCount":7,"sunRaysSpikeLengthDeg":10.369999885559082,"sunRaysSpikeWidthDeg":0.4699999988079071,"sunRaysSpikes":0.3700000047683716,"sunRaysTexture":"","sunRaysTextureSizeDeg":15.369999885559082,"sunRaysVisibleExponent":0.8700000047683716,"sunRaysWidthDeg":0.5199999809265137,"threshold":-0.6299999952316284})G" },
    { "cameraExposure",
        R"G({"adaptationStartDistance":1.5,"apertureFStop":16.0,"autoExposure":true,"blackBucketInfluence":1.0,"compensationEv":-0.15000000596046448,"enabled":false,"exposureCurve":[],"highPercentile":0.800000011920929,"isoSensitivity":100.0,"localBlurredBlend":0.6000000238418579,"localBlurredKernelPercent":50.0,"localDetailStrength":1.0,"localHighlightContrast":1.0,"localHighlightThreshold":0.0,"localShadowContrast":1.0,"localShadowThreshold":0.0,"lowPercentile":0.15000000596046448,"manualCompensationEv":0.0,"maxEv100":16.0,"meterMaskInnerRadius":0.3499999940395355,"meterMaskOuterRadius":1.0,"meterMaskSkyBias":0.6000000238418579,"meterMaskStrength":0.699999988079071,"minEv100":-6.0,"nightDesaturation":0.20000000298023224,"nightTint":[0.8199999928474426,1.0199999809265137,1.3799999952316284],"nightVision":1.0,"shutterSpeedSec":0.00800000037997961,"speedDown":1.0,"speedUp":3.0} | {"adaptationStartDistance":1.8700000047683716,"apertureFStop":16.3700008392334,"autoExposure":false,"blackBucketInfluence":1.0,"compensationEv":0.2199999988079071,"enabled":true,"exposureCurve":[],"highPercentile":1.0,"isoSensitivity":100.37000274658203,"localBlurredBlend":0.9700000286102295,"localBlurredKernelPercent":50.369998931884766,"localDetailStrength":1.3700000047683716,"localHighlightContrast":1.3700000047683716,"localHighlightThreshold":0.3700000047683716,"localShadowContrast":1.3700000047683716,"localShadowThreshold":0.3700000047683716,"lowPercentile":0.5199999809265137,"manualCompensationEv":0.3700000047683716,"maxEv100":16.3700008392334,"meterMaskInnerRadius":0.7199999690055847,"meterMaskOuterRadius":1.3700000047683716,"meterMaskSkyBias":0.9700000286102295,"meterMaskStrength":1.0,"minEv100":-5.630000114440918,"nightDesaturation":0.5699999928474426,"nightTint":[1.1899999380111694,1.3899999856948853,1.75],"nightVision":1.0,"shutterSpeedSec":0.3779999911785126,"speedDown":1.3700000047683716,"speedUp":3.369999885559082})G" },
    { "colorPipeline",
        R"G({"agxPower":1.0,"agxSaturation":1.0,"agxSlope":1.0,"blueCorrection":0.6000000238418579,"expandGamut":1.0,"filmBlackClip":0.0,"filmShoulder":0.25999999046325684,"filmSlope":0.8799999952316284,"filmToe":0.550000011920929,"filmWhiteClip":0.03999999910593033,"gradeContrast":1.149999976158142,"gradeGain":1.0,"gradeGamma":1.100000023841858,"gradeOffset":0.0,"gradeSaturation":1.2999999523162842,"toneCurve":"filmic","ueGamut":true,"vignetteIntensity":0.4000000059604645} | {"agxPower":1.3700000047683716,"agxSaturation":1.3700000047683716,"agxSlope":1.3700000047683716,"blueCorrection":0.9700000286102295,"expandGamut":1.3700000047683716,"filmBlackClip":0.3700000047683716,"filmShoulder":0.6299999952316284,"filmSlope":1.25,"filmToe":0.9200000166893005,"filmWhiteClip":0.4099999964237213,"gradeContrast":1.5199999809265137,"gradeGain":1.3700000047683716,"gradeGamma":1.4700000286102295,"gradeOffset":0.3700000047683716,"gradeSaturation":1.6699999570846558,"toneCurve":"filmic","ueGamut":false,"vignetteIntensity":0.7699999809265137})G" },
    { "timeOfDay",
        R"G({"animate":false,"date":[2026,6,21],"dawn":6.0,"dayLengthMin":30.0,"daySkyBrightness":1.0,"dusk":18.0,"extendTwilight":0.0,"fog":{"dayDensity":1.0,"dayFullDeg":25.0,"duskDeg":5.0,"duskDensity":1.0,"nightDensity":1.0,"nightFullDeg":-8.0,"udsColor":false},"heightOffset":0.0,"lamps":{"dayBrightness":1.0,"randomDelaySec":1.0,"sunElevationDeg":0.0,"turnOnExponent":0.6000000238418579,"turnOnFlicker":0.20000000298023224,"turnOnSec":1.5},"latitude":-16.5,"lightUpdateThresholdDeg":0.05000000074505806,"longitude":-151.75,"moon":{"discAdaptation":1.0,"discColor":[1.0,1.0,1.0],"earthshine":1.0,"enabled":true,"glintPhaseFalloff":0.5,"glow":0.019999999552965164,"glowRadiusDeg":11.600000381469727,"illuminanceLux":0.3199999928474426,"lightColor":[0.44600000977516174,0.5569999814033508,0.8650000095367432],"lightShaftBloomMaxBrightness":0.029999999329447746,"lightShaftBloomScale":1.0,"lightShaftBloomThreshold":0.00800000037997961,"lightShaftBloomTint":[1.0,1.0,1.0],"lightSourceAngle":0.5199999809265137,"lightSourceSoftAngle":0.0,"newMoonBrightness":0.0,"orbitOffsetDeg":0.0,"pathTiltDeg":35.0,"pathYawDeg":180.0,"phase":0.5,"phaseAuto":true,"udsMoon":false},"nightBrightness":1.0,"nightCameraEv100":0.0,"nightCameraFollow":0.20000000298023224,"nightCameraIndoorLift":5.0,"nightCameraOpenFrom":0.15000000596046448,"nightCameraOpenFull":0.3499999940395355,"nightExposureEv":0.0,"nightLengthMin":15.0,"nightSky":{"airglowColor":[0.949999988079071,1.0,0.8999999761581421],"airglowZenith":0.00011999999696854502,"enabled":true,"milkyWay":1.0,"siderealAtMidnight":18.0,"stars":1.0,"twinkle":0.30000001192092896},"northYawDeg":0.0,"pathTiltDeg":30.0,"pathYawDeg":180.0,"realPositions":false,"sun":{"ambient":0.05000000074505806,"color":[1.0,1.0,1.0],"enabled":true,"groundAlbedo":[0.25,0.25,0.25],"lightShaftBloomMaxBrightness":0.3499999940395355,"lightShaftBloomScale":0.30000001192092896,"lightShaftBloomThreshold":0.75,"lightShaftBloomTint":[1.0,1.0,1.0],"lightShaftLength":1.0,"lightShaftOcclusionDepthRan)G"
        R"G(ge":1000.0,"lightShaftSmoothing":0.15000000596046448,"lightShaftsEnabled":true,"lightSourceAngle":0.5357000231742859,"lightSourceSoftAngle":0.0,"skyFillIntensity":1.0,"sunIlluminanceLux":120000.0,"sunTemperatureK":6500.0,"useSunTemperature":false},"time":12.0,"timeScale":60.0,"twilight":{"lightHandOverDeg":3.0,"mieNightScale":1.0,"ozoneBlendDeg":1.9500000476837158,"ozoneNightTint":[6.1539998054504395,1.805999994277954,1.4279999732971191],"ozoneSunriseTint":[4.614999771118164,1.5570000410079956,4.031000137329102],"rayleighDayFullDeg":3.680000066757202,"rayleighDayStartDeg":-2.069999933242798,"rayleighNightTint":[1.4259999990463257,0.8479999899864197,0.609000027179718],"sunSkyFullDeg":-6.489999771118164,"sunSkyStartDeg":-9.029999732971191,"udsSkyMaterial":false},"utcOffset":-10.0} | {"animate":true,"date":[2027,7,22],"dawn":6.369999885559082,"dayLengthMin":30.3700008392334,"daySkyBrightness":1.3700000047683716,"dusk":18.3700008392334,"extendTwilight":0.3700000047683716,"fog":{"dayDensity":1.3700000047683716,"dayFullDeg":25.3700008392334,"duskDeg":5.369999885559082,"duskDensity":1.3700000047683716,"nightDensity":1.3700000047683716,"nightFullDeg":-7.630000114440918,"udsColor":true},"heightOffset":0.3700000047683716,"lamps":{"dayBrightness":1.3700000047683716,"randomDelaySec":1.3700000047683716,"sunElevationDeg":0.3700000047683716,"turnOnExponent":0.9700000286102295,"turnOnFlicker":0.5699999928474426,"turnOnSec":1.8700000047683716},"latitude":-16.1299991607666,"lightUpdateThresholdDeg":0.41999998688697815,"longitude":-151.3800048828125,"moon":{"discAdaptation":1.0,"discColor":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"earthshine":1.3700000047683716,"enabled":false,"glintPhaseFalloff":0.8700000047683716,"glow":0.38999998569488525,"glowRadiusDeg":11.970000267028809,"illuminanceLux":0.6899999976158142,"lightColor":[0.8159999847412109,0.9269999861717224,1.2350000143051147],"lightShaftBloomMaxBrightness":0.4000000059604645,"lightShaftBloomScale":1.37000000476)G"
        R"G(83716,"lightShaftBloomThreshold":0.3779999911785126,"lightShaftBloomTint":[1.3700000047683716,1.3700000047683716,1.3700000047683716],"lightSourceAngle":0.8899999856948853,"lightSourceSoftAngle":0.3700000047683716,"newMoonBrightness":0.3700000047683716,"orbitOffsetDeg":0.3700000047683716,"pathTiltDeg":35.369998931884766,"pathYawDeg":180.3699951171875,"phase":0.8700000047683716,"phaseAuto":false,"udsMoon":true},"nightBrightness":1.3700000047683716,"nightCameraEv100":0.3700000047683716,"nightCameraFollow":0.5699999928474426,"nightCameraIndoorLift":5.369999885559082,"nightCameraOpenFrom":0.5199999809265137,"nightCameraOpenFull":0.7199999690055847,"nightExposureEv":0.3700000047683716,"nightLengthMin":15.369999885559082,"nightSky":{"airglowColor":[1.3199999332427979,1.3700000047683716,1.2699999809265137],"airglowZenith":0.37011998891830444,"enabled":false,"milkyWay":1.3700000047683716,"siderealAtMidnight":18.3700008392334,"stars":1.3700000047683716,"twinkle":0.6700000166893005},"northYawDeg":0.3700000047683716,"pathTiltDeg":30.3700008392334,"pathYawDeg":180.3699951171875,"realPositions":true,"sun":{"ambient":0.05000000074505806,"color":[1.0,1.0,1.0],"enabled":true,"groundAlbedo":[0.25,0.25,0.25],"lightShaftBloomMaxBrightness":0.3499999940395355,"lightShaftBloomScale":0.30000001192092896,"lightShaftBloomThreshold":0.75,"lightShaftBloomTint":[1.0,1.0,1.0],"lightShaftLength":1.0,"lightShaftOcclusionDepthRange":1000.0,"lightShaftSmoothing":0.15000000596046448,"lightShaftsEnabled":true,"lightSourceAngle":0.5357000231742859,"lightSourceSoftAngle":0.0,"skyFillIntensity":1.0,"sunIlluminanceLux":120000.0,"sunTemperatureK":6500.0,"useSunTemperature":false},"time":12.369999885559082,"timeScale":60.369998931884766,"twilight":{"lightHandOverDeg":3.369999885559082,"mieNightScale":1.3700000047683716,"ozoneBlendDeg":2.319999933242798,"ozoneNightTint":[6.5239996910095215,2.175999879837036,1.7979999780654907],"ozoneSunriseTint":[4.984999656677246,1.9270000457763672,4.401000022888184],"rayl)G"
        R"G(eighDayFullDeg":4.050000190734863,"rayleighDayStartDeg":-1.6999999284744263,"rayleighNightTint":[1.7960000038146973,1.2179999351501465,0.9790000319480896],"sunSkyFullDeg":-6.119999885559082,"sunSkyStartDeg":-8.65999984741211,"udsSkyMaterial":true},"utcOffset":-9.630000114440918})G" },
};

void MoveOffDefault(Json& v)
{
    if (v.is_boolean()) { v = !v.get<bool>(); }
    else if (v.is_number_float()) { v = v.get<double>() + 0.37; }
    else if (v.is_number_unsigned()) { v = v.get<std::uint64_t>() + 1u; }
    else if (v.is_number_integer()) { v = v.get<std::int64_t>() + 1; }
    else if (v.is_array() || v.is_object()) { for (Json& e : v) { MoveOffDefault(e); } }
}

template <class S, class Read, class Write>
std::string SectionGolden(Read read, Write write)
{
    S defaults{};
    const Json written = write(defaults);
    Json moved = written;
    MoveOffDefault(moved);
    S s{};
    read(moved, s);
    return written.dump() + " | " + write(s).dump();
}

void TestEnvironmentSectionsWriteAsBefore()
{
    std::vector<std::pair<const char*, std::string>> sections;
    sections.emplace_back("gtao", SectionGolden<GtaoSettings>(
        [](const Json& j, GtaoSettings& s) { GtaoSettingsJson::ApplyOverrides(j, s); },
        [](const GtaoSettings& s) { return GtaoSettingsJson::ToJson(s); }));
    sections.emplace_back("heightFog", SectionGolden<HeightFogSettings>(
        [](const Json& j, HeightFogSettings& s) { HeightFogSettingsJson::ApplyOverrides(j, s); },
        [](const HeightFogSettings& s) { return HeightFogSettingsJson::ToJson(s); }));
    sections.emplace_back("skyAtmosphere", SectionGolden<SkyAtmosphereSettings>(
        [](const Json& j, SkyAtmosphereSettings& s) { SkyAtmosphereSettingsJson::ApplyOverrides(j, s); },
        [](const SkyAtmosphereSettings& s) { return SkyAtmosphereSettingsJson::ToJson(s); }));
    sections.emplace_back("volumetricCloud", SectionGolden<VolumetricCloudSettings>(
        [](const Json& j, VolumetricCloudSettings& s) { VolumetricCloudSettingsJson::ApplyOverrides(j, s); },
        [](const VolumetricCloudSettings& s) { return VolumetricCloudSettingsJson::ToJson(s); }));
    sections.emplace_back("bloom", SectionGolden<BloomSettings>(
        [](const Json& j, BloomSettings& s) { BloomSettingsJson::ApplyOverrides(j, s); },
        [](const BloomSettings& s) { return BloomSettingsJson::ToJson(s); }));
    sections.emplace_back("cameraExposure", SectionGolden<render::CameraExposureSettings>(
        [](const Json& j, render::CameraExposureSettings& s) { render::PhotographicSettingsJson::ApplyOverrides(j, s); },
        [](const render::CameraExposureSettings& s) { return render::PhotographicSettingsJson::ToJson(s); }));
    sections.emplace_back("colorPipeline", SectionGolden<render::ColorPipelineSettings>(
        [](const Json& j, render::ColorPipelineSettings& s) { render::PhotographicSettingsJson::ApplyOverrides(j, s); },
        [](const render::ColorPipelineSettings& s) { return render::PhotographicSettingsJson::ToJson(s); }));
    sections.emplace_back("timeOfDay", SectionGolden<TimeOfDaySettings>(
        [](const Json& j, TimeOfDaySettings& s) {
            DirectionalLight sun = TimeOfDaySettingsJson::DefaultSun();
            TimeOfDaySettingsJson::ApplyOverrides(j, s, sun);
        },
        [](const TimeOfDaySettings& s) { return TimeOfDaySettingsJson::ToJson(s, TimeOfDaySettingsJson::DefaultSun()); }));
    const char* print = std::getenv("TC_SECTION_GOLDEN"); // NOLINT: a test's own switch
    if (print && std::string(print) == "print")
    {
        for (const auto& [name, text] : sections) { std::printf("SECTION %s\n%s\n", name, text.c_str()); }
        return;
    }
    for (const auto& [name, text] : sections)
    {
        const auto golden = std::find_if(std::begin(kSectionGolden), std::end(kSectionGolden),
                                         [&](const SectionGoldenRow& r) { return std::string(r.name) == name; });
        Check(golden != std::end(kSectionGolden) && text == golden->text,
              std::string("section ") + name + " writes as its hand code did (R9.2 golden): " + text);
    }
}

// Architecture plan R22.c: the sun's, the wind's and the local lights' keys are read through tables of keys, as R9.2's
// sections are -- and must read as their hand code did. Every road reads a set of sections (every key moved off its
// default, values past a clamp, the legacy intensity chains, keys of another type, arrays too short or too long) over
// a start (defaults, or a light / wind already off them) and prints what it then holds: DirectionalLightJson's
// ApplyOverrides (the level's old `directionalLight`) and the time of day's ApplySun; the wind's two -- the loader's over
// a calm WindState inside its StrictScope, the editor's over the wind as it stands; levelenv's spot and point lights,
// strict and not. The lines were taken from the hand code before R22.c (TC_KEYS_GOLDEN=print prints them).
namespace keysgolden
{
std::string F(float v)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.9g", v);
    return text;
}
std::string F3(const Math::float3& v) { return F(v.x) + "," + F(v.y) + "," + F(v.z); }
std::string B(bool v) { return v ? "1" : "0"; }

std::string Sun(const DirectionalLight& d)
{
    return "color=" + F3(d.GetColor()) + " ambient=" + F(d.GetAmbient()) + " lux=" + F(d.GetSunIlluminanceLux()) +
           " exposure=" + F(d.GetExposure()) + " skyFill=" + F(d.GetSkyFillIntensity()) + " ground=" +
           F3(d.GetGroundAlbedo()) + " useT=" + B(d.GetUseSunTemperature()) + " T=" + F(d.GetSunTemperatureK()) +
           " shafts=" + B(d.GetLightShaftsEnabled()) + " scale=" + F(d.GetLightShaftBloomScale()) + " threshold=" +
           F(d.GetLightShaftBloomThreshold()) + " max=" + F(d.GetLightShaftBloomMaxBrightness()) + " tint=" +
           F3(d.GetLightShaftBloomTint()) + " depth=" + F(d.GetLightShaftOcclusionDepthRange()) + " smoothing=" +
           F(d.GetLightShaftSmoothingSec()) + " length=" + F(d.GetLightShaftLength()) + " angle=" +
           F(d.GetLightSourceAngleDegrees()) + " soft=" + F(d.GetLightSourceSoftAngleDegrees());
}

std::string Wind(const vfx::WindState& w)
{
    return "active=" + B(w.active) + " dir=" + F(w.directionDeg) + " strength=" + F(w.strength) + " sway=" +
           F(w.swayFrequency) + " foliage=" + F(w.foliageSwayMeters) + " gust=" + F(w.gustAmplitude) + "," +
           F(w.gustFrequencyHz) + "," + F(w.gustSeed);
}

std::string Spot(const SpotLightDesc& d)
{
    return "pos=" + F3(d.position) + " range=" + F(d.range) + " dir=" + F3(d.direction) + " inner=" + F(d.innerAngle) +
           " color=" + F3(d.color) + " outer=" + F(d.outerAngle) + " flux=" + F(d.luminousFluxLm) + " normalBias=" +
           F(d.shadowNormalBias) + " volumetric=" + F(d.volumetricIntensity) + " depthBias=" + F(d.shadowDepthBias) +
           " near=" + F(d.nearPlane) + " shadows=" + B(d.shadowsEnabled) + " onAt=" +
           std::to_string(static_cast<int>(d.onAt)) + " day=" + F(d.dayBrightness) + " bias=" + F(d.shadowBias) +
           " slope=" + F(d.shadowSlopeBias) + " sharpen=" + F(d.shadowSharpen) + " source=" + F(d.sourceRadius);
}

std::string Point(const PointLightDesc& d)
{
    return "pos=" + F3(d.position) + " radius=" + F(d.radius) + " color=" + F3(d.color) + " flux=" +
           F(d.luminousFluxLm) + " volumetric=" + F(d.volumetricIntensity) + " shadows=" + B(d.shadowsEnabled) +
           " flicker=" + F(d.flicker.amplitude) + "," + F(d.flicker.frequencyHz) + "," + std::to_string(d.flicker.seed) +
           " onAt=" + std::to_string(static_cast<int>(d.onAt)) + " day=" + F(d.dayBrightness) + " bias=" +
           F(d.shadowBias) + " slope=" + F(d.shadowSlopeBias) + " sharpen=" + F(d.shadowSharpen) + " source=" +
           F(d.sourceRadius);
}

// A read, strict (the loader's StrictScope) or not; a throw of nlohmann's is what it printed.
template <class Read>
std::string Run(bool strict, Read read)
{
    try
    {
        std::optional<jsonfield::StrictScope> scope;
        if (strict) { scope.emplace(); }
        return read();
    }
    catch (const nlohmann::json::exception& e)
    {
        return "throws " + std::to_string(e.id);
    }
}

std::vector<std::string> Lines()
{
    std::vector<std::string> out;
    const char* sunCases[] = {
        R"({})",
        R"({"enabled":true,"color":[0.9,0.8,0.7],"ambient":0.12,"sunIlluminanceLux":98765,"skyFillIntensity":1.37,)"
        R"("groundAlbedo":[0.3,0.2,0.1],"useSunTemperature":true,"sunTemperatureK":4321,"lightShaftsEnabled":false,)"
        R"("lightShaftBloomScale":0.67,"lightShaftBloomThreshold":1.37,"lightShaftBloomMaxBrightness":2.37,)"
        R"("lightShaftBloomTint":[0.5,0.6,0.7],"lightShaftOcclusionDepthRange":1234,"lightShaftSmoothing":0.37,)"
        R"("lightShaftLength":1.37,"lightSourceAngle":0.9,"lightSourceSoftAngle":3.7})",
        R"({"enabled":false,"color":[0.5,0.5,0.5],"ambient":0.3,"sunIlluminanceLux":50000})",
        R"({"lightSourceSoftAngle":30})",
        R"({"lightSourceSoftAngle":-2})",
        R"({"sunIntensity":2.5})",
        R"({"exposure":1.7})",
        R"({"sunIlluminanceLux":50000,"sunIntensity":3})",
        R"({"sunIntensity":2,"exposure":4})",
        R"({"ambient":"x","enabled":1,"color":[1,"a",0.5],"groundAlbedo":[0.1,0.2,0.3,0.4],"lightShaftBloomTint":[0.2,)"
        R"(0.3],"sunIlluminanceLux":"big","lightSourceSoftAngle":true,"useSunTemperature":1,"sunTemperatureK":null,)"
        R"("lightShaftsEnabled":"yes","skyFillIntensity":[1]})",
        R"(5)",
    };
    DirectionalLight shifted = TimeOfDaySettingsJson::DefaultSun();
    shifted.SetGroundAlbedo(Math::float3(0.11f, 0.22f, 0.33f));
    shifted.SetLightShaftsEnabled(false);
    shifted.SetLightShaftBloomScale(0.5f);
    shifted.SetLightShaftBloomThreshold(2.0f);
    shifted.SetLightShaftBloomMaxBrightness(3.0f);
    shifted.SetLightShaftBloomTint(Math::float3(0.9f, 0.8f, 0.7f));
    shifted.SetLightShaftOcclusionDepthRange(500.0f);
    shifted.SetLightShaftSmoothingSec(0.3f);
    shifted.SetLightShaftLength(1.5f);
    shifted.SetLightSourceAngleDegrees(0.77f);
    shifted.SetLightSourceSoftAngleDegrees(25.0f);
    const std::pair<const char*, DirectionalLight> sunStarts[] = {
        { "blank", DirectionalLight{} }, { "default", TimeOfDaySettingsJson::DefaultSun() }, { "shifted", shifted } };
    for (std::size_t c = 0; c < std::size(sunCases); ++c)
    {
        const Json j = Json::parse(sunCases[c]);
        for (const auto& [name, start] : sunStarts)
        {
            out.push_back("sun " + std::string(name) + " " + std::to_string(c) + ": " + Run(false, [&] {
                DirectionalLight d = start;
                DirectionalLightJson::ApplyOverrides(j, d);
                return Sun(d);
            }));
        }
        out.push_back("sun strict " + std::to_string(c) + ": " + Run(true, [&] {
            DirectionalLight d = shifted;
            DirectionalLightJson::ApplyOverrides(j, d);
            return Sun(d);
        }));
        out.push_back("todSun " + std::to_string(c) + ": " + Run(false, [&] {
            DirectionalLight d = TimeOfDaySettingsJson::DefaultSun();
            TimeOfDaySettingsJson::ApplySun(j, d);
            return Sun(d);
        }));
    }

    const char* windCases[] = {
        R"({})",
        R"({"directionDeg":40,"strength":0.37,"swayFrequency":1.37,"foliageSwayMeters":0.62,)"
        R"("gust":{"amplitude":0.87,"frequencyHz":0.52,"seed":4.37}})",
        R"({"strength":1.7,"swayFrequency":-1,"foliageSwayMeters":-0.5,"gust":{"amplitude":-2,"frequencyHz":-1,)"
        R"("seed":-7}})",
        R"({"strength":-0.5})",
        R"({"gust":5,"directionDeg":-400})",
        R"({"gust":{}})",
        R"({"strength":"x","directionDeg":12})",
        R"({"swayFrequency":true})",
    };
    vfx::WindState standing;
    standing.active = true;
    standing.directionDeg = 10.0f;
    standing.strength = 0.2f;
    standing.swayFrequency = 1.1f;
    standing.foliageSwayMeters = 0.4f;
    standing.gustAmplitude = 0.7f;
    standing.gustFrequencyHz = 0.3f;
    standing.gustSeed = 5.0f;
    for (std::size_t c = 0; c < std::size(windCases); ++c)
    {
        const Json j = Json::parse(windCases[c]);
        out.push_back("windLoader " + std::to_string(c) + ": " + Run(true, [&] {
            vfx::WindState w{};
            WindJson::ApplyOverrides(j, w);
            return Wind(w);
        }));
        out.push_back("windEditor " + std::to_string(c) + ": " + Run(false, [&] {
            vfx::WindState w = standing;
            WindJson::ApplyOverrides(j, w);
            return Wind(w);
        }));
    }

    const char* spotCases[] = {
        R"({})",
        R"({"position":[1,2,3],"direction":[1,-2,0.5],"range":12,"innerAngleDeg":11,"outerAngleDeg":33,)"
        R"("color":[0.9,0.8,0.7],"luminousFluxLm":1234,"shadowNormalBias":0.02,"volumetricIntensity":0.7,)"
        R"("shadowDepthBias":0.003,"shadowsEnabled":true,"onAt":"night","dayBrightness":0.25,"shadowBias":0.6,)"
        R"("shadowSlopeBias":0.4,"shadowSharpen":0.3,"sourceRadius":0.05,"shadowNear":0.2})",
        R"({"intensity":3,"range":20})",
        R"({"intensity":3,"range":20,"luminousFluxLm":"x"})",
        R"({"dayBrightness":-3,"sourceRadius":-1,"onAt":"DAY"})",
        R"({"color":[1,"a",0.5,9],"position":[1,2],"direction":"x","shadowsEnabled":1,"onAt":5,"dayBrightness":"dim"})",
        R"({"range":"x","innerAngleDeg":"wide"})",
    };
    SpotLightDesc spotShifted;
    spotShifted.range = 30.0f;
    spotShifted.innerAngle = 0.7f;
    spotShifted.outerAngle = 0.9f;
    spotShifted.luminousFluxLm = 777.0f;
    spotShifted.dayBrightness = 0.5f;
    spotShifted.sourceRadius = 0.02f;
    spotShifted.nearPlane = 0.1f;
    spotShifted.onAt = LampSwitch::Night;
    for (std::size_t c = 0; c < std::size(spotCases); ++c)
    {
        const Json j = Json::parse(spotCases[c]);
        for (const bool strict : { false, true })
        {
            out.push_back(std::string("spot ") + (strict ? "strict " : "") + std::to_string(c) + ": " +
                          Run(strict, [&] {
                              SpotLightDesc d;
                              levelenv::ReadSpotLight(j, d);
                              return Spot(d);
                          }));
        }
        out.push_back("spot shifted " + std::to_string(c) + ": " + Run(false, [&] {
            SpotLightDesc d = spotShifted;
            levelenv::ReadSpotLight(j, d);
            return Spot(d);
        }));
    }

    const char* pointCases[] = {
        R"({})",
        R"({"position":[1,2,3],"radius":3.7,"color":[0.9,0.8,0.7],"luminousFluxLm":1234,"shadowsEnabled":true,)"
        R"("volumetricIntensity":0.7,"flicker":{"amplitude":0.2,"frequencyHz":5,"seed":9},"onAt":"day",)"
        R"("dayBrightness":0.25,"shadowBias":0.6,"shadowSlopeBias":0.4,"shadowSharpen":0.3,"sourceRadius":0.05})",
        R"({"intensity":2,"radius":4})",
        R"({"flicker":{"seed":-5,"amplitude":0.1}})",
        R"({"flicker":{"seed":2.5}})",
        R"({"flicker":5,"dayBrightness":-3,"sourceRadius":-1})",
        R"({"radius":"x","flicker":{"amplitude":"big"},"onAt":5})",
    };
    PointLightDesc pointShifted;
    pointShifted.radius = 6.0f;
    pointShifted.luminousFluxLm = 777.0f;
    pointShifted.flicker.amplitude = 0.3f;
    pointShifted.flicker.frequencyHz = 2.0f;
    pointShifted.flicker.seed = 11u;
    pointShifted.dayBrightness = 0.5f;
    for (std::size_t c = 0; c < std::size(pointCases); ++c)
    {
        const Json j = Json::parse(pointCases[c]);
        for (const bool strict : { false, true })
        {
            out.push_back(std::string("point ") + (strict ? "strict " : "") + std::to_string(c) + ": " +
                          Run(strict, [&] {
                              PointLightDesc d;
                              levelenv::ReadPointLight(j, d);
                              return Point(d);
                          }));
        }
        out.push_back("point shifted " + std::to_string(c) + ": " + Run(false, [&] {
            PointLightDesc d = pointShifted;
            levelenv::ReadPointLight(j, d);
            return Point(d);
        }));
    }
    return out;
}
} // namespace keysgolden

// From TC_KEYS_GOLDEN=print on the hand code, 2026-12-03, before R22.c (HEAD 663cdc33; the wind's two reads
// copied into this test for the print), one line changed by hand where marked.
const char* const kKeysGolden[] = {
    "sun blank 0: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 0: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 0: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 0: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 0: color=1,1,1 ambient=0.0500000007 lux=120000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 1: color=0.899999976,0.800000012,0.699999988 ambient=0.119999997 lux=98765 exposure=1 skyFill=1.37 ground=0.300000012,0.200000003,0.100000001 useT=1 T=4321 shafts=0 scale=0.670000017 threshold=1.37 max=2.36999989 tint=0.5,0.600000024,0.699999988 depth=1234 smoothing=0.370000005 length=1.37 angle=0.899999976 soft=3.70000005",
    "sun default 1: color=0.899999976,0.800000012,0.699999988 ambient=0.119999997 lux=98765 exposure=1 skyFill=1.37 ground=0.300000012,0.200000003,0.100000001 useT=1 T=4321 shafts=0 scale=0.670000017 threshold=1.37 max=2.36999989 tint=0.5,0.600000024,0.699999988 depth=1234 smoothing=0.370000005 length=1.37 angle=0.899999976 soft=3.70000005",
    "sun shifted 1: color=0.899999976,0.800000012,0.699999988 ambient=0.119999997 lux=98765 exposure=1 skyFill=1.37 ground=0.300000012,0.200000003,0.100000001 useT=1 T=4321 shafts=0 scale=0.670000017 threshold=1.37 max=2.36999989 tint=0.5,0.600000024,0.699999988 depth=1234 smoothing=0.370000005 length=1.37 angle=0.899999976 soft=3.70000005",
    "sun strict 1: color=0.899999976,0.800000012,0.699999988 ambient=0.119999997 lux=98765 exposure=1 skyFill=1.37 ground=0.300000012,0.200000003,0.100000001 useT=1 T=4321 shafts=0 scale=0.670000017 threshold=1.37 max=2.36999989 tint=0.5,0.600000024,0.699999988 depth=1234 smoothing=0.370000005 length=1.37 angle=0.899999976 soft=3.70000005",
    "todSun 1: color=0.899999976,0.800000012,0.699999988 ambient=0.119999997 lux=98765 exposure=1 skyFill=1.37 ground=0.300000012,0.200000003,0.100000001 useT=1 T=4321 shafts=0 scale=0.670000017 threshold=1.37 max=2.36999989 tint=0.5,0.600000024,0.699999988 depth=1234 smoothing=0.370000005 length=1.37 angle=0.899999976 soft=3.70000005",
    "sun blank 2: color=0,0,0 ambient=0 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 2: color=0,0,0 ambient=0 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 2: color=0,0,0 ambient=0 lux=50000 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 2: color=0,0,0 ambient=0 lux=50000 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 2: color=0,0,0 ambient=0 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 3: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=20",
    "sun default 3: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=20",
    "sun shifted 3: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 3: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 3: color=1,1,1 ambient=0.0500000007 lux=120000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=20",
    "sun blank 4: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 4: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 4: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=0",
    "sun strict 4: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=0",
    "todSun 4: color=1,1,1 ambient=0.0500000007 lux=120000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 5: color=1,1,1 ambient=0.0500000007 lux=2.5 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 5: color=1,1,1 ambient=0.0500000007 lux=2.5 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 5: color=1,1,1 ambient=0.0500000007 lux=2.5 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 5: color=1,1,1 ambient=0.0500000007 lux=2.5 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 5: color=1,1,1 ambient=0.0500000007 lux=2.5 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 6: color=1,1,1 ambient=0.0500000007 lux=1.70000005 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 6: color=1,1,1 ambient=0.0500000007 lux=1.70000005 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 6: color=1,1,1 ambient=0.0500000007 lux=1.70000005 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 6: color=1,1,1 ambient=0.0500000007 lux=1.70000005 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 6: color=1,1,1 ambient=0.0500000007 lux=1.70000005 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 7: color=1,1,1 ambient=0.0500000007 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 7: color=1,1,1 ambient=0.0500000007 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 7: color=1,1,1 ambient=0.0500000007 lux=50000 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 7: color=1,1,1 ambient=0.0500000007 lux=50000 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 7: color=1,1,1 ambient=0.0500000007 lux=50000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 8: color=1,1,1 ambient=0.0500000007 lux=2 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 8: color=1,1,1 ambient=0.0500000007 lux=2 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 8: color=1,1,1 ambient=0.0500000007 lux=2 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 8: color=1,1,1 ambient=0.0500000007 lux=2 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 8: color=1,1,1 ambient=0.0500000007 lux=2 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 9: color=1,1,1 ambient=0.0500000007 lux=100000 exposure=1 skyFill=1 ground=0.100000001,0.200000003,0.300000012 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 9: color=1,1,1 ambient=0.0500000007 lux=100000 exposure=1 skyFill=1 ground=0.100000001,0.200000003,0.300000012 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 9: color=1,1,1 ambient=0.0500000007 lux=100000 exposure=1 skyFill=1 ground=0.100000001,0.200000003,0.300000012 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 9: color=1,1,1 ambient=0.0500000007 lux=100000 exposure=1 skyFill=1 ground=0.100000001,0.200000003,0.300000012 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 9: color=1,1,1 ambient=0.0500000007 lux=100000 exposure=1 skyFill=1 ground=0.100000001,0.200000003,0.300000012 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun blank 10: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun default 10: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "sun shifted 10: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "sun strict 10: color=1,1,1 ambient=0.0500000007 lux=1 exposure=1 skyFill=1 ground=0.109999999,0.219999999,0.330000013 useT=0 T=6500 shafts=0 scale=0.5 threshold=2 max=3 tint=0.899999976,0.800000012,0.699999988 depth=500 smoothing=0.300000012 length=1.5 angle=0.769999981 soft=20",
    "todSun 10: color=1,1,1 ambient=0.0500000007 lux=120000 exposure=1 skyFill=1 ground=0.25,0.25,0.25 useT=0 T=6500 shafts=1 scale=0.300000012 threshold=0.75 max=0.349999994 tint=1,1,1 depth=1000 smoothing=0.150000006 length=1 angle=0.535700023 soft=0",
    "windLoader 0: active=1 dir=0 strength=0 sway=0.899999976 foliage=0.25 gust=0.5,0.150000006,3",
    "windEditor 0: active=1 dir=10 strength=0.200000003 sway=1.10000002 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "windLoader 1: active=1 dir=40 strength=0.370000005 sway=1.37 foliage=0.620000005 gust=0.870000005,0.519999981,4.36999989",
    "windEditor 1: active=1 dir=40 strength=0.370000005 sway=1.37 foliage=0.620000005 gust=0.870000005,0.519999981,4.36999989",
    "windLoader 2: active=1 dir=0 strength=1 sway=0 foliage=0 gust=0,0,-7",
    "windEditor 2: active=1 dir=10 strength=1 sway=0 foliage=0 gust=0,0,-7",
    "windLoader 3: active=1 dir=0 strength=0 sway=0.899999976 foliage=0.25 gust=0.5,0.150000006,3",
    "windEditor 3: active=1 dir=10 strength=0 sway=1.10000002 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "windLoader 4: active=1 dir=-400 strength=0 sway=0.899999976 foliage=0.25 gust=0.5,0.150000006,3",
    "windEditor 4: active=1 dir=-400 strength=0.200000003 sway=1.10000002 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "windLoader 5: active=1 dir=0 strength=0 sway=0.899999976 foliage=0.25 gust=0.5,0.150000006,3",
    "windEditor 5: active=1 dir=10 strength=0.200000003 sway=1.10000002 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "windLoader 6: throws 302",
    "windEditor 6: active=1 dir=12 strength=0.200000003 sway=1.10000002 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "windLoader 7: active=1 dir=0 strength=0 sway=1 foliage=0.25 gust=0.5,0.150000006,3",
    // The one line changed by hand: the editor read the wind through its own JF, which skipped a boolean as if
    // absent (sway 1.1 kept); the table reads it as the loader does and jsonfield::Value everywhere (true = 1).
    "windEditor 7: active=1 dir=10 strength=0.200000003 sway=1 foliage=0.400000006 gust=0.699999988,0.300000012,5",
    "spot 0: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 0: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot shifted 0: pos=0,0,0 range=30 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=4039.11084 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0.0199999996",
    "spot 1: pos=1,2,3 range=12 dir=0.436435759,-0.872871518,0.21821788 inner=0.191986218 color=0.899999976,0.800000012,0.699999988 outer=0.575958669 flux=1234 normalBias=0.0199999996 volumetric=0.699999988 depthBias=0.00300000003 near=0.200000003 shadows=1 onAt=1 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "spot strict 1: pos=1,2,3 range=12 dir=0.436435759,-0.872871518,0.21821788 inner=0.191986218 color=0.899999976,0.800000012,0.699999988 outer=0.575958669 flux=1234 normalBias=0.0199999996 volumetric=0.699999988 depthBias=0.00300000003 near=0.200000003 shadows=1 onAt=1 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "spot shifted 1: pos=1,2,3 range=12 dir=0.436435759,-0.872871518,0.21821788 inner=0.191986218 color=0.899999976,0.800000012,0.699999988 outer=0.575958669 flux=1234 normalBias=0.0199999996 volumetric=0.699999988 depthBias=0.00300000003 near=0.200000003 shadows=1 onAt=1 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "spot 2: pos=0,0,0 range=20 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=1083.05359 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 2: pos=0,0,0 range=20 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=1083.05359 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot shifted 2: pos=0,0,0 range=20 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=1083.05359 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0.0199999996",
    "spot 3: pos=0,0,0 range=20 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=1000 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 3: throws 302",
    "spot shifted 3: pos=0,0,0 range=20 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=777 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0.0199999996",
    "spot 4: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=2 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 4: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=2 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot shifted 4: pos=0,0,0 range=30 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=4039.11084 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=2 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot 5: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,0.5 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 5: throws 302",
    "spot shifted 5: pos=0,0,0 range=30 dir=0,-1,0 inner=0.261799395 color=1,1,0.5 outer=0.436332315 flux=4039.11084 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0.0199999996",
    "spot 6: pos=0,0,0 range=10 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=464.676483 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0 shadows=0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "spot strict 6: throws 302",
    "spot shifted 6: pos=0,0,0 range=30 dir=0,-1,0 inner=0.261799395 color=1,1,1 outer=0.436332315 flux=4039.11084 normalBias=0.00999999978 volumetric=1 depthBias=0.00100000005 near=0.100000001 shadows=0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0.0199999996",
    "point 0: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 0: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point shifted 0: pos=0,0,0 radius=6 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.300000012,2,11 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point 1: pos=1,2,3 radius=3.70000005 color=0.899999976,0.800000012,0.699999988 flux=1234 volumetric=0.699999988 shadows=1 flicker=0.200000003,5,9 onAt=2 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "point strict 1: pos=1,2,3 radius=3.70000005 color=0.899999976,0.800000012,0.699999988 flux=1234 volumetric=0.699999988 shadows=1 flicker=0.200000003,5,9 onAt=2 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "point shifted 1: pos=1,2,3 radius=3.70000005 color=0.899999976,0.800000012,0.699999988 flux=1234 volumetric=0.699999988 shadows=1 flicker=0.200000003,5,9 onAt=2 day=0.25 bias=0.600000024 slope=0.400000006 sharpen=0.300000012 source=0.0500000007",
    "point 2: pos=0,0,0 radius=4 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 2: pos=0,0,0 radius=4 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point shifted 2: pos=0,0,0 radius=4 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.300000012,2,11 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point 3: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0.100000001,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 3: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0.100000001,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point shifted 3: pos=0,0,0 radius=6 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.100000001,2,0 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point 4: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 4: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point shifted 4: pos=0,0,0 radius=6 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.300000012,2,11 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point 5: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 5: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point shifted 5: pos=0,0,0 radius=6 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.300000012,2,11 onAt=0 day=0 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point 6: pos=0,0,0 radius=1 color=1,1,1 flux=4.46804285 volumetric=1 shadows=0 flicker=0,0,0 onAt=0 day=1 bias=0.5 slope=0.5 sharpen=0 source=0",
    "point strict 6: throws 302",
    "point shifted 6: pos=0,0,0 radius=6 color=1,1,1 flux=35.7443428 volumetric=1 shadows=0 flicker=0.300000012,2,11 onAt=0 day=0.5 bias=0.5 slope=0.5 sharpen=0 source=0",
};

void TestSunWindAndLampKeysReadAsBefore()
{
    const std::vector<std::string> lines = keysgolden::Lines();
    const char* print = std::getenv("TC_KEYS_GOLDEN"); // NOLINT: a test's own switch
    if (print && std::string(print) == "print")
    {
        for (const std::string& line : lines) { std::printf("KEYS %s\n", line.c_str()); }
        return;
    }
    Check(lines.size() == std::size(kKeysGolden), "R22.c golden: as many lines as the hand code printed (" +
                                                      std::to_string(lines.size()) + ")");
    for (std::size_t i = 0; i < lines.size() && i < std::size(kKeysGolden); ++i)
    {
        Check(lines[i] == kKeysGolden[i], "the sun's, the wind's and the lamps' keys read as their hand code did "
                                          "(R22.c golden): " + lines[i]);
    }
}

// Architecture plan R9.6a: jsonfield::Value / As read a level's field exactly as value() / get<T>() do -- the same
// conversions, so the editor shows and applies what the loader read -- and give the fallback exactly where those throw;
// inside a StrictScope (the level loader) they throw as before. Every case is checked against the library itself.
struct LevelFieldTally
{
    int reads = 0;
    int libraryThrows = 0;
    std::string mismatch;
};

template <class T>
void CheckLevelField(const Json& object, const char* key, T fallback, const char* type, LevelFieldTally& tally)
{
    const auto fail = [&](const char* what) {
        if (tally.mismatch.empty()) { tally.mismatch = std::string(type) + " '" + key + "': " + what; }
    };
    ++tally.reads;
    bool throws = false;
    T expected = fallback;
    try { expected = object.value(key, fallback); }
    catch (const Json::exception&) { throws = true; }
    tally.libraryThrows += throws ? 1 : 0;
    if (!(jsonfield::Value(object, key, fallback) == (throws ? fallback : expected)))
    {
        fail("the editor's read is neither value()'s nor the fallback");
    }
    bool strictThrows = false;
    T strict = fallback;
    {
        jsonfield::StrictScope scope;
        try { strict = jsonfield::Value(object, key, fallback); }
        catch (const Json::exception&) { strictThrows = true; }
    }
    if (strictThrows != throws || (!throws && !(strict == expected))) { fail("the loader's read is not value()'s"); }
    if (object.is_object() && object.contains(key))
    {
        const Json& element = object.at(key);
        bool getThrows = false;
        T got = fallback;
        try { got = element.get<T>(); }
        catch (const Json::exception&) { getThrows = true; }
        if (!(jsonfield::As(element, fallback) == (getThrows ? fallback : got))) { fail("As is neither get<T>()'s nor the fallback"); }
        bool asStrictThrows = false;
        {
            jsonfield::StrictScope scope;
            try { (void)jsonfield::As(element, fallback); }
            catch (const Json::exception&) { asStrictThrows = true; }
        }
        if (asStrictThrows != getThrows) { fail("As under the loader's scope does not throw where get<T>() does"); }
        // R9.6b: Find -- the value where get<T>() takes it, nothing where it throws; under the scope, the throw.
        const std::optional<T> found = jsonfield::Find<T>(object, key);
        if (getThrows ? found.has_value() : !(found.has_value() && *found == got)) { fail("Find is neither get<T>()'s nor nothing"); }
        bool findStrictThrows = false;
        {
            jsonfield::StrictScope scope;
            try { (void)jsonfield::Find<T>(object, key); }
            catch (const Json::exception&) { findStrictThrows = true; }
        }
        if (findStrictThrows != getThrows) { fail("Find under the loader's scope does not throw where get<T>() does"); }
    }
    else if (jsonfield::Find<T>(object, key).has_value())
    {
        fail("Find finds a field that is not there");
    }
}

enum class LevelFieldEnum : int { A = 0, B = 3 };

void TestALevelFieldReadsAsValueDid()
{
    const Json level = Json::parse(R"({"t": true, "f": false, "i": 3, "n": -2, "u": 4000000000, "x": 3.7, "s": "text",
                                       "z": null, "a": [1, 2], "o": {"k": 1}})");
    LevelFieldTally tally;
    const char* keys[] = { "t", "f", "i", "n", "u", "x", "s", "z", "a", "o", "absent" };
    for (const Json* object : { &level, &level.at("a"), &level.at("s") }) // an object, and two that are not
    {
        for (const char* key : keys)
        {
            CheckLevelField<bool>(*object, key, true, "bool", tally);
            CheckLevelField<int>(*object, key, -7, "int", tally);
            CheckLevelField<std::uint32_t>(*object, key, 9u, "uint32", tally);
            CheckLevelField<float>(*object, key, 0.25f, "float", tally);
            CheckLevelField<double>(*object, key, 0.5, "double", tally);
            CheckLevelField<std::int64_t>(*object, key, -9, "int64", tally);
            CheckLevelField<std::uint64_t>(*object, key, 11u, "uint64", tally);
            CheckLevelField<LevelFieldEnum>(*object, key, LevelFieldEnum::B, "enum", tally);
            CheckLevelField<std::string>(*object, key, std::string("fb"), "string", tally);
            CheckLevelField<Json>(*object, key, Json("fb"), "json", tally);
        }
    }
    Check(tally.mismatch.empty(), "a level's field reads as value() / get<T>() did, the fallback where they throw -- " +
                                      tally.mismatch);
    Check(tally.libraryThrows >= 50 && tally.reads - tally.libraryThrows >= 50,
          "the matrix holds both reads the library converts and reads it throws on");
    Check(jsonfield::Value(level, "x", 0) == 3 && jsonfield::Value(level, "t", 0.0f) == 1.0f &&
              jsonfield::Value(level, "t", 0.5) == 0.5,
          "value()'s own conversions: 3.7 is 3 as an int, true is 1 as a float, true is no double");
    Check(jsonfield::Value(level, "s", "fb") == "text" && jsonfield::Value(level, "i", "fb") == "fb",
          "a literal fallback reads a string");
    Check(!jsonfield::StrictScope::Active(), "the loader's scope ends with its block");
}

// Architecture plan R9.6b: the readers the level loader shares with the editor -- the object registry and factory with
// their key tables, the environment sections' tables, the local lights, the ocean's render block -- take a key of
// another type without throwing when the editor reads its document (in a frame, where a throw is std::terminate with
// the unsaved level), and still throw inside the loader's StrictScope (the load stops with the file named). Every field
// down to depth 3 of every distinct object (by type and mesh, its mesh.json's keys folded in) and of every environment
// section of the levels in data/levels is given, one at a time, values of other types.
void CollectFieldPointers(const Json& value, const Json::json_pointer& at, int depth, std::vector<Json::json_pointer>& out)
{
    if (depth > 3) { return; }
    if (value.is_object())
    {
        for (auto it = value.begin(); it != value.end(); ++it)
        {
            const Json::json_pointer p = at / it.key();
            out.push_back(p);
            CollectFieldPointers(it.value(), p, depth + 1, out);
        }
    }
    else if (value.is_array() && depth > 0) // an object's array (a position, a slot list): its elements too
    {
        for (std::size_t i = 0; i < value.size() && i < 4; ++i)
        {
            const Json::json_pointer p = at / i;
            out.push_back(p);
            CollectFieldPointers(value[i], p, depth + 1, out);
        }
    }
}

void TestALevelKeyOfAnotherTypeDoesNotEndTheEditor(Scene& scene)
{
    const Json wrong[] = { Json("x"), Json(true), Json(7), Json::array({ 1, "y" }), Json{ { "k", 1 } }, Json() };
    const SceneObjectRegistry registry = SceneObjectRegistry::CreateWithBuiltins();
    SceneObjectRegistry::CreationContext creation{ scene };
    SceneObjectFactory::MeshAssetLoadScope meshAssets; // each mesh.json parsed once, as a level load does
    int reads = 0;
    int strictThrows = 0;
    std::string editorThrow;
    // One section (or object) under every mutation: `read` is what the editor's road calls on it.
    const auto mutateAll = [&](const std::string& where, const Json& section, const auto& read)
    {
        std::vector<Json::json_pointer> fields;
        CollectFieldPointers(section, Json::json_pointer(), 0, fields);
        for (const Json::json_pointer& field : fields)
        {
            for (const Json& value : wrong)
            {
                Json mutated = section;
                mutated[field] = value;
                ++reads;
                try { read(mutated); }
                catch (const std::exception& e)
                {
                    if (editorThrow.empty()) { editorThrow = where + field.to_string() + " = " + value.dump() + ": " + e.what(); }
                }
                jsonfield::StrictScope loader;
                try { read(mutated); }
                catch (const Json::exception&) { ++strictThrows; }
                catch (const std::exception&) {} // the loader's catch takes nlohmann's own only; counted as no throw
            }
        }
    };

    std::set<std::string> seenObjects;
    int objects = 0;
    int sections = 0;
    for (const auto& entry : std::filesystem::directory_iterator("data/levels"))
    {
        if (entry.path().extension() != ".json") { continue; }
        std::ifstream in(entry.path()); // vfs-ok: a test reading the repository's levels
        const Json raw = Json::parse(in, nullptr, false, /*ignore_comments=*/true);
        if (!raw.is_object()) { continue; }
        const Json level = levelmigrate::Migrate(raw, true);
        const std::string name = entry.path().stem().string();
        for (const Json& o : level.value("objects", Json::array()))
        {
            const std::string type = o.is_object() ? o.value("type", std::string()) : std::string();
            if (type != "staticMesh" && type != "transparentMesh" && type != "instancedModels" && type != "particleEmitter")
            {
                continue;
            }
            const std::string identity = type + "|" + o.value("mesh", o.value("model", o.value("preset", std::string())));
            if (!seenObjects.insert(identity).second) { continue; }
            ++objects;
            mutateAll(name + " object " + identity, SceneObjectFactory::ResolveMeshAsset(o),
                      [&](const Json& m) { (void)registry.Create(type, creation, m); });
        }
        const Json post = level.value("postProcess", Json::object());
        const auto section = [&](const char* key, const Json& s, const auto& read)
        {
            if (s.is_object()) { ++sections; mutateAll(name + " " + key, s, read); }
        };
        section("gtao", post.value("gtao", Json()), [](const Json& m) { GtaoSettings s; GtaoSettingsJson::ApplyOverrides(m, s); });
        section("heightFog", post.value("heightFog", Json()),
                [](const Json& m) { HeightFogSettings s; HeightFogSettingsJson::ApplyOverrides(m, s); });
        section("bloom", post.value("bloom", Json()), [](const Json& m) { BloomSettings s; BloomSettingsJson::ApplyOverrides(m, s); });
        section("cameraExposure", post.value("cameraExposure", Json()),
                [](const Json& m) { render::CameraExposureSettings s; render::PhotographicSettingsJson::ApplyOverrides(m, s); });
        section("colorPipeline", post.value("colorPipeline", Json()),
                [](const Json& m) { render::ColorPipelineSettings s; render::PhotographicSettingsJson::ApplyOverrides(m, s); });
        section("skyAtmosphere", level.value("skyAtmosphere", Json()),
                [](const Json& m) { SkyAtmosphereSettings s; SkyAtmosphereSettingsJson::ApplyOverrides(m, s); });
        section("volumetricCloud", level.value("volumetricCloud", Json()),
                [](const Json& m) { VolumetricCloudSettings s; VolumetricCloudSettingsJson::ApplyOverrides(m, s); });
        section("timeOfDay", level.value("timeOfDay", Json()), [](const Json& m) {
            TimeOfDaySettings s;
            DirectionalLight sun = TimeOfDaySettingsJson::DefaultSun();
            TimeOfDaySettingsJson::ApplyOverrides(m, s, sun);
        });
        section("ocean.render", level.value("ocean", Json::object()).value("render", Json()),
                [](const Json& m) { OceanRenderConfig r; OceanRenderConfigJson::ApplyOverrides(m, r); });
        for (const Json& light : level.value("spotLights", Json::array()))
        {
            section("spotLight", light, [](const Json& m) { SpotLightDesc d{}; levelenv::ReadSpotLight(m, d); });
            break; // the keys are the same in every light of a level
        }
        for (const Json& light : level.value("pointLights", Json::array()))
        {
            section("pointLight", light, [](const Json& m) { PointLightDesc d{}; levelenv::ReadPointLight(m, d); });
            break;
        }
    }
    std::printf("  R9.6b: %d distinct objects and %d sections, %d reads of a field of another type, %d threw under the "
                "loader's scope\n", objects, sections, reads, strictThrows);
    Check(objects >= 10 && sections >= 20, "the levels' objects and sections were found and read");
    Check(editorThrow.empty(), "a level key of another type does not throw out of the editor's readers -- " + editorThrow);
    Check(strictThrows > reads / 20, "and inside the level loader's scope it still throws, as value() did");
}

// Architecture plan R9.6c: the editor's own readers of its document, in the frame -- the environment runtime's apply (an
// Inspector edit, MCP setEnvironment), setEnvironment's list of keys, the document's object and zone reads -- take a
// field of another type without throwing. Every environment object (one per type) and every distinct object of the
// levels in data/levels, each field down to depth 3 given values of other types, one at a time.
void TestTheEditorAppliesFieldsOfAnotherType(Renderer& renderer, Scene& scene, LevelManager& levels)
{
    const Json wrong[] = { Json("x"), Json(true), Json(7), Json::array({ 1, "y" }), Json{ { "k", 1 } }, Json() };
    int reads = 0;
    int targets = 0;
    std::string thrown;
    std::set<std::string> seen;
    for (const auto& entry : std::filesystem::directory_iterator("data/levels"))
    {
        if (entry.path().extension() != ".json") { continue; }
        EditorSceneDocument doc;
        if (!doc.LoadFromLevelFile(entry.path().string())) { continue; }
        EditorSelection selection;
        EditorContext ctx{ renderer, scene, levels, doc, selection };
        const std::string name = entry.path().stem().string();
        const auto mutateAll = [&](const std::string& where, const Json& original, const auto& read)
        {
            ++targets;
            std::vector<Json::json_pointer> fields;
            CollectFieldPointers(original, Json::json_pointer(), 0, fields);
            for (const Json::json_pointer& field : fields)
            {
                for (const Json& value : wrong)
                {
                    Json mutated = original;
                    mutated[field] = value;
                    ++reads;
                    try { read(mutated); }
                    catch (const std::exception& e)
                    {
                        if (thrown.empty()) { thrown = where + field.to_string() + " = " + value.dump() + ": " + e.what(); }
                    }
                }
            }
        };
        for (EditorObject& env : doc.Environment())
        {
            if (!seen.insert("env|" + env.type).second) { continue; }
            const Json original = env.properties;
            // The ocean's and the wind's apply reach Systems::GetOceanSimulation(), which this tool does not make (an
            // assert); their fields go through JF (a number or the default) and OceanRenderConfigJson (R9.6b's gate).
            const bool applies = env.type != "ocean" && env.type != "wind";
            mutateAll(name + " " + env.type, original, [&](const Json& m) {
                env.properties = m;
                if (applies) { EnvironmentRuntime::Apply(ctx, env); }
                (void)envsettings::Enumerate(doc);
            });
            env.properties = original;
        }
        for (const EditorObject& object : doc.Objects())
        {
            const Json o = EditorSceneDocument::ObjectToJson(object);
            const std::string identity = object.type + "|" + jsonfield::Value(o, "mesh", jsonfield::Value(o, "model", ""));
            if (!seen.insert(identity).second) { continue; }
            mutateAll(name + " object " + identity, o, [&](const Json& m) {
                const EditorObject read = EditorSceneDocument::ObjectFromJson(EditorObjectId{ 1 }, m);
                editorzone::Zone zone;
                (void)editorzone::FromObject(read, zone);
            });
        }
    }
    std::printf("  R9.6c: %d environment objects and objects, %d applies and reads with a field of another type\n",
                targets, reads);
    Check(targets >= 20 && reads >= 5000, "the levels' environment and objects were read");
    Check(thrown.empty(), "the editor applies and reads a field of another type without throwing -- " + thrown);
}

// Wave 3 review: a child of a CompositeCommand that throws (a field of another type), which RunEditorAction and
// DrawPanelGuarded catch since R9.6d / R10.2, leaves no half an edit: the children before it are undone, the document's
// dirty flag is what it was, and the exception goes on to the caller's catch. A child that refuses does the same.
void TestACompositeThatThrowsTakesBackWhatItDid(const EditorActionContext& actionCtx)
{
    struct Step final : EditorCommand
    {
        Step(int& value, int mode) : value_(value), mode_(mode) {}
        bool Execute(EditorContext& ctx) override
        {
            if (mode_ == 1) { throw std::runtime_error("a field of another type"); }
            if (mode_ == 2) { return false; }
            ++value_;
            ctx.document.SetDirty(true);
            return true;
        }
        void Undo(EditorContext&) override { --value_; }

    private:
        int& value_;
        int mode_ = 0;
    };
    EditorSceneDocument document;
    EditorSelection selection;
    EditorContext ctx{ actionCtx.editor.renderer, actionCtx.editor.scene, actionCtx.editor.levelManager, document, selection };
    for (const int mode : { 1, 2 })
    {
        document.SetDirty(false);
        int value = 0;
        CompositeCommand composite("composite");
        composite.Add(std::make_unique<Step>(value, 0));
        composite.Add(std::make_unique<Step>(value, 0));
        composite.Add(std::make_unique<Step>(value, mode));
        bool threw = false;
        bool ran = true;
        try { ran = composite.Execute(ctx); }
        catch (const std::runtime_error&) { threw = true; }
        Check(value == 0, "a composite whose child " + std::string(mode == 1 ? "throws" : "refuses") + " should undo the children before it (" + std::to_string(value) + " left done)");
        Check(!document.IsDirty(), "a composite that did nothing should leave the document as clean as it was");
        Check(mode == 1 ? threw : (!threw && !ran), "a child's throw should reach the caller's catch, a refusal be the composite's false");
    }
}

// Architecture plan R9.6d: the model's and MCP's parameters reach readers that take them with value(), and the command
// bar runs actions, previews them and asks questions in the frame with no catch of its own (MCP has one). A parameter
// of another type is an answer -- the action's status (RunEditorAction's catch), the preview's problem (the parameter
// typing), the question's error (editorquery::Answer's catch) -- never a throw.
void TestAParameterOfAnotherTypeIsAnAnswerNotACrash(const EditorActionContext& actionCtx)
{
    std::string what;
    const auto noThrow = [&what](const auto& call) {
        try { call(); return true; }
        catch (const std::exception& e) { what = e.what(); return false; }
    };
    // An action: a light's lumens as a word (RunEditorAction is called without ValidateParams by the editor's own commands).
    EditorCommandStack stack;
    std::string status;
    bool ran = true;
    const Json lights = { { "items", Json::array({ Json{ { "position", Json::array({ 1, 2, 3 }) }, { "lumens", "bright" } } }) } };
    const bool actionOk =
        noThrow([&] { ran = RunEditorAction(actionCtx, stack, MakeActionIntent("addLights", lights), {}, status); }) &&
        !ran && status.find("another type") != std::string::npos && stack.HistorySize() == 0;
    const std::string actionSays = actionOk ? status : "threw or ran: " + what + " / " + status;
    // A preview: the same light, as the command bar previews the model's answer -- the parameter typing (ValidateParams)
    // refuses it before any reader (shown 2026-11-27: without the two catches below and above, it still answered).
    EditorIntentPreview preview;
    what.clear();
    const bool previewOk =
        noThrow([&] { preview = BuildIntentPreview(actionCtx, MakeActionIntent("addLights", lights)); }) &&
        !preview.executable && !preview.problem.empty();
    const std::string previewSays = previewOk ? preview.problem : "threw or passed: " + what + " / " + preview.problem;
    // A question: a zone named by a number.
    EditorIntent question;
    question.kind = EditorIntentKind::Query;
    EditorIntentQuery ask;
    ask.query = "zoneInfo";
    ask.params = Json{ { "zone", 7 } };
    question.asks.push_back(ask);
    std::string answer;
    what.clear();
    const bool questionOk = noThrow([&] { answer = editorquery::Answer(actionCtx, question); }) &&
                            answer.find("another type") != std::string::npos;
    const std::string questionSays = questionOk ? answer : "threw or answered: " + what + " / " + answer;
    Check(actionOk && previewOk && questionOk,
          "a parameter of another type is an answer, not a throw -- action: " + actionSays + "; preview: " + previewSays +
              "; question: " + questionSays);
}

void TestJsonFieldsAreReadWithoutThrowing()
{
    const Json h = Json::parse(R"({"build": 4, "zip": null, "version": 1.5, "published": 1, "levels": "a.json",
                                   "names": ["a", 7, "b"], "bytes": 123, "result": "built"})");

    // The trap itself, so that nobody "simplifies" the readers back: the library throws on each of these.
    const auto throws = [](const auto& read)
    {
        try { read(); }
        catch (const Json::exception&) { return true; }
        return false;
    };
    Check(throws([&] { (void)h.value("zip", std::string()); }), "nlohmann's value() throws on a null where a string is read");
    Check(throws([&] { (void)h.value("version", std::string()); }), "... and on a number where a string is read");
    Check(throws([&] { (void)h.value("levels", std::vector<std::string>{}); }), "... and on a string where a list is read");

    Check(jsonfield::Get(h, "zip", std::string("none")) == "none", "a null reads as the fallback");
    Check(jsonfield::Get(h, "version", std::string("0.0.0")) == "0.0.0", "a number where a string is read: the fallback");
    Check(jsonfield::Get(h, "published", false) == false, "a number where a flag is read: the fallback");
    Check(jsonfield::Get(h, "result", 0) == 0, "a string where a number is read: the fallback");
    Check(jsonfield::Get(h, "version", 0) == 0, "1.5 is not an integer");
    Check(Near(jsonfield::Get(h, "version", 0.0f), 1.5f) && Near(jsonfield::Get(h, "build", 0.0f), 4.0f),
          "a float reads any number");
    Check(jsonfield::Get(h, "build", 0) == 4 && jsonfield::Get(h, "bytes", 0ull) == 123ull, "an integer is read");
    Check(jsonfield::Get(h, "result", "?") == "built" && jsonfield::Get(h, "absent", "?") == "?",
          "a string is read; a literal fallback reads a string");
    Check(jsonfield::Get(h, "levels", std::vector<std::string>{ "x" }) == std::vector<std::string>{ "x" },
          "a string where a list is read: the fallback");
    Check(jsonfield::Get(h, "names", std::vector<std::string>{}) == (std::vector<std::string>{ "a", "b" }),
          "a list keeps its strings and leaves the rest out");
    Check(jsonfield::Get(h, "zip", Json(1)).is_null() && jsonfield::Get(h, "absent", Json(1)) == Json(1),
          "the field as it is, whatever it holds");
    Check(jsonfield::Get(Json(5), "build", 9) == 9 && jsonfield::Get(Json::array(), "x", std::string("f")) == "f",
          "what is not an object has no fields");

    // The Build Distribution window's History > Delete. tools/build_dist.py writes "zip": null for a build without an
    // archive (the test profile), and the walk over the LATER builds read every entry's zip as a string: a release
    // build, then a test build, then Delete of the first -- the editor went down.
    const Json history = Json::parse(R"([
        {"build": 1, "result": "built", "folder": "d/a-0.1.0", "zip": "d/a-0.1.0.zip"},
        {"build": 2, "result": "built", "folder": "d/b-0.1.0", "zip": null},
        7,
        {"build": 3, "result": "failed", "folder": "d/a-0.1.0", "zip": "d/a-0.1.0.zip"},
        {"build": 4, "result": "built", "folder": "d/a-0.1.0", "zip": 12}
    ])");
    Check(!throws([&] { (void)BuildDistributionPanel::LaterOwnerOf(history, 1, "zip", "d/a-0.1.0.zip"); }),
          "a later build without an archive does not throw out of the delete confirmation");
    Check(BuildDistributionPanel::LaterOwnerOf(history, 1, "zip", "d/a-0.1.0.zip") == 0,
          "nobody replaced build 1's archive: a null, a failed build and a number are not owners");
    Check(BuildDistributionPanel::LaterOwnerOf(history, 1, "folder", "d/a-0.1.0") == 4,
          "build 4 replaced build 1's folder");
    Check(BuildDistributionPanel::LaterOwnerOf(history, 4, "folder", "d/a-0.1.0") == 0, "nothing is later than the last");
    Check(BuildDistributionPanel::LaterOwnerOf(Json::object(), 1, "zip", "x") == 0 &&
              BuildDistributionPanel::LaterOwnerOf(history, 1, "zip", "") == 0,
          "a history that is no list, or no path at all, has no owner");
}

// A stand-in for the model's server (as tools/reaper_probe.py does it): a python script from a temp folder, in a job that
// ends it with this test (KILL_ON_JOB_CLOSE), whatever the test does.
struct PythonStandIn
{
    HANDLE job = nullptr;
    PROCESS_INFORMATION info{};

    bool Start(const std::filesystem::path& script, const std::string& args)
    {
        job = ::CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        {
            return false;
        }
        std::wstring command = L"python \"" + script.wstring() + L"\" " + vfs::Widen(args);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (!::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                              nullptr, &startup, &info))
        {
            return false;
        }
        ::AssignProcessToJobObject(job, info.hProcess);
        ::ResumeThread(info.hThread);
        return true;
    }
    bool Alive() const
    {
        DWORD code = 0;
        return info.hProcess && ::GetExitCodeProcess(info.hProcess, &code) && code == STILL_ACTIVE;
    }
    std::string Image() const
    {
        std::wstring image(32768, L'\0');
        DWORD size = static_cast<DWORD>(image.size());
        return ::QueryFullProcessImageNameW(info.hProcess, 0, image.data(), &size) ? vfs::Narrow(image.substr(0, size)) : "";
    }
    ~PythonStandIn()
    {
        if (info.hProcess) { ::TerminateProcess(info.hProcess, 0); ::CloseHandle(info.hProcess); }
        if (info.hThread) { ::CloseHandle(info.hThread); }
        if (job) { ::CloseHandle(job); }
    }
};

// A script listening on a free port, once the listener table says it is the one listening there; 0 when none came up.
int StartListening(PythonStandIn& standIn, const std::filesystem::path& script, const std::string& extraArgs)
{
    const int base = 21000 + static_cast<int>(::GetCurrentProcessId() % 20000u);
    for (int port = base; port < base + 40; ++port)
    {
        PythonStandIn attempt;
        if (!attempt.Start(script, std::to_string(port) + " " + extraArgs)) { return 0; }
        for (int i = 0; i < 100 && attempt.Alive(); ++i)
        {
            if (llmclient::FindListenerPid("127.0.0.1:" + std::to_string(port)) == attempt.info.dwProcessId)
            {
                std::swap(standIn.job, attempt.job);
                std::swap(standIn.info, attempt.info);
                return port;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    return 0;
}

// `--job-parent <file>`: a stand-in for the editor in TestTheBuildsPythonAndItsJob -- the build's job made by the same
// function, a child (python sleeping) put in it, the child's PID written to <file>; then it waits to be killed.
int JobParent(const char* pidFile)
{
    std::string why;
    HANDLE job = static_cast<HANDLE>(dist::CreateBuildJobObject(why));
    if (!job) { return 2; }
    std::wstring command = L"python -c \"import time; time.sleep(120)\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    if (!::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                          nullptr, &startup, &info) ||
        !::AssignProcessToJobObject(job, info.hProcess))
    {
        return 3;
    }
    ::ResumeThread(info.hThread);
    {
        std::ofstream out(pidFile, std::ios::trunc);
        out << info.dwProcessId;
    }
    ::Sleep(INFINITE);
    return 0;
}

// docs/gameplay_activities_plan.md J9: a chase, whole, with no scene -- game::Race and game::JobSystem over a physics world of
// their own, a flat sea, a round course, two boat-shaped boxes. The runaway leaves while the player is held; the player's
// autopilot, faster, catches it: held within the range for the time, on end; paid, written; the runaway lies there until the
// result is closed. The player who lies still: it runs its lap and pays nothing. Lost, it is not put back out of the
// chaser's hands nor onto the chaser, and is once they are away. The helm left, a boat that could not be made: called off, the
// job still taken.
void TestChase()
{
    threading::RoleScope role(threading::ThreadRole::Game);
    class Calm final : public physics::WaterSurface
    {
    public:
        bool Present() const override { return true; }
        bool HasWaves() const override { return false; }
        float Level() const override { return 0.0f; }
        float SampleHeight(float, float, float) const override { return 0.0f; }
    };
    class Boat final : public RenderableObject
    {
    public:
        explicit Boat(std::string path) : RenderableObject("", L""), path_(std::move(path))
        {
            physics::CollisionSettings shape;
            shape.shape = physics::ShapeKind::Custom;
            physics::CollisionPrimitive part;
            part.kind = physics::PrimitiveKind::Box;
            part.halfExtents = Math::float3(5.0f, 1.35f, 1.17f);
            shape.primitives.push_back(part);
            physics::SetCollision(*this, shape);
            physics::SetVessel(*this, std::make_shared<physics::VesselSettings>());
            physics::SetBuoyant(*this, true);
            physics::SetMotion(*this, physics::Motion::Dynamic);
        }
        const std::string& GetGeometryPath() const override { return path_; }
        bool IsSimpleRender() const override { return false; }

    private:
        std::string path_; // a custom shape reads no file; the race wants its kind
    };
    // What a check sets, put back when it ends.
    struct Restore
    {
        game::BotSettings bots = game::BotSettingsRef();
        game::ChaseRule rule = game::ChaseRuleRef();
        ~Restore()
        {
            game::BotSettingsRef() = bots;
            game::ChaseRuleRef() = rule;
        }
    } restore;
    game::BotSettingsRef() = game::BotSettings{};
    game::BotSettingsRef().learn = 0.0f; // no memory file of this course
    game::BotSettingsRef().gripLearn = 0.0f;
    game::ChaseRuleRef() = game::ChaseRule{};

    const ProfileCheckFolder where("chase_check");
    game::RequestProfileSlot(1, nullptr);
    game::LevelGameData data;
    data.course.level = "data/levels/chase_check.json";
    data.course.fleet = { "models/yacht/yacht.mesh.json", "models/runner/runner.mesh.json" };
    constexpr float kRadius = 110.0f;
    constexpr int kGates = 8;
    for (int i = 0; i < kGates; ++i)
    {
        const float bearing = 6.2831853f * static_cast<float>(i) / static_cast<float>(kGates);
        for (const float r : { kRadius - 11.0f, kRadius + 11.0f })
        {
            data.course.marks.push_back(game::RaceMark{ Math::float3(r * std::sin(bearing), 0.0f, r * std::cos(bearing)), i + 1, "" });
        }
    }
    for (const char* object : {
             R"({"id": 801, "name": "Thief", "type": "job", "kind": "chase", "position": [0, 0, 0], "boat": "runner", "pace": 0.6, "laps": 2, "reward": 70})",
             R"({"id": 802, "name": "Fast thief", "type": "job", "kind": "chase", "position": [0, 0, 0], "pace": 1.0, "reward": 50})",
             R"({"id": 803, "name": "Ghost", "type": "job", "kind": "chase", "position": [0, 0, 0], "boat": "ghost_ship", "reward": 10})",
             R"({"id": 804, "name": "Odd", "type": "job", "kind": "chase", "position": [0, 0, 0], "pace": 7, "timeLimit": 30, "rivals": []})" })
    {
        const Json o = Json::parse(object);
        game::ReadGameKeys(o, o["type"].get<std::string>(), o["id"].get<std::uint64_t>(), o["name"].get<std::string>(), game::ObjectPlace{}, data);
    }
    Check(data.jobs.size() == 4 && data.jobs[0].kind == game::JobKind::Chase && data.jobs[0].boat == "runner" && data.jobs[0].pace == 0.6f && data.jobs[0].laps == 2 &&
              data.jobs[0].problems.empty() && data.jobs[1].boat.empty() && data.jobs[1].laps == 1,
          "a chase's keys: boat, pace, laps, reward");
    {
        std::string problems;
        for (const std::string& p : data.jobs[3].problems) { problems += p + "; "; }
        Check(data.jobs[3].pace == 1.0f && problems.find("'pace' is out of 0.3-1") != std::string::npos && problems.find("'timeLimit' is not a key of a chase job") != std::string::npos &&
                  problems.find("'rivals' is not a key of a chase job") != std::string::npos,
              "a pace of 7, a time limit, rivals: problems, not a throw -- " + problems);
    }

    const Calm calm;
    physics::World world;
    VesselSystem vessels(world);
    world.SetWater(&calm);
    game::Profile profile;
    game::ProfileSystem profiles{ profile };
    game::Race race;
    game::CargoSystem cargo;
    game::JobSystem jobs{ profile, race, cargo };
    auto mine = std::make_unique<Boat>("models/yacht/yacht.mesh.json");
    std::vector<std::unique_ptr<Boat>> made; // the race's own
    bool make = true;
    constexpr float kDt = 1.0f / 60.0f;
    physics::VesselInput hand; // the player's own, with the autopilot off
    const auto frame = [&]()
    {
        race.Tick(vessels, kDt);
        vessels.SetHelmInput(race.HoldsHelm() ? physics::VesselInput{} : race.Autopilot() ? race.HelmOrder() : hand);
        jobs.Tick(12.0f, kDt);
        for (const RenderableObjectBase* gone : race.TakeDespawns())
        {
            made.erase(std::remove_if(made.begin(), made.end(), [&](const std::unique_ptr<Boat>& boat) { return boat.get() == gone; }), made.end());
        }
        for (const game::RaceSpawn& spawn : race.TakeSpawns())
        {
            if (!make)
            {
                race.OnSpawned(spawn.ticket, nullptr);
                continue;
            }
            made.push_back(std::make_unique<Boat>(spawn.asset));
            made.back()->SetPosition(spawn.position);
            race.OnSpawned(spawn.ticket, made.back().get());
        }
        world.Tick(kDt);
        world.KickStep();
        world.FinishStep();
        world.SyncPoses();
    };
    std::vector<physics::VesselHull> hulls;
    const auto hullOf = [&](const RenderableObject* boat)
    {
        vessels.CollectHulls(hulls);
        for (const physics::VesselHull& hull : hulls)
        {
            if (hull.object == boat) { return hull; }
        }
        return physics::VesselHull{};
    };
    const auto chase = [&]() { return Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"].value("chase", Json::object()); };
    const auto until = [&](auto&& done, float seconds)
    {
        for (float t = 0.0f; t < seconds; t += kDt)
        {
            if (done()) { return true; }
            frame();
        }
        return done();
    };
    const auto phaseIs = [&](game::Race::Phase phase) { return [&race, phase]() { return race.GetPhase() == phase; }; };
    const auto start = [&](int job)
    {
        std::string why;
        const bool taken = jobs.Accept(job, &why);
        Check(taken, "the chase is taken: " + why);
        const Json next = Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"]["nextGrid"];
        Check(next["armed"] == true && next["chase"] == true && next["boats"] == 1, "the next grid is a chase's, one boat on it: " + next.dump());
        race.RequestStart();
        Check(until(phaseIs(game::Race::Phase::Countdown), 6.0f), "its start puts both on the grid");
    };
    const auto close = [&]()
    {
        jobs.CloseWindows();
        race.CloseResults();
        frame();
        frame();
    };

    profiles.Begin();
    race.Begin(data.course);
    jobs.Begin(data);
    for (int i = 0; i < 30; ++i) { frame(); } // its body is made by the first
    Check(vessels.SetHelm(mine.get()), "the player at the helm");
    frame();
    std::string why;
    Check(!jobs.Available(2, &why) && why.find("ghost_ship") != std::string::npos, "a boat the fleet has not: the board says so -- " + why);

    // ---- caught ----
    game::ChaseRuleRef().lead = 5.0f; // not the races' countdown
    start(1);
    Check(made.size() == 1 && made[0]->GetGeometryPath() == "models/runner/runner.mesh.json" && race.Chasing() && jobs.GetState() == game::JobSystem::State::Running,
          "one boat is made, the one the job names: " + std::to_string(made.size()) + " made, " + (made.empty() ? std::string("-") : made[0]->GetGeometryPath()) + ", chasing " +
              std::to_string(race.Chasing()) + ", the job " + game::JobSystem::StateName(jobs.GetState()));
    const game::RaceStart grid = game::StartOf(race.Track());
    const auto ahead = [&](const RenderableObject* boat) { const physics::VesselHull hull = hullOf(boat); return (Math::float2(hull.position.x, hull.position.z) - grid.center).Dot(grid.along); };
    const float mineAt = ahead(mine.get());
    const float runnerAt = ahead(made[0].get());
    Check(std::fabs(runnerAt - mineAt - 24.0f) < 1.0f, "the runaway on the front row, the player a row behind: " + std::to_string(runnerAt - mineAt) + " m between them");
    Check(race.HoldsHelm(), "the helm is held on the grid");
    int leadFrames = 0;
    for (; race.GetPhase() == game::Race::Phase::Countdown && leadFrames < 900; ++leadFrames) { frame(); }
    Check(race.GetPhase() == game::Race::Phase::Racing && std::fabs(static_cast<float>(leadFrames) * kDt - 5.0f) < 0.1f,
          "the countdown is the chase's lead: " + std::to_string(static_cast<float>(leadFrames) * kDt) + " s of 5");
    {
        const float ran = ahead(made[0].get()) - runnerAt;
        const float drifted = std::fabs(ahead(mine.get()) - mineAt);
        const float gap = chase()["distance"].get<float>();
        Check(ran > 10.0f && drifted < 1.0f && gap > 24.0f + 10.0f - 2.0f,
              "the runaway left while the player was held: it ran " + std::to_string(ran) + " m, the player " + std::to_string(drifted) + ", " + std::to_string(gap) + " m apart at the start");
    }
    race.ToggleAutopilot();
    Json standing;
    float fastest = 0.0f;
    float heldMost = 0.0f;
    float clock = 0.0f;
    while (race.GetPhase() == game::Race::Phase::Racing && clock < 90.0f)
    {
        const Json now = Json::parse("{" + race.ReadoutJson().substr(1) + "}")["race"];
        if (now["phase"] == "racing") { standing = Json{ { "splitsNow", now["splitsNow"] }, { "helm", now["standing"] } }; }
        frame();
        clock += kDt;
        fastest = std::max(fastest, hullOf(made[0].get()).speed);
        const Math::float3 a = hullOf(made[0].get()).position;
        const Math::float3 b = hullOf(mine.get()).position;
        heldMost = std::hypot(a.x - b.x, a.z - b.z) <= game::ChaseRuleRef().range ? heldMost + kDt : 0.0f;
    }
    const game::RaceResult caught = race.PlayerResult();
    char text[256];
    std::snprintf(text, sizeof(text), "%.1f s, held %.2f s at the end, the runaway %.1f m/s at most", caught.time, heldMost, fastest);
    Check(race.GetPhase() == game::Race::Phase::Finished && caught.player && caught.finished && caught.job != 0 && caught.place == 1 && std::fabs(caught.time - clock) < 0.1f,
          std::string("a faster boat catches it: ") + text);
    Check(std::fabs(heldMost - game::ChaseRuleRef().seconds) < 0.1f, std::string("held within the range for the rule's time, on end: ") + text);
    Check(fastest < 0.6f * 16.1f * 1.1f, std::string("the runaway keeps to its pace, 0.6 of 16.1 m/s: ") + text);
    bool counted = standing["splitsNow"] != 0;
    for (const Json& racer : standing["helm"]) { counted = counted || (racer["player"] == true && racer["progress"] != 0.0f); }
    Check(!counted && caught.missed == 0 && caught.splits.empty() && caught.penalty == 0.0f, "no gate of the chaser's is counted: " + standing.dump());
    const game::JobRecord record = jobs.RecordOf(jobs.Jobs()[0]);
    Check(jobs.GetState() == game::JobSystem::State::Result && profile.Data().coins == 70 && record.done && std::fabs(record.best - caught.time) < 1.0e-3f && record.medal == game::Medal::None,
          "paid whole, done, the time kept as its best: " + std::to_string(profile.Data().coins) + " coins");
    {
        for (int i = 0; i < 600; ++i) { frame(); }
        Check(made.size() == 1 && std::fabs(hullOf(made[0].get()).speed) < 3.0f && std::fabs(hullOf(mine.get()).speed) < 3.0f,
              "the runaway lies where it was caught, the autopilot off too: " + std::to_string(hullOf(made[0].get()).speed) + ", " + std::to_string(hullOf(mine.get()).speed) + " m/s 10 s on");
        close();
        frame();
        Check(made.empty() && race.GetPhase() == game::Race::Phase::Free && !race.Chasing(), "the result closed, its boat goes");
    }

    // ---- away: the player lies still ----
    if (race.Autopilot()) { race.ToggleAutopilot(); }
    float fastestAway = 0.0f;
    game::ChaseRuleRef().seconds = 1.0f; // it goes by some 30 m of reach in 2 s or more: the time alone does not save it
    start(2);
    Check(until([&]() { fastestAway = std::max(fastestAway, hullOf(made[0].get()).speed); return race.GetPhase() == game::Race::Phase::Finished; }, 180.0f), "the fast one runs its lap");
    const game::RaceResult away = race.PlayerResult();
    Check(away.serial == caught.serial + 1 && !away.finished && away.time < 0.0f && away.place == 2 && profile.Data().coins == 70 && !jobs.RecordOf(jobs.Jobs()[1]).done,
          "it got away: nothing paid, not done -- finished " + std::to_string(away.finished) + " in " + std::to_string(away.time) + " s, result #" + std::to_string(away.serial) + " after #" +
              std::to_string(caught.serial) + ", " + std::to_string(profile.Data().coins) + " coins, the chase " + chase().dump());
    Check(fastestAway > 1.3f * fastest, "at a pace of 1 it is the faster: " + std::to_string(fastestAway) + " against " + std::to_string(fastest) + " m/s");
    {
        // It gets away over the line, its chaser right before the start zone: the way on through it is no start; out of it and
        // back in is.
        const float yaw = std::atan2(grid.along.x, grid.along.y);
        const auto before = [&](float metres)
        {
            const Math::float2 p = grid.center - grid.along * (grid.halfLength + metres);
            vessels.PlaceVessel(mine.get(), Math::float3(p.x, -physics::VesselSettings{}.draft, p.y), yaw);
            frame();
        };
        before(70.0f);
        hand.throttle = 1.0f;
        until([&]() { return ahead(mine.get()) > -grid.halfLength - 25.0f; }, 30.0f);
        const float way = hullOf(mine.get()).speed;
        close();
        bool through = false;
        const bool passed = until([&]() { through = through || std::fabs(ahead(mine.get())) < 5.0f; return race.GetPhase() != game::Race::Phase::Free || ahead(mine.get()) > grid.halfLength + 5.0f; }, 30.0f);
        Check(way > 5.0f && passed && through && race.GetPhase() == game::Race::Phase::Free,
              "the results closed 25 m before the zone at " + std::to_string(way) + " m/s: the boat runs through it, no race begins");
        until([&]() { return ahead(mine.get()) > grid.halfLength + 20.0f; }, 10.0f);
        before(20.0f);
        Check(until(phaseIs(game::Race::Phase::Starting), 20.0f), "out of it and driven in again: a race begins");
        hand = physics::VesselInput{};
        vessels.SetHelm(nullptr);
        for (int i = 0; i < 3; ++i) { frame(); }
        Check(race.GetPhase() == game::Race::Phase::Free && made.empty(), "called off with the helm");
        before(200.0f); // a helm taken in the zone starts a race
        vessels.SetHelm(mine.get());
        frame();
    }

    // The arm: by the distance alone a player lying on the course catches the one that goes by.
    game::ChaseRuleRef().keepUp = 0.0f;
    start(2);
    Check(until(phaseIs(game::Race::Phase::Finished), 180.0f) && race.PlayerResult().finished, "the arm: without the rule of keeping up lying still catches it as it goes by");
    game::ChaseRuleRef() = game::ChaseRule{};
    close();

    // ---- lost: what the race's rule does with a runaway the player holds ----
    game::ChaseRuleRef().seconds = 60.0f; // not caught meanwhile: race.resetSeconds is 8
    game::ChaseRuleRef().lead = 0.5f;
    start(1);
    until([&]() { return race.GetPhase() == game::Race::Phase::Racing && chase()["at"][0].get<float>() > 60.0f; }, 60.0f);
    for (int i = 0; i < 360; ++i) { frame(); } // past the race's first seconds, when nobody is lost yet
    const auto pin = [&](const Math::float3& runnerPlace, const Math::float3& minePlace, float seconds)
    {
        for (float t = 0.0f; t < seconds; t += kDt)
        {
            if (race.GetPhase() != game::Race::Phase::Racing) { return; }
            vessels.PlaceVessel(made[0].get(), runnerPlace, 0.0f);
            vessels.PlaceVessel(mine.get(), minePlace, 0.0f);
            frame();
        }
    };
    const float draft = -physics::VesselSettings{}.draft;
    const Math::float3 aground(-10.0f, draft, 10.0f); // the middle of the course: 90 m off the line
    pin(aground, aground + Math::float3(12.0f, 0.0f, 0.0f), 12.0f);
    Json now = chase();
    Check(now["resets"] == 0 && now["held"].get<float>() > 11.0f && now["lost"].get<float>() > 8.0f, "held against the chaser for 12 s it is not put back on its line: " + now.dump());
    for (int i = 0; i < 6 && chase()["resets"] == 0; ++i) { pin(aground, Math::float3(-400.0f, draft, -400.0f), 0.5f * kDt); } // a frame at a time: `at` is where it was put
    now = chase();
    Check(now["resets"] == 1 && now["held"].get<float>() == 0.0f, "the chaser gone, it is: " + now.dump());
    // The very place it was put on, the chaser lying there: it waits.
    const Math::float3 spot(now["at"][0].get<float>(), draft, now["at"][1].get<float>());
    pin(aground, spot, 12.0f);
    now = chase();
    Check(std::fabs(std::hypot(spot.x, spot.z) - kRadius) < 15.0f, "back on the course: " + now.dump());
    Check(now["resets"] == 1 && now["lost"].get<float>() > 8.0f && now["distance"].get<float>() > game::ChaseRuleRef().range, "never put onto the chaser: " + now.dump());
    pin(aground, Math::float3(-400.0f, draft, -400.0f), 0.1f);
    Check(chase()["resets"] == 2, "the place free again, it is put there: " + chase().dump());

    // ---- called off: the helm left; a boat that could not be made ----
    vessels.SetHelm(nullptr);
    for (int i = 0; i < 3; ++i) { frame(); }
    Check(race.GetPhase() == game::Race::Phase::Free && !race.Chasing() && made.empty() && jobs.GetState() == game::JobSystem::State::Taken && race.NextGridArmed(),
          "the helm left: the chase is off, its boat goes, the job is still taken");
    vessels.SetHelm(mine.get());
    frame();
    make = false;
    race.RequestStart();
    until([&]() { return race.GetPhase() == game::Race::Phase::Starting; }, 1.0f);
    Check(until(phaseIs(game::Race::Phase::Free), 7.0f) && jobs.GetState() == game::JobSystem::State::Taken, "no boat for it: no chase of nobody, the job is still taken");
    jobs.End();
    race.End(vessels);
    profiles.End();
    made.clear();
    mine.reset();
    world.SetWater(nullptr);
}

void TestTheBuildsPythonAndItsJob()
{
    // The editor's build (docs/architecture_review_plan.md M11): the first python.exe on the PATH was taken whatever it
    // was -- often the Microsoft Store's stub, which opens the Store -- and the job's setup was never looked at: without
    // KILL_ON_JOB_CLOSE the build's tree outlives the editor. The choice, the flag asked of the job itself, and the owner
    // killed: this binary as the editor (--job-parent), killed by its PID -- its child must go with it.
    const std::wstring stub = L"C:\\Users\\x\\AppData\\Local\\Microsoft\\WindowsApps\\python.exe";
    const std::wstring real = L"C:\\Python312\\python.exe";
    const bool chosen = dist::ChoosePython({ stub, real }) == real && dist::ChoosePython({ stub }).empty() &&
                        dist::ChoosePython({ real, stub }) == real && dist::ChoosePython({ L"C:/Users/y/AppData/Local/Microsoft/"
                                                                                           L"WindowsApps/python.exe" }).empty();
    std::string why;
    HANDLE job = static_cast<HANDLE>(dist::CreateBuildJobObject(why));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    const bool killOnClose = job &&
        ::QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) &&
        (limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0;
    if (job) { ::CloseHandle(job); }

    namespace fs = std::filesystem;
    const fs::path pidFile = fs::temp_directory_path() / ("tc_review_jobparent_" + std::to_string(::GetCurrentProcessId()) + ".txt");
    std::error_code ec;
    fs::remove(pidFile, ec);
    wchar_t self[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(self) + L"\" --job-parent \"" + pidFile.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION parent{};
    std::string childOutcome = "the stand-in parent did not start";
    bool childGone = false;
    if (::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &parent))
    {
        DWORD childPid = 0;
        for (int i = 0; i < 100 && childPid == 0; ++i)
        {
            std::ifstream in(pidFile);
            in >> childPid;
            if (childPid == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
        }
        HANDLE child = childPid ? ::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, childPid) : nullptr;
        ::TerminateProcess(parent.hProcess, 9); // the editor killed from outside: no shutdown path runs
        ::WaitForSingleObject(parent.hProcess, 5000);
        if (!child)
        {
            childOutcome = "no child appeared (pid " + std::to_string(childPid) + ")";
        }
        else
        {
            childGone = ::WaitForSingleObject(child, 5000) == WAIT_OBJECT_0;
            childOutcome = childGone ? "the child ended with it" : "the child OUTLIVED it";
            if (!childGone) { ::TerminateProcess(child, 9); }
            ::CloseHandle(child);
        }
        ::CloseHandle(parent.hThread);
        ::CloseHandle(parent.hProcess);
    }
    fs::remove(pidFile, ec);
    Check(chosen && killOnClose && childGone, std::string("the build's python skips the Store's stub (") + (chosen ? "yes" : "NO") +
          "), its job ends its processes with it (KILL_ON_JOB_CLOSE " + (killOnClose ? "set" : "NOT SET: " + why) +
          "), and the editor killed takes the build with it: " + childOutcome);
}

void TestTheModelServersEndpointAnswerAndStop()
{
    // The model server's client (docs/architecture_review_plan.md M10): a port that did not parse became 8080, the host
    // went on llama-server's command line as written, an answer grew without a bound, and Stop ended whatever listened on
    // the endpoint's port in THIS machine's table -- another program, or, for an endpoint on another machine, a local
    // copy of the very server.
    std::string host, error, warning, none;
    int port = 0;
    const bool parse = !llmclient::ParseEndpoint("127.0.0.1:abc", host, port, error) &&
                       !llmclient::ParseEndpoint("127.0.0.1", host, port, error) &&
                       !llmclient::ParseEndpoint("127.0.0.1:70000", host, port, error) &&
                       !llmclient::ParseEndpoint("127.0.0.1 --mlock:8127", host, port, error) &&
                       llmclient::ParseEndpoint("0.0.0.0:8127", host, port, error, &warning) && port == 8127 && !warning.empty() &&
                       llmclient::ParseEndpoint("127.0.0.1:8127", host, port, error, &none) && none.empty();
    Check(parse, "an endpoint's port must parse, its host must be a host, and 0.0.0.0 comes with a warning");

    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("tc_review_llm_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path listen = dir / "listen.py";
    const fs::path serve = dir / "serve.py";
    {
        std::ofstream out(listen, std::ios::binary | std::ios::trunc);
        out << "import socket, sys, time\n"
               "s = socket.socket()\n"
               "s.bind(('127.0.0.1', int(sys.argv[1])))\n"
               "s.listen(1)\n"
               "time.sleep(120)\n";
    }
    {
        std::ofstream out(serve, std::ios::binary | std::ios::trunc);
        out << "import socket, sys\n"
               "s = socket.socket()\n"
               "s.bind(('127.0.0.1', int(sys.argv[1])))\n"
               "s.listen(1)\n"
               "c, a = s.accept()\n"
               "d = b''\n"
               "while b'\\r\\n\\r\\n' not in d:\n"
               "    d += c.recv(65536)\n"
               "n = int(sys.argv[2])\n"
               "c.sendall(b'HTTP/1.1 200 OK\\r\\nContent-Length: ' + str(n).encode() + b'\\r\\nConnection: close\\r\\n\\r\\n')\n"
               "k = b'x' * 1048576\n"
               "try:\n"
               "    for i in range(n // 1048576):\n"
               "        c.sendall(k)\n"
               "except Exception:\n"
               "    pass\n"
               "c.close()\n";
    }

    // The Stop arms' listeners first, on ports the answer's server has not used (its connection's TIME_WAIT kept one).
    PythonStandIn other, twin;
    const int otherPort = StartListening(other, listen, "");
    const int twinPort = StartListening(twin, listen, "");

    // An answer past the limit: cut, an error, not 18 MB in memory.
    PythonStandIn server;
    const int serverPort = StartListening(server, serve, std::to_string(llmclient::kMaxResponseBytes + (2u << 20)));
    std::string body = "no server came up";
    bool cut = false;
    if (serverPort != 0)
    {
        const llmclient::Response r = llmclient::Get("127.0.0.1:" + std::to_string(serverPort), "/", 60);
        cut = !r.ok && r.error.find("longer than") != std::string::npos && r.body.size() <= llmclient::kMaxResponseBytes;
        body = (r.ok ? "read " : "refused ") + std::to_string(r.body.size()) + " bytes: " + r.error;
    }

    // Stop against a listener that is not the server, and against a remote endpoint whose port a local copy of the
    // "server" holds: each refused, each alive.
    std::string otherError, twinError;
    if (otherPort == 0 || twinPort == 0)
    {
        otherError = twinError = "no listener came up (ports " + std::to_string(otherPort) + ", " + std::to_string(twinPort) + ")";
    }
    bool otherKept = false, twinKept = false;
    if (otherPort != 0 && twinPort != 0)
    {
        const bool otherStopped = llmclient::StopListener("127.0.0.1:" + std::to_string(otherPort),
                                                          "D:/llm_models/llama.cpp/llama-server.exe", otherError);
        const bool twinStopped = llmclient::StopListener("10.0.0.5:" + std::to_string(twinPort), twin.Image(), twinError);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        otherKept = !otherStopped && other.Alive();
        twinKept = !twinStopped && twin.Alive();
    }
    fs::remove_all(dir, ec);
    Check(cut && otherKept && twinKept, "the model client holds its answer to 16 MB and Stop ends only the server here: "
          "an 18 MB answer -> " + body + " || Stop on another program's port -> " + (otherKept ? "refused, alive: " :
          "STOPPED ") + otherError + " || Stop on 10.0.0.5 with the server's twin listening here -> " +
          (twinKept ? "refused, alive: " : "STOPPED ") + twinError);
}

void TestModelRepliesOfAnyShape()
{
    llmreply::Completion reply;
    Check(llmreply::Read(
              R"({"content":"hi","timings":{"prompt_n":120,"predicted_per_second":31.5},"stop_type":"limit"})", reply),
          "a reply as llama-server sends it is read");
    Check(reply.content == "hi" && reply.promptTokens == 120 && Near(reply.tokensPerSecond, 31.5f) && reply.truncated,
          "its content, its prompt size, its rate and its verdict");

    Check(llmreply::Read(R"({"content":"x","tokens_evaluated":77,"timings":"soon"})", reply) && reply.promptTokens == 77 &&
              reply.tokensPerSecond == 0.0f && !reply.truncated,
          "timings that are no object are skipped; the older spelling of the prompt size is read");
    Check(llmreply::Read(R"({"content":"","timings":{"prompt_n":"many","predicted_per_second":null}})", reply) &&
              reply.promptTokens == 0 && reply.tokensPerSecond == 0.0f,
          "numbers of another type read as not said");

    // Each of these threw on the worker's thread: contains("content") was the whole check before get<std::string>().
    for (const char* body : { R"({"content":5})", R"({"content":null})", R"({"content":["a","b"]})", R"({"answer":"x"})",
                              R"(["content"])", R"("content")", "42", "", "<html>502 Bad Gateway</html>" })
    {
        Check(!llmreply::Read(body, reply), std::string("a reply of another shape is refused, not thrown at: ") + body);
    }
    Check(llmreply::PromptTokens(R"({"timings":{"prompt_n":9}})") == 9 && llmreply::PromptTokens("[1,2]") == 0 &&
              llmreply::PromptTokens("not json") == 0 && llmreply::PromptTokens(R"({"timings":[1]})") == 0,
          "the warmup's reader: the number, or nothing");
}

void TestTheModelReadsOnlyTheSearchRootsAndACostlyPatternIsAnAnswer()
{
    // `read` and `ls` reached the whole repository -- .git, the person's settings -- while grep walks five roots; and
    // regex_search's own throw on a pattern that backtracks without end (MSVC: error_complexity / error_stack) left the
    // editor's frame (docs/architecture_review_plan.md M9).
    std::string gitRead, rootList, goodRead;
    reposearch::RunRequestedTools("TOOL: read .git/config 1 3", {}, gitRead);
    reposearch::RunRequestedTools("TOOL: ls .", {}, rootList);
    reposearch::RunRequestedTools("TOOL: read tools/intent_regression.vcxproj 1 2", {}, goodRead);
    const bool gitRefused = gitRead.find("is not under") != std::string::npos && gitRead.find("lines 1-") == std::string::npos;
    const bool rootsOnly = rootList.find("sources/") != std::string::npos && rootList.find(".git") == std::string::npos;
    std::string report;

    // A docs/ folder of its own in a temp directory made the current one for the grep (it walks the roots from there).
    namespace fs = std::filesystem;
    const fs::path repo = fs::current_path();
    const fs::path dir = fs::temp_directory_path() / ("tc_review_regex_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "docs", ec);
    {
        std::ofstream out(dir / "docs" / "long.md", std::ios::binary | std::ios::trunc);
        out << std::string(30000, 'a') << "!\n";
    }
    std::string threw;
    report.clear();
    bool ran = false;
    fs::current_path(dir, ec);
    try
    {
        ran = reposearch::RunRequestedTools("TOOL: grep (a+)+$", {}, report);
    }
    catch (const std::exception& e)
    {
        threw = e.what();
    }
    fs::current_path(repo, ec);
    fs::remove_all(dir, ec);
    const bool costlyAnswered = threw.empty() && ran && report.find("too costly") != std::string::npos;
    Check(gitRefused && rootsOnly && costlyAnswered,
          "the model reads the search roots alone, and a costly pattern is an answer: read .git/config -> " +
          gitRead.substr(0, 120) + " || ls . -> " + rootList.substr(0, 80) + " || grep (a+)+$ over 30000 characters -> " +
          (threw.empty() ? report.substr(0, 160) : "threw " + threw));
    Check(goodRead.find("lines 1-2 of ") != std::string::npos, "a file under a root still reads: " + goodRead.substr(0, 160));
}

void TestAToolPathCannotLeaveTheRepository()
{
    // The check compared TEXT -- "does the path begin with the repository's" -- and a folder beside the repository
    // whose name begins with the repository's own passed: test_cube_backups, every worktree test_cube_<name>. The
    // sibling below need not exist: refused is "not a path inside this repository"; let through, it read "no such file".
    const std::string name = std::filesystem::current_path().filename().string();
    const std::string outside[] = {
        "../" + name + "_backups/notes.txt",
        "../" + name + "_/x",
        "sources/../../" + name + "x/y.cpp",
        "..",
        "../",
        "C:/Windows/win.ini",
    };
    for (const std::string& path : outside)
    {
        std::string report;
        Check(reposearch::RunRequestedTools("TOOL: read " + path + " 1 5", {}, report), "a read line runs: " + path);
        Check(report.find("is not a path inside this repository") != std::string::npos,
              "a read outside the repository is refused: " + path + " -- " + report.substr(0, 160));
        std::string listed;
        Check(reposearch::RunRequestedTools("TOOL: ls " + path, {}, listed), "an ls line runs: " + path);
        Check(listed.find("is not a path inside this repository") != std::string::npos,
              "an ls outside the repository is refused: " + path + " -- " + listed.substr(0, 160));
    }
    // And what is inside still is, however it is spelled.
    for (const char* path : { "tools/intent_regression.vcxproj", "sources/../tools/intent_regression.vcxproj",
                              "./tools/intent_regression.vcxproj" })
    {
        std::string report;
        Check(reposearch::RunRequestedTools(std::string("TOOL: read ") + path + " 1 3", {}, report),
              "a read inside runs");
        Check(report.find("is not a path inside") == std::string::npos && report.find("lines 1-3 of ") != std::string::npos,
              std::string("a path inside the repository is read: ") + path + " -- " + report.substr(0, 160));
    }
}

void TestAMaterialOfTheWrongTypeIsAnErrorNotACrash()
{
    // The startup scan reads every file of data/materials; "alphaCutoff": "0.5" in any one of them threw with nothing to
    // catch it. A temp folder of three: the two bad ones are named in the log and left out, the good one loads.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("tc_review_materials_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const auto write = [&dir](const char* file, const char* text)
    {
        std::ofstream out(dir / file, std::ios::binary | std::ios::trunc);
        out << text;
    };
    write("probe_good.json", R"({"albedo": "a.dds", "alphaTest": true, "alphaCutoff": 0.3, "tint": [1, 0.5, 0.25, 1]})");
    write("probe_cutoff.json", R"({"albedo": "a.dds", "alphaCutoff": "0.5"})");
    write("probe_tint.json", R"({"albedo": "a.dds", "tint": [1, "x", 0, 1]})");

    bool threw = false;
    try
    {
        MaterialDataManager one;
        Check(!one.LoadPresetFromFile((dir / "probe_cutoff.json").wstring(), "probe_cutoff") && !one.HasPreset("probe_cutoff"),
              "a number written as a string: the material is refused");
        Check(!one.LoadPresetFromFile((dir / "probe_tint.json").wstring(), "probe_tint") && !one.HasPreset("probe_tint"),
              "a string inside a colour: the material is refused");
        Check(one.LoadPresetFromFile((dir / "probe_good.json").wstring(), "probe_good"), "a good material loads");
        const MaterialPreset* good = one.FindPreset("probe_good");
        Check(good && good->alphaTest && Near(good->alphaCutoff, 0.3f) && good->hasParams, "with its numbers");

        MaterialDataManager scan;
        Check(scan.LoadPresetsFromDirectory(dir.wstring()), "the scan of a folder with two bad files still loads");
        Check(scan.HasPreset("probe_good") && !scan.HasPreset("probe_cutoff") && !scan.HasPreset("probe_tint"),
              "the good one is there, the two bad ones are left out");
    }
    catch (const Json::exception&)
    {
        threw = true;
    }
    fs::remove_all(dir, ec);
    Check(!threw, "a material's field of the wrong type does not throw out of the loader");
}

void TestAMaterialMapNamedInCyrillicKeepsItsName()
{
    // The material's map paths were widened byte by byte (std::wstring(s.begin(), s.end())): every non-ASCII path named
    // another file (docs/architecture_review_plan.md M8). A material in a temp folder whose albedo is named in Cyrillic:
    // its path is the UTF-8 decoded, character for character.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("tc_review_utf8_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string albedo = "textures/\xd0\xbf\xd0\xb5\xd1\x81\xd0\xbe\xd0\xba.dds"; // "песок" in UTF-8
    {
        std::ofstream out(dir / "cyrillic.json", std::ios::binary | std::ios::trunc);
        out << "{\"albedo\": \"" << albedo << "\"}";
    }
    MaterialDataManager manager;
    const bool loaded = manager.LoadPresetFromFile((dir / "cyrillic.json").wstring(), "cyrillic");
    const MaterialPreset* preset = manager.FindPreset("cyrillic");
    fs::remove_all(dir, ec);
    const std::wstring expected = L"textures/\x043f\x0435\x0441\x043e\x043a.dds";
    Check(loaded && preset && preset->albedoPath == expected && vfs::Widen(albedo) == expected,
          "a map named in Cyrillic keeps its name: " + (preset ? vfs::Narrow(preset->albedoPath) + " (" +
          std::to_string(preset->albedoPath.size()) + " characters, 15 expected)" : std::string("no material")));
}

void TestAMeshBinThatLiesIsAnErrorNotACrash()
{
    // A .mesh.bin's counts sized its vectors and its indices were trusted (docs/architecture_review_plan.md M5). Two copies
    // of models/box in a temp folder: a vertex count of 2^32 - 1 (223 GB of vertices: bad_alloc before the check) and an
    // index one past the vertices (read as whole before it) -- each refused, the reason named. The original reads.
    namespace fs = std::filesystem;
    const std::string source = "models/box/box.mesh.bin";
    std::ifstream in(source, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    uint32_t vertexCount = 0;
    if (bytes.size() >= 32) { std::memcpy(&vertexCount, bytes.data() + 24, sizeof(vertexCount)); }
    const size_t firstIndex = 32 + static_cast<size_t>(vertexCount) * sizeof(VertexPNTUV) + 12; // LOD0: ic, sc, error
    Check(bytes.size() > firstIndex + 4 && vertexCount > 0, "the source mesh binary: " + source);
    if (bytes.size() <= firstIndex + 4 || vertexCount == 0) { return; }

    const fs::path dir = fs::temp_directory_path() / ("tc_review_meshbin_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const auto write = [&dir](const char* file, std::vector<char> data) -> std::string
    {
        std::ofstream out(dir / file, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        return (dir / file).generic_string();
    };
    std::vector<char> hugeCount = bytes;
    const uint32_t most = 0xFFFFFFFFu;
    std::memcpy(hugeCount.data() + 24, &most, sizeof(most));
    std::vector<char> pastIndex = bytes;
    std::memcpy(pastIndex.data() + firstIndex, &vertexCount, sizeof(vertexCount)); // one past the last vertex
    const std::string hugePath = write("huge_count.mesh.bin", hugeCount);
    const std::string pastPath = write("past_index.mesh.bin", pastIndex);

    // Each read: read (true), refused (false and why), or thrown (what the reader threw -- the allocation of a count).
    struct Outcome { bool read = false; std::string why; std::string threw; };
    const auto describe = [](const std::string& path, uint32_t* vertices)
    {
        Outcome o;
        try
        {
            MeshManager::BinaryInfo info;
            o.read = MeshManager::DescribeMeshBinary(path, info, &o.why);
            if (vertices) { *vertices = info.vertexCount; }
        }
        catch (const std::bad_alloc&) { o.threw = "bad_alloc"; }
        catch (const std::length_error&) { o.threw = "length_error"; }
        return o;
    };
    const auto say = [](const Outcome& o)
    {
        return !o.threw.empty() ? "threw " + o.threw : o.read ? std::string("read as whole") : "refused: " + o.why;
    };
    uint32_t originalVertices = 0;
    const Outcome original = describe(source, &originalVertices);
    const Outcome huge = describe(hugePath, nullptr);
    const Outcome past = describe(pastPath, nullptr);
    fs::remove_all(dir, ec);
    Check(original.read && originalVertices == vertexCount, "the original reads: " + say(original));
    const bool hugeRefused = huge.threw.empty() && !huge.read && huge.why.find("damaged") != std::string::npos &&
                             huge.why.find("vertices") != std::string::npos;
    const bool pastRefused = past.threw.empty() && !past.read && past.why.find("past the") != std::string::npos;
    Check(hugeRefused && pastRefused, "a damaged mesh binary is refused with its reason, neither thrown nor read: a vertex "
          "count of 2^32 - 1 -> " + say(huge) + "; an index past the vertices -> " + say(past));
}

void TestParticleFieldsOfAnotherTypeAreLeftAlone()
{
    // A particle preset or a level's emitter is a file a person edits: a field of another type threw out of the level load
    // (value(), get<float>()), and maxParticles had no ceiling (docs/architecture_review_plan.md M6). A preset in a temp
    // folder and the object's overrides: every bad field leaves what was there, the good ones are read, the count is held.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("tc_review_particles_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    {
        std::ofstream out(dir / "bad.json", std::ios::binary | std::ios::trunc);
        out << R"({"maxParticles": 100000000, "spawnRate": "fast", "lifetime": [1, "x"], "speed": [2, 3],
                   "coneDir": [0, "up", 1], "texture": 5, "additive": 1, "seed": 7.0, "flipCols": 4,
                   "colorKeys": [[1, 1, "a", 1], [0.5, 0.25, 0.125, 1]]})";
    }
    const vfx::EmitterDesc defaults;
    vfx::EmitterDesc d;
    bool threw = false;
    std::string what;
    try
    {
        d = vfx::ResolveEmitterDesc(Json{ { "preset", (dir / "bad.json").generic_string() },
                                          { "overrides", Json{ { "drag", "x" }, { "gravity", 4.0 } } } });
    }
    catch (const Json::exception& e)
    {
        threw = true;
        what = e.what();
    }
    fs::remove_all(dir, ec);
    Check(!threw, "a particle field of another type does not throw out of the reader: " + what);
    Check(d.maxParticles == vfx::kMaxParticlesPerEmitter, "maxParticles 10^8 is held to the ceiling: " + std::to_string(d.maxParticles));
    Check(d.spawnRate == defaults.spawnRate && d.lifetimeMin == defaults.lifetimeMin && d.lifetimeMax == defaults.lifetimeMax &&
          d.coneDir.y == defaults.coneDir.y && d.texture == defaults.texture && d.additive == defaults.additive &&
          d.colorKeys[0].z == defaults.colorKeys[0].z && d.drag == defaults.drag,
          "a field of another type, or a range with a string in it, leaves what was there");
    Check(d.speedMin == 2.0f && d.speedMax == 3.0f && d.seed == 7u && d.flipbookCols == 4u && Near(d.colorKeys[1].x, 0.5f) &&
          d.gravity == 4.0f, "the good fields are read (a count written as 7.0 too)");
}

void TestAFontTgaIsSizedByItsBytesNotItsHeader()
{
    // The font atlas's TGA header sized the pixel buffer: 65535 x 65535 on an 18-byte file allocated 4.3 GB
    // (docs/architecture_review_plan.md M7). Four files in a temp folder: that one, a side of 0, a file shorter than its
    // header says -- each refused with nothing allocated -- and a whole 4 x 4 one, read with its bytes, rows top to bottom.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("tc_review_tga_" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const auto tga = [&dir](const char* name, int w, int h, size_t dataBytes) -> std::wstring
    {
        std::vector<uint8_t> bytes(18 + dataBytes, 0);
        bytes[2] = 3;   // uncompressed grey
        bytes[12] = static_cast<uint8_t>(w & 0xFF); bytes[13] = static_cast<uint8_t>(w >> 8);
        bytes[14] = static_cast<uint8_t>(h & 0xFF); bytes[15] = static_cast<uint8_t>(h >> 8);
        bytes[16] = 8;  // bits a pixel
        for (size_t i = 0; i < dataBytes; ++i) { bytes[18 + i] = static_cast<uint8_t>(i); }
        std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return (dir / name).wstring();
    };
    struct Case { const char* what; std::wstring path; };
    const Case refused[] = {
        { "65535 x 65535 on an 18-byte file", tga("huge.tga", 65535, 65535, 0) },
        { "a side of 0", tga("zero.tga", 0, 16, 0) },
        { "4 x 4 with 10 bytes after the header", tga("short.tga", 4, 4, 10) },
    };
    const std::wstring good = tga("good.tga", 4, 4, 16);
    // One at a time, each checked before the next is read: on the code before M7 the side of 0 read out[0] of an empty
    // vector (a Debug assert), so the 4.3 GB case must report first.
    for (const Case& c : refused)
    {
        int w = -1, h = -1;
        std::vector<uint8_t> pixels;
        std::string what;
        bool read = false;
        try { read = LoadFontTga8(c.path, w, h, pixels); }
        catch (const std::bad_alloc&) { what = "threw bad_alloc"; }
        if (what.empty()) { what = read ? "read" : "refused"; }
        what += ", " + std::to_string(pixels.capacity()) + " bytes held";
        if (read || pixels.capacity() >= (1u << 20)) { fs::remove_all(dir, ec); }
        Check(!read && pixels.capacity() < (1u << 20),
              std::string("a font TGA whose header lies is refused with nothing allocated: ") + c.what + " -> " + what);
    }
    int w = 0, h = 0;
    std::vector<uint8_t> pixels;
    const bool goodRead = LoadFontTga8(good, w, h, pixels);
    fs::remove_all(dir, ec);
    // TGA rows are stored bottom to top: the file's last row (bytes 12..15) is the image's first.
    Check(goodRead && w == 4 && h == 4 && pixels.size() == 16 && pixels[0] == 12 && pixels[3] == 15 && pixels[12] == 0 &&
          pixels[15] == 3, "a whole 4 x 4 TGA is read with its bytes");
}

void TestModelSettingsRoundTrip()
{
    // Off unless somebody turns it on: since Claude Code drives the editor over MCP the local
    // model is the second way in, and sixteen gigabytes of video memory is not a default.
    Check(!LlmIntentSettings{}.enabled, "the local model ships switched off");

    LlmIntentSettings settings;
    // Switched ON here, explicitly: what follows is about a missing FILE, and a source that is
    // switched off says so before it ever looks for one.
    settings.enabled = true;
    settings.modelPath = "D:/llm_models/model.gguf";
    settings.serverExe = "D:/llm_models/llama.cpp/llama-server.exe";
    settings.endpoint = "127.0.0.1:9999";
    settings.gpuLayers = 42;

    Json levelEditor;
    levelEditor["intentModel"] = LlmIntentSource::SaveSettings(settings);
    const LlmIntentSettings loaded = LlmIntentSource::LoadSettings(levelEditor);
    Check(loaded.modelPath == settings.modelPath && loaded.endpoint == settings.endpoint &&
        loaded.gpuLayers == settings.gpuLayers, "model settings round-trip through JSON");

    // No model configured is not an error state -- it is the state the editor ships in,
    // and the source must say so in a sentence rather than look broken (E8).
    LlmIntentSource empty{ LlmIntentSettings{} };
    Check(!empty.Available(), "an unconfigured model source is unavailable");
    Check(!empty.UnavailableReason().empty(), "and explains why in one line");

    LlmIntentSettings missing = settings;
    missing.modelPath = "D:/nope/does_not_exist.gguf";
    LlmIntentSource absent{ missing };
    Check(!absent.Available(), "a missing model file is unavailable");
    Check(absent.UnavailableReason().find("not found") != std::string::npos,
        "and names the file it could not find");
}






// ------------------------------------------------- align / distribute / snap

EditorSceneDocument MakeScatteredDocument()
{
    EditorSceneDocument document;
    document.Objects().push_back(MakeMesh(1, "A", "models/coconut_palm/coconut_palm.mesh.json", { 0.0f, 1.0f, 0.0f }));
    document.Objects().push_back(MakeMesh(2, "B", "models/coconut_palm/coconut_palm.mesh.json", { 4.3f, 5.0f, 0.0f }));
    document.Objects().push_back(MakeMesh(3, "C", "models/coconut_palm/coconut_palm.mesh.json", { 10.0f, 3.0f, 0.0f }));
    // D's height is deliberately OFF a 1 m grid: with an integer height, "snap did not
    // touch y" would pass whether or not snap touched y, which is a test that proves
    // nothing and passed a deliberately broken build until this line changed.
    document.Objects().push_back(MakeMesh(4, "D", "models/coconut_palm/coconut_palm.mesh.json", { 1.4f, 9.4f, 2.6f }));
    return document;
}

void TestAlignSharesOneAxisOnly(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string status;

    EditorIntent intent = MakeActionIntent("align", Json{ { "axis", "y" }, { "to", "max" } });
    intent.target.filter.push_back("coconut_palm");
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "align previews: " + preview.problem);
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);

    for (const EditorObject& object : ctx.document.Objects())
    {
        Check(Near(object.transform.position.y, 9.4f), "every object took the highest y");
    }
    // The point of naming an axis is that the other two are LEFT ALONE. An align that
    // quietly moved x as well would look right in a screenshot and be wrong in the level.
    Check(Near(ctx.document.Find({ 3 })->transform.position.x, 10.0f), "x was not touched");
    Check(Near(ctx.document.Find({ 4 })->transform.position.z, 2.6f), "z was not touched");
    Check(stack.HistorySize() == 1, "one history entry");

    stack.Undo(ctx);
    Check(Near(ctx.document.Find({ 1 })->transform.position.y, 1.0f), "undo restores heights");

    // Re-running when they already agree must not stack a no-op entry that a later undo
    // has to walk past.
    const EditorIntentPreview again = BuildIntentPreview(actionCtx, intent);
    ExecuteIntent(actionCtx, stack, again, status);
    const std::size_t before = stack.HistorySize();
    std::string repeatStatus;
    const EditorIntentPreview repeat = BuildIntentPreview(actionCtx, intent);
    ExecuteIntent(actionCtx, stack, repeat, repeatStatus);
    Check(stack.HistorySize() == before, "aligning what is already aligned adds no entry");
    Check(repeatStatus.find("already") != std::string::npos, "and says so: " + repeatStatus);
}

void TestDistributeOrdersBeforeSpacing(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string status;

    EditorIntent intent = MakeActionIntent("distribute", Json{ { "axis", "x" } });
    intent.target.filter.push_back("coconut_palm");
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "distribute previews: " + preview.problem);
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);

    // Sorted along the axis first: A(0) D(1.4) B(4.3) C(10) -> evenly between 0 and 10.
    // Distributing in SELECTION order would have shuffled them past each other, which is
    // never what "space them evenly" means.
    Check(Near(ctx.document.Find({ 1 })->transform.position.x, 0.0f), "the first end stayed");
    Check(Near(ctx.document.Find({ 3 })->transform.position.x, 10.0f), "the last end stayed");
    Check(Near(ctx.document.Find({ 4 })->transform.position.x, 10.0f / 3.0f),
        "the second-lowest landed on the first third");
    Check(Near(ctx.document.Find({ 2 })->transform.position.x, 20.0f / 3.0f),
        "and the next on the second third");

    stack.Undo(ctx);
    Check(Near(ctx.document.Find({ 2 })->transform.position.x, 4.3f), "undo restores");

    // Two objects are evenly spaced whatever the spacing, so there is nothing to do.
    EditorIntent pair = MakeActionIntent("distribute", Json{ { "axis", "x" } });
    pair.target.scope = EditorIntentScope::Selected;
    ctx.selection.Clear();
    ctx.selection.Add({ 1 }, false);
    ctx.selection.Add({ 2 }, false);
    const EditorIntentPreview pairPreview = BuildIntentPreview(actionCtx, pair);
    std::string pairStatus;
    Check(!ExecuteIntent(actionCtx, stack, pairPreview, pairStatus),
        "distributing two objects is refused");
    ctx.selection.Clear();
}

void TestSnapLeavesHeightAloneByDefault(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string status;

    EditorIntent intent = MakeActionIntent("snap", Json{ { "grid", 1.0 } });
    intent.target.filter.push_back("coconut_palm");
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "snap previews: " + preview.problem);
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);

    Check(Near(ctx.document.Find({ 2 })->transform.position.x, 4.0f), "x rounded to the grid");
    Check(Near(ctx.document.Find({ 4 })->transform.position.z, 3.0f), "z rounded to the grid");
    // THE DEFAULT LEAVES HEIGHT ALONE, and that is a decision rather than an oversight:
    // rounding y on uneven ground lifts objects off it, undoing exactly what `bury` is for.
    Check(Near(ctx.document.Find({ 4 })->transform.position.y, 9.4f),
        "height was NOT snapped by default");
    stack.Undo(ctx);

    EditorIntent all = MakeActionIntent("snap", Json{ { "grid", 2.0 }, { "axes", "all" } });
    all.target.filter.push_back("coconut_palm");
    const EditorIntentPreview allPreview = BuildIntentPreview(actionCtx, all);
    Check(ExecuteIntent(actionCtx, stack, allPreview, status), status);
    Check(Near(ctx.document.Find({ 4 })->transform.position.y, 10.0f),
        "asking for 'all' does snap height");
    stack.Undo(ctx);

    // The declared enum is the contract: an axis nobody declared must not reach the action.
    const EditorActionDesc& snap = *EditorActionRegistry::Builtin().Find("snap");
    Json bad = Json{ { "axes", "diagonal" } };
    std::string error;
    Check(!ValidateParams(snap, bad, error), "an undeclared axis name is refused");
}

// -------------------------------------------------- isolate, frame, selectSimilar

void TestIsolateShowsAsWellAsHides(const EditorActionContext& actionCtx,
    GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;
    std::string status;

    // The case that makes isolate more than "hide everything except": one of the things to
    // isolate is ALREADY hidden, and hiding the others would leave an empty view.
    ctx.document.Find({ 1 })->enabled = false;

    const EditorIntent intent = grammar.Parse("isolate all coconut_palm", whyNot);
    Check(intent.kind == EditorIntentKind::Command && intent.action == "isolate", "isolate parses");
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "isolate previews: " + preview.problem);
    Check(preview.undoable, "and it is one undo entry");
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);

    Check(ctx.document.Find({ 1 })->enabled, "the hidden target was SHOWN, not left hidden");
    Check(ctx.document.Find({ 2 })->enabled, "the visible target stayed visible");
    Check(!ctx.document.Find({ 3 })->enabled, "the date palm was hidden");
    Check(!ctx.document.Find({ 4 })->enabled, "and so was the rock");
    Check(stack.HistorySize() == 1, "all of that is ONE history entry");

    stack.Undo(ctx);
    Check(!ctx.document.Find({ 1 })->enabled, "undo restored what was visible before");
    Check(ctx.document.Find({ 4 })->enabled, "including the rock");
    ctx.document.Find({ 1 })->enabled = true;
}

void TestFrameMovesTheCameraAndNothingElse(const EditorActionContext& actionCtx,
    GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;
    std::string status;

    const std::uint64_t versionBefore = ctx.document.ContentVersion();
    ctx.selection.Clear();
    ctx.selection.Add({ 4 }, false);

    const EditorIntent intent = grammar.Parse("frame all coconut_palm", whyNot);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "frame previews: " + preview.problem);
    Check(preview.viewOnly, "and is marked as a view change");
    Check(!preview.undoable, "a camera move is not undoable and must not claim to be");
    Check(!preview.answerOnly, "but it is not a question either");

    ExecuteIntent(actionCtx, stack, preview, status);
    Check(stack.HistorySize() == 0, "framing leaves no history entry");
    Check(ctx.document.ContentVersion() == versionBefore, "and does not dirty the document");
    // "Show me the palms" is a request to LOOK, not to select.
    Check(ctx.selection.Size() == 1 && ctx.selection.Ordered()[0].value == 4,
        "and it leaves the selection alone");
    ctx.selection.Clear();
}

void TestSelectSimilarReadsTheSelection(const EditorActionContext& actionCtx,
    GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;
    std::string status;

    // With nothing selected there is nothing to be similar TO, and saying so beats
    // selecting the whole level.
    ctx.selection.Clear();
    const EditorIntent intent = grammar.Parse("similar", whyNot);
    Check(intent.kind == EditorIntentKind::Command && intent.action == "selectSimilar",
        "selectSimilar parses from a bare verb");
    const EditorIntentPreview empty = BuildIntentPreview(actionCtx, intent);
    Check(!empty.executable && empty.problem.find("Select an object first") != std::string::npos,
        "with an empty selection it asks for one: " + empty.problem);

    // One coconut palm selected; the answer is BOTH coconut palms and neither of the others.
    ctx.selection.Clear();
    ctx.selection.Add({ 1 }, false);
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "with a selection it resolves: " + preview.problem);
    Check(preview.targets.size() == 2, "both coconut palms, and not the date palm");
    Check(!preview.undoable, "selecting is not undoable");
    // The filter came from the EDITOR, not from the phrase -- the model never sees the
    // selection, so this has to be worked out on this side.
    Check(preview.resolved.target.filter.size() == 1 &&
        preview.resolved.target.filter[0].find("coconut_palm") != std::string::npos,
        "the filter was derived from what was selected");

    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(ctx.selection.Size() == 2, "and the selection grew to both");
    Check(stack.HistorySize() == 0, "with no history entry");
    ctx.selection.Clear();
}

// ------------------------------------------------------------------- the note
//
// A refusal produces two things: the short answer the designer sees, and a note appended
// to a backlog for whoever extends the editor. The note's shape is a pure function, so it
// is checked here without a model in the room.

void TestRefusalWritesANoteForTheImplementer()
{
    EditorIntent refusal;
    refusal.kind = EditorIntentKind::NeedsApi;
    refusal.requested = "paint the palms red";
    refusal.proposed = "setBaseColor(objects, rgba)";
    refusal.whyExistingDontFit = "replace swaps the whole mesh; nothing changes only a colour";

    const std::string note = intentnotes::FormatNote(
        "\xd0\xbf\xd0\xbe\xd0\xba\xd1\x80\xd0\xb0\xd1\x81\xd1\x8c \xd0\xb2 \xd0\xba\xd1\x80\xd0\xb0\xd1\x81\xd0\xbd\xd1\x8b\xd0\xb9",
        refusal, "data/levels/atoll.json", "A colour override on the material instance would do it.",
        "2026-09-15 02:40");

    // Everything the implementer needs to judge it: what was asked, what was proposed, and
    // which existing actions were weighed. A note missing the rejection reasoning is a note
    // that cannot be told apart from a wrong refusal.
    Check(note.find("setBaseColor(objects, rgba)") != std::string::npos, "the note names the API");
    Check(note.find("paint the palms red") != std::string::npos, "and what was read");
    Check(note.find("replace swaps the whole mesh") != std::string::npos,
        "and why the existing actions were rejected");
    Check(note.find("data/levels/atoll.json") != std::string::npos, "and which level");
    Check(note.find("2026-09-15 02:40") != std::string::npos, "and when");
    Check(note.find("colour override on the material instance") != std::string::npos,
        "and the model's own prose");
    Check(note.rfind("\n---\n", 0) == 0, "entries are separated so they can be appended");

    // The REQUEST is the part worth keeping. If the prose never arrives the entry is still
    // written, because three entries asking for the same thing is the signal, not the prose.
    const std::string bare = intentnotes::FormatNote("test", refusal, {}, {}, "2026-01-01 00:00");
    Check(bare.find("setBaseColor") != std::string::npos,
        "a note is written even when the model produced no prose");

    // The prompt for the second request must invite a wrong-refusal admission, which is the
    // most useful thing it can say and the one a proposal-shaped prompt would suppress.
    const std::string prompt = intentnotes::BuildNotePrompt("test", refusal, "lvl", "- bury: ...");
    Check(prompt.find("could actually have covered this") != std::string::npos,
        "the note prompt asks the model to admit a wrong refusal");
    Check(prompt.find("Do not write JSON") != std::string::npos,
        "and to write prose, not another form");
}

// --------------------------------------------------- organising the whole level
//
// The no-filter guard is what stands between a vague sentence and six hundred deleted
// objects, and it must stay that for everything that destroys. But it also caught `group`,
// whose whole point is everything: refused, the model narrowed to the first filter it could
// name and "наведи порядок в аутлайнере" produced one group of coconut palms.

void TestOnlyOrganisingActionsMayTakeTheWholeLevel()
{
    const EditorActionDesc* group = EditorActionRegistry::Builtin().Find("group");
    Check(group && group->wholeLevelIsFine, "group may organise the whole level");

    // The ones that must NEVER be allowed to, named individually rather than by a rule --
    // a rule would be satisfied by whatever the flags happen to say.
    for (const char* id : { "delete", "move", "scale", "rotate", "thin", "replace", "bury" })
    {
        const EditorActionDesc* desc = EditorActionRegistry::Builtin().Find(id);
        Check(desc, std::string("action ") + id + " exists");
        Check(!desc->wholeLevelIsFine,
            std::string("'") + id + "' must never run on the whole level without a filter");
    }
}

// ------------------------------------------------------- scene queries from chat
//
// A query that quietly drops an argument it did not expect answers a question nobody asked
// and looks like it succeeded. Lived: `scene sceneSummary wind_test` returned the OPEN
// level's summary, the model had asked for it twice, saw the same numbers both times, and
// reported that the two levels were identical. The answer was true and the comparison was
// invented, which is the worst shape a wrong answer can take.

void TestAnUnwantedArgumentIsRefusedNotDropped(const EditorActionContext& actionCtx)
{
    const std::string plain = editorquery::AnswerChatLine(actionCtx, "sceneSummary");
    Check(plain.find("objects") != std::string::npos || plain.find("assets") != std::string::npos,
        "sceneSummary with no argument still answers");

    const std::string extra = editorquery::AnswerChatLine(actionCtx, "sceneSummary wind_test");
    Check(extra != plain,
        "a query handed an argument it does not take must not answer as though it were not "
        "there -- that is how one level got compared to itself");
    Check(extra.find("wind_test") != std::string::npos,
        "and the refusal repeats the argument, so the model can see what was ignored");
    Check(extra.find("read data/levels") != std::string::npos,
        "and points at the thing that would actually answer it");
}

// ------------------------------------------------------------- the grammar is a file
//
// A GBNF fault is not a bad rule that gets skipped -- llama.cpp refuses the WHOLE grammar
// and answers every request with HTTP 400 "failed to parse grammar", naming no line and no
// rule. So the editor goes silent, completely, and nothing on the screen says why.
//
// It happened twice within an hour while the grammar grew per-action parameters: once from
// an underscore in a rule name (the parser reads a name as [a-zA-Z0-9-] and stops dead at
// anything else), once from a rule that was deleted while something still referenced it.
// Both are checkable here, in a second, without a model or a server -- which is the whole
// argument for checking them here.

void TestGrammarIsWellFormed(const EditorSceneDocument& document, const AssetRegistry& assets)
{
    const intentschema::Vocabulary vocabulary = intentschema::BuildVocabulary(document, assets);
    const std::string gbnf = intentschema::BuildGbnf(vocabulary);

    // Names on the left of ::=, and every identifier on the right that is not inside a
    // string literal or a character class.
    std::vector<std::string> defined;
    std::vector<std::string> referenced;
    std::size_t lineStart = 0;
    while (lineStart < gbnf.size())
    {
        const std::size_t eol = gbnf.find('\n', lineStart);
        const std::string line = gbnf.substr(lineStart,
            eol == std::string::npos ? std::string::npos : eol - lineStart);
        lineStart = eol == std::string::npos ? gbnf.size() : eol + 1;

        const std::size_t arrow = line.find("::=");
        if (arrow == std::string::npos || line.find('#') == 0)
        {
            continue;
        }
        std::string name = line.substr(0, arrow);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
        {
            name.pop_back();
        }
        Check(!name.empty(), "a rule has a name");
        for (const char ch : name)
        {
            const bool legal = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-';
            Check(legal, "rule name '" + name + "' uses only [a-zA-Z0-9-]; llama.cpp's "
                "parser stops at anything else and then rejects the entire grammar");
        }
        Check(std::find(defined.begin(), defined.end(), name) == defined.end(),
            "rule '" + name + "' is defined once");
        defined.push_back(name);

        const std::string rhs = line.substr(arrow + 3);
        for (std::size_t at = 0; at < rhs.size(); ++at)
        {
            if (rhs[at] == '"')
            {
                ++at;
                while (at < rhs.size() && rhs[at] != '"')
                {
                    at += rhs[at] == '\\' ? 2 : 1;
                }
                continue;
            }
            if (rhs[at] == '[')
            {
                while (at < rhs.size() && rhs[at] != ']')
                {
                    at += rhs[at] == '\\' ? 2 : 1;
                }
                continue;
            }
            if (!std::isalpha(static_cast<unsigned char>(rhs[at])))
            {
                continue;
            }
            std::size_t end = at;
            while (end < rhs.size() &&
                (std::isalnum(static_cast<unsigned char>(rhs[end])) || rhs[end] == '-'))
            {
                ++end;
            }
            referenced.push_back(rhs.substr(at, end - at));
            at = end - 1;
        }
    }

    Check(std::find(defined.begin(), defined.end(), "root") != defined.end(),
        "the grammar has a root rule");
    for (const std::string& name : referenced)
    {
        Check(std::find(defined.begin(), defined.end(), name) != defined.end(),
            "rule '" + name + "' is referenced and defined -- a dangling reference makes "
            "llama.cpp reject the whole grammar, and the editor then answers nothing at all");
    }

    // The point of splitting the command rule per action: a parameter belongs to its verb.
    // Plain `perAsset`, not the quoted form: inside the GBNF the JSON key is escaped, so
    // what is actually in the text is \"perAsset\" and searching for the tidy spelling
    // finds nothing. (This check failed on its own first run for exactly that reason.)
    Check(gbnf.find("perAsset") != std::string::npos,
        "the grammar names perAsset, so the model can see it without being told in prose");
    Check(gbnf.find("cmd-group") != std::string::npos && gbnf.find("p-group") != std::string::npos,
        "each action has its own command and parameter rules");
}

// ------------------------------------------------------- thinking before answering

void TestThinkingIsStrippedBeforeTheAnswerIsParsed()
{
    // With the grammar applied lazily -- which is what lets the model reason about a
    // command -- the reply is "<think>...</think>{...}". The parser used to be handed the
    // whole thing and answered "model answer was not a JSON object", so turning reasoning
    // on broke every command at once.
    EditorIntent intent;
    std::string error;
    Check(intentschema::ParseAnswer(
              "<think>\nThe outliner has palms and rocks. perAsset with no filter covers "
              "everything, and {braces} in here must not confuse the reader.\n</think>\n"
              "{\"kind\":\"command\",\"action\":\"group\",\"target\":{\"scope\":\"all\"},"
              "\"params\":{\"perAsset\":true}}",
              intent, error),
        "an answer with reasoning in front of it parses: " + error);
    Check(intent.kind == EditorIntentKind::Command && intent.action == "group",
        "and the command survives intact");

    EditorIntent plain;
    Check(intentschema::ParseAnswer("{\"kind\":\"chat\"}", plain, error),
        "an answer with no reasoning still parses");
    Check(plain.kind == EditorIntentKind::Chat, "and means what it says");
}

// ------------------------------------------------------------- model identity
//
// Asked what it is, a model answers from training data: it knows its family and nothing
// about the file somebody loaded, so it names a release it half-remembers and rounds off
// the quantisation. The file name is the authoritative answer, so the prompt states it --
// and what is guarded here is that it states the CURRENT one, and states nothing at all
// when no model is configured. An identity paragraph introducing a model that is not
// loaded is worse than no paragraph: it is a confident wrong answer.

void TestThePromptNamesTheLoadedModel(const EditorSceneDocument& document,
    const AssetRegistry& assets)
{
    Check(intentprompt::ModelNameFromPath("D:/llm_models/Qwen3.6-35B-A3B-UD-Q8_K_XL.gguf") ==
            "Qwen3.6-35B-A3B-UD-Q8_K_XL",
        "the name is the file's, without its directory or its .gguf");
    Check(intentprompt::ModelNameFromPath("C:\\models\\a.gguf") == "a",
        "backslashes are paths too");
    Check(intentprompt::ModelNameFromPath("").empty(), "no file loaded, no name");

    const intentschema::Vocabulary vocabulary = intentschema::BuildVocabulary(document, assets);
    const std::string named =
        intentprompt::BuildSystemPrompt(document, assets, vocabulary, "Some-Model-UD-Q8_K_XL");
    Check(named.find("Some-Model-UD-Q8_K_XL") != std::string::npos,
        "the prompt tells the model which file it is");
    Check(named.find("WHICH MODEL OR WHICH VERSION") != std::string::npos,
        "and to answer with that rather than from memory");

    const std::string anonymous = intentprompt::BuildSystemPrompt(document, assets, vocabulary);
    Check(anonymous.find("WHAT YOU ARE") == std::string::npos,
        "with nothing loaded the prompt claims no identity rather than an empty one");
}

// ------------------------------------------------------------- repository search
//
// The search had NO gate at all until this test, and the failure it is written for is the
// quiet one: a root the protocol advertises but the walk never enters. `grep` answers "0
// matches" for that, and no matches is not an error anyone can see through -- it reads as
// "this engine has no such thing", which is a lie the model then repeats with confidence.
// (Lived: data/levels was outside kRoots for weeks while `read` and `ls` reached it fine,
// so the model could open one level file at a time and could not search any of them.)
//
// Both directions are checked. A root the walk enters but the prompt never names is just as
// useless -- a capability the model has no way to know it has.

void TestEverySearchableRootIsReachableAndAdvertised()
{
    // (root, a word that is certainly in it). The words are witnesses, not the subject: any
    // of them going missing is a rename, and a rename should make this test say so out loud
    // rather than quietly stop testing anything.
    const std::pair<const char*, const char*> kRootWitness[] = {
        { "sources", "ProbeGroundHeight" },
        { "shaders", "numthreads" },
        { "tools", "intent_regression" },
        { "docs", "waterLevel" },
        { "data", "hfovDeg" },
    };

    const std::string protocol = reposearch::ProtocolPrompt();
    for (const auto& [root, witness] : kRootWitness)
    {
        std::string report;
        const bool ran = reposearch::RunRequestedTools(
            std::string("TOOL: grep ") + witness + " " + root, {}, report);
        Check(ran, std::string("the search runs a TOOL: grep line for ") + root);
        // The report OPENS with the count, and the check has to be anchored there: a search
        // returning "10 matches" contains "0 matches" as a substring, and the first run of
        // this test failed on `sources` for exactly that -- ProbeGroundHeight has ten.
        Check(report.rfind("0 matches", 0) != 0,
            std::string("grep reaches '") + root + "' -- it found nothing for '" + witness +
                "', so either that root is outside kRoots or the word was renamed");
        Check(protocol.find(root) != std::string::npos,
            std::string("the protocol tells the model that '") + root + "' is searchable");
    }
}

void TestAPartialReadSaysHowMuchIsLeft()
{
    // Without a denominator a window reads as a whole file. Lived: handed lines 1-600 of a
    // 14181-line level, the model reported where that level's objects stood -- from four
    // per cent of it, stated as fact.
    std::string report;
    Check(reposearch::RunRequestedTools(
              "TOOL: read data/levels/wind_test.json 1 40", {}, report),
        "a read of a long level file runs");
    Check(report.find(" of 14181") != std::string::npos ||
            report.find("lines 1-40 of ") != std::string::npos,
        "the read says how long the whole file is, not just what it returned");
    Check(report.find("THE REST YOU HAVE NOT SEEN") != std::string::npos,
        "and says outright that the rest is unseen");

    std::string whole;
    Check(reposearch::RunRequestedTools(
              "TOOL: read tools/intent_regression.vcxproj 1 120", {}, whole),
        "a read of a short file runs");
    Check(whole.find("THE REST YOU HAVE NOT SEEN") == std::string::npos,
        "a file that fits in the window carries no warning -- it is all there");
}

void TestAnUnrunLookupIsNeverShown()
{
    // The visible answer is prose. A TOOL line in it is a request the panel did not run --
    // the person was once shown two grep commands where a reply belonged, because the
    // lookup budget ran out and nobody hid what came after it.
    std::string text =
        "Вот что я нашёл:\n"
        "TOOL: grep wind data/levels/wind_test.json\n"
        "  TOOL: read data/levels/atoll.json 1 40\n"
        "Остальное не проверял.";
    reposearch::StripToolLines(text);
    Check(text.find("TOOL:") == std::string::npos, "every tool line is taken out");
    Check(text.find("Вот что я нашёл") != std::string::npos &&
            text.find("Остальное не проверял") != std::string::npos,
        "and the prose around them survives intact");

    std::string onlyTools = "TOOL: ls data/levels\n";
    reposearch::StripToolLines(onlyTools);
    Check(onlyTools.empty(),
        "an answer that was nothing but a request comes back empty, so the panel can say so");
}

void TestCodeOutranksContentInABroadSearch()
{
    // A level with six hundred palms in it matches "palm" six hundred times, and the file
    // that decides what a palm IS matches three or four. Ranking by count alone hands the
    // whole answer to repetition: every listed file is a level, and the code is never seen.
    std::string report;
    Check(reposearch::RunRequestedTools("TOOL: grep palm", {}, report),
        "a broad grep runs");
    const std::string::size_type firstFile = report.find("sources/");
    const std::string::size_type firstLevel = report.find("data/levels/");
    Check(firstFile != std::string::npos,
        "a broad search for 'palm' still reaches the code that handles palms");
    Check(firstLevel == std::string::npos || firstFile < firstLevel,
        "code is listed before level content, which only out-matches it by repetition");
}

// ----------------------------------------------------------------- questions
//
// A question is a preview with nothing to run. What is guarded here is that it stays that
// way: it must answer, it must touch nothing, and it must not grow a Run button.

void TestQuestionsAnswerWithoutChangingAnything(const EditorActionContext& actionCtx,
    GrammarIntentSource& grammar)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string whyNot;

    const std::uint64_t versionBefore = ctx.document.ContentVersion();
    const std::size_t objectsBefore = ctx.document.Objects().size();

    const EditorIntent intent = grammar.Parse("count all palm", whyNot);
    Check(intent.kind == EditorIntentKind::Command && intent.action == "count",
        "'count' is a command with a read-only action, not a new intent kind");

    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(preview.executable, "the question was answered: " + preview.problem);
    Check(preview.answerOnly, "and it is marked as an answer, so no Run button appears");
    Check(!preview.undoable, "a question is never advertised as undoable");
    Check(preview.targets.size() == 3, "three palms counted");
    Check(preview.groups.size() == 2, "and the answer breaks them down by asset");
    Check(preview.summary.find("3") != std::string::npos &&
        preview.summary.find("count") == std::string::npos,
        "the answer reads as a sentence, not as a command name: " + preview.summary);

    // "There are none" is an ANSWER, not an error. Refusing it would turn "are there any
    // rocks?" into a failure message.
    const EditorIntent none = grammar.Parse("count all wombat", whyNot);
    const EditorIntentPreview nonePreview = BuildIntentPreview(actionCtx, none);
    Check(nonePreview.executable && nonePreview.targets.empty(),
        "a question with no matches still answers");

    // Asking changes nothing at all -- not the document, not the selection, not history.
    Check(ctx.document.ContentVersion() == versionBefore, "asking did not dirty the document");
    Check(ctx.document.Objects().size() == objectsBefore, "and changed no objects");
    Check(stack.HistorySize() == 0, "and left no history entry");

    // And if something DOES try to run it, it says so instead of quietly doing nothing.
    std::string status;
    Check(!ExecuteIntent(actionCtx, stack, preview, status),
        "running a question is refused");
    Check(status.find("question") != std::string::npos,
        "and says why: " + status);
    Check(stack.HistorySize() == 0, "still no history entry");

    // The same question twice with DIFFERENT targets is two questions. Keyed by name, the
    // second used to overwrite the first, and the palms' bounds vanished behind the rock's.
    EditorIntent twoBounds;
    Check(intentschema::ParseAnswer(
        R"({"kind":"query","ask":[)"
        R"({"query":"bounds","target":{"filter":["coconut_palm"],"scope":"all"}},)"
        R"({"query":"bounds","target":{"filter":["beach_rock"],"scope":"all"}}]})",
        twoBounds, whyNot), "two bounds in one turn parse: " + whyNot);
    const Json both = Json::parse(editorquery::Answer(actionCtx, twoBounds));
    Check(both.contains("bounds") && both.contains("bounds#2") &&
        both["bounds"]["count"] == 2 && both["bounds#2"]["count"] == 1,
        "a repeated question keeps BOTH answers, the second as bounds#2: " + both.dump());

    // getTransform pages instead of stopping at its default cap, and says how far it got.
    EditorIntent page;
    Check(intentschema::ParseAnswer(
        R"({"kind":"query","ask":[{"query":"getTransform","target":{"filter":["palm"],"scope":"all"},)"
        R"("params":{"offset":1,"limit":1}}]})", page, whyNot), "a paged getTransform parses: " + whyNot);
    const Json paged = Json::parse(editorquery::Answer(actionCtx, page))["getTransform"];
    Check(paged["count"] == 3 && paged["objects"].size() == 1,
        "one object per page when limit is 1, out of all three palms: " + paged.dump());
    Check(paged["objects"][0].contains("id") &&
        paged["note"].get<std::string>().find("offset=2") != std::string::npos,
        "each entry carries its id, and the note names the next page: " + paged.dump());

    // groundHeight `on` (2026-10-21, lamps on wind_test): only the named objects are ground, so a probe under a canopy
    // reaches the sand. A name nothing has is refused by name rather than answered with every object's surface.
    EditorIntent groundOn;
    Check(intentschema::ParseAnswer(
        R"({"kind":"query","ask":[{"query":"groundHeight","params":{"points":[[0,0],[1,1]],"on":"no_such_ground"}}]})",
        groundOn, whyNot), "a groundHeight with `on` parses: " + whyNot);
    const Json groundNone = Json::parse(editorquery::Answer(actionCtx, groundOn))["groundHeight"];
    Check(groundNone.contains("error") &&
        groundNone["error"].get<std::string>().find("no_such_ground") != std::string::npos,
        "`on` that names nothing is an error naming it: " + groundNone.dump());
    Check(intentschema::ParseAnswer(
        R"({"kind":"query","ask":[{"query":"groundHeight","params":{"points":[[0,0]],"on":"coconut_palm"}}]})",
        groundOn, whyNot), "a groundHeight on the palms parses: " + whyNot);
    const Json groundPalms = Json::parse(editorquery::Answer(actionCtx, groundOn))["groundHeight"];
    Check(!groundPalms.contains("error") && groundPalms.value("on", 0) == 2 && groundPalms["samples"].size() == 1,
        "`on` reports how many objects count as ground (the two coconut palms): " + groundPalms.dump());
}

// --------------------------------------------------------------- environment
//
// The look of the world: fog, sun, wind, water, exposure. What is guarded here is mostly
// that these edits go through the DOCUMENT and the undo stack rather than into runtime
// state -- the engine's `--set` namespace could reach the same knobs in one line, and an
// edit made that way would be untrackable, unsaveable and unrepeatable.

EditorSceneDocument MakeEnvironmentDocument()
{
    EditorSceneDocument document = MakePalmDocument();

    EditorObject wind;
    wind.id.value = 900;
    wind.type = "wind";
    wind.name = "Wind";
    wind.properties = Json{ { "strength", 2.0 }, { "directionDeg", 90.0 }, { "gust", 0.25 } };
    document.Environment().push_back(wind);

    // GTAO carries the nested section for these tests because its runtime apply only
    // touches Scene. Wind and ocean reach the ocean SIMULATION through Systems, which a
    // CPU-only harness does not have -- executing one of those asserts. What is under test
    // here is the document-and-undo path, not any particular knob, so the knob that can be
    // exercised headlessly is the right one to use.
    EditorObject gtao;
    gtao.id.value = 901;
    gtao.type = "gtao";
    gtao.name = "GTAO";
    gtao.properties = Json{ { "enabled", true }, { "intensity", 0.5 },
                            { "filter", Json{ { "radius", 1.5 } } } };
    document.Environment().push_back(gtao);

    EditorObject sun;
    sun.id.value = 902;
    sun.type = "timeOfDay";
    sun.name = "Time of Day";
    sun.properties = Json{ { "time", 15.0 },
                           { "sun", Json{ { "color", Json::array({ 1.0, 0.9, 0.85 }) },
                                          { "sunIlluminanceLux", 120000.0 } } } };
    document.Environment().push_back(sun);

    // A nested section, like the ocean's render block, to prove the walk goes in.
    EditorObject ocean;
    ocean.id.value = 903;
    ocean.type = "ocean";
    ocean.name = "Ocean";
    ocean.properties = Json{ { "windForce", 4.0 },
                             { "render", Json{ { "foamScale", 1.5 } } },
                             { "absorptionColors", Json::array({ Json::array({ 0.0, 1.0 }) }) } };
    document.Environment().push_back(ocean);
    return document;
}

// Time-of-day plan T3: a level written with the old `directionalLight` opens as a Time of Day whose sun
// stands EXACTLY where the old light pointed, every light property carried across, and it saves with
// `timeOfDay` only -- a stale `directionalLight` beside it would be a second sun with no rule about
// which wins.
void TestOldSunBecomesTheTimeOfDay()
{
    const Json level = {
        { "directionalLight", {
            { "direction", Json::array({ -0.5066, -0.4695, -0.7232 }) },
            { "color", Json::array({ 1.0, 0.9, 0.85 }) },
            { "sunIntensity", 3.0 },            // P4's key: carried as lux, it is an assignment
            { "lightSourceAngle", 2.0 },
            { "skyFillIntensity", 2.0 },
            { "ambientColor", Json::array({ 1.0, 0.0, 1.0 }) } } }, // retired by F8, read by nothing
        { "objects", Json::array() } };
    EditorSceneDocument document;
    document.ResetFromLevelJson("regression_old_sun.json", level);
    document.RebuildEnvironmentEntities(); // as JsonLevel does once the objects are in
    const EditorObject* timeOfDay = nullptr;
    int oldSuns = 0;
    for (const EditorObject& entity : document.Environment())
    {
        if (entity.type == "timeOfDay") { timeOfDay = &entity; }
        if (entity.type == "directionalLight") { ++oldSuns; }
    }
    Check(timeOfDay != nullptr && oldSuns == 0, "an old level's sun opens as the Time of Day, and only as that");
    const Json& sun = timeOfDay->properties["sun"];
    Check(sun.value("sunIlluminanceLux", 0.0) == 3.0, "the legacy intensity arrives as lux, unchanged");
    Check(sun["color"] == level["directionalLight"]["color"] && sun.value("lightSourceAngle", 0.0) == 2.0 &&
          sun.value("skyFillIntensity", 0.0) == 2.0, "the light's properties move across as they were");
    Check(!sun.contains("direction") && !sun.contains("sunIntensity") && !sun.contains("ambientColor"),
          "the direction is the clock's now, and the dead keys are left behind");

    TimeOfDaySettings settings{};
    DirectionalLight template_ = TimeOfDaySettingsJson::DefaultSun();
    TimeOfDaySettingsJson::ApplyOverrides(timeOfDay->properties, settings, template_);
    TimeOfDay clock;
    DirectionalLight sceneLight;
    DirectionalLight skySun;
    clock.Reset(settings, template_);
    clock.Tick(0.0f, sceneLight, skySun);
    const Math::float3 authored = Math::float3(0.5066f, 0.4695f, 0.7232f).Normalized();
    // The angle through the cross product: a float cosine of a thousandth of a degree is exactly 1.
    const auto degreesOff = [&authored](const Math::float3& v) {
        const Math::float3 c = Math::Cross(v.Normalized(), authored);
        return std::atan2(std::sqrt(c.Dot(c)), v.Normalized().Dot(authored)) * 180.0f / 3.14159265f;
    };
    Check(degreesOff(clock.SunToward()) < 0.001f && degreesOff(-sceneLight.GetDirection()) < 0.001f,
          "the sun stands where it was authored (to a thousandth of a degree), and lights from there");
    Check(!settings.animate, "and the converted clock stands still");
    Check(envsettings::Find(envsettings::Enumerate(document), "timeOfDay.moon.illuminanceLux") != nullptr &&
          envsettings::Find(envsettings::Enumerate(document), "timeOfDay.nightBrightness") != nullptr,
          "every key of the section is in the document, so setEnvironment can name it (T4)");

    const std::filesystem::path path = std::filesystem::temp_directory_path() / "intent_regression_old_sun.json";
    Check(LevelDocumentSerializer::SaveToFile(document, path.string()), "the converted level saves");
    std::ifstream in(path);
    const Json saved = Json::parse(in, nullptr, false);
    in.close();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Check(saved.is_object() && saved.contains("timeOfDay") && !saved.contains("directionalLight"),
          "the saved level carries timeOfDay and no directionalLight");
}

// Architecture plan R9.5: levelmigrate::Migrate is the ONE place that knows a level's older formats -- the loader and the
// editor's document read only today's names after it. The look groups fold under postProcess (a folded group wins
// over its top-level copy, as both readers had it), the height fog's old name `atmosphere` becomes heightFog, the old
// sun becomes the Time of Day unless the level has one or `--tod-legacy-light` keeps it, and today's format comes back
// unchanged.
void TestAnOldLevelIsReadAsTodays()
{
    const Json old = {
        { "gtao", { { "enabled", true }, { "radius", 2.0 } } },
        { "postProcess", { { "gtao", { { "radius", 3.0 } } }, { "bloom", { { "intensity", 0.5 } } } } },
        { "atmosphere", { { "fogDensity", 0.02 } } },
        { "colorPipeline", { { "toneCurve", "AgX" } } },
        { "cameraExposure", nullptr }, // not an object: neither reader ever took it
        { "directionalLight", { { "direction", Json::array({ 0.0, -1.0, 0.2 }) }, { "lightSourceAngle", 1.5 } } },
        { "skyAtmosphere", Json::object() },
        { "objects", Json::array() } };
    // A key the migration did not write reads as null here, so a broken migration fails its own Check, not .at().
    const auto key = [](const Json& j, const char* name) -> Json {
        if (!j.is_object()) { return Json(); }
        const auto it = j.find(name);
        return it == j.end() ? Json() : *it;
    };
    levelmigrate::Report report;
    const Json now = levelmigrate::Migrate(old, /*convertDirectionalLight*/ true, &report);
    const Json pp = key(now, "postProcess");
    Check(key(pp, "gtao") == Json{ { "radius", 3.0 } } && key(pp, "bloom") == old.at("postProcess").at("bloom"),
          "a group already under postProcess wins over its top-level copy");
    Check(key(pp, "heightFog") == old.at("atmosphere") && key(pp, "colorPipeline") == old.at("colorPipeline"),
          "the height fog's old name and the top-level groups move under postProcess");
    Check(!pp.contains("cameraExposure") && !pp.contains("atmosphere"), "a group that is not an object is not taken");
    bool stale = false;
    for (const char* name : { "gtao", "atmosphere", "heightFog", "colorPipeline", "cameraExposure", "bloom", "directionalLight" })
    {
        stale = stale || now.contains(name);
    }
    Check(!stale, "no old top-level key is left beside today's");
    Check(key(now, "skyAtmosphere") == Json::object() && key(now, "objects").is_array(), "the rest of the level is as it was");
    Check(report.sunConverted && key(now, "timeOfDay") == TimeOfDaySettingsJson::FromDirectionalLight(old.at("directionalLight")),
          "the old sun becomes the Time of Day, by the T3 conversion");
    Check(levelmigrate::Migrate(now, true) == now, "today's format comes back unchanged (twice = once)");
    const Json legacyLight = levelmigrate::Migrate(old, /*convertDirectionalLight*/ false);
    Check(key(legacyLight, "directionalLight") == old.at("directionalLight") && !legacyLight.contains("timeOfDay"),
          "--tod-legacy-light keeps the old sun for the loader's legacy branch");
    Json both = old;
    both["timeOfDay"] = Json{ { "timeHours", 9.0 } };
    const Json kept = levelmigrate::Migrate(both, true);
    Check(key(kept, "timeOfDay") == both.at("timeOfDay") && !kept.contains("directionalLight"),
          "a level's own Time of Day wins, and the stale old sun beside it goes");

    // P3B: the local-exposure keys the colour pipeline still carries go onto the camera where it does not own them.
    const Json p3b = { { "postProcess", {
        { "cameraExposure", { { "localShadowContrast", 0.5 } } },
        { "colorPipeline", { { "localShadowContrast", 1.7 }, { "localDetailStrength", 0.8 },
                             { "localHighlightThreshold", "two" } } } } } };
    const Json lifted = levelmigrate::Migrate(p3b, true);
    const Json camera = key(key(lifted, "postProcess"), "cameraExposure");
    Check(key(camera, "localShadowContrast") == 0.5 && key(camera, "localDetailStrength") == 0.8,
          "a local-exposure key the camera lacks is lifted onto it, one it owns stays its own");
    Check(!camera.contains("localHighlightThreshold"), "only a number is lifted, as at apply time before");
    Check(key(key(lifted, "postProcess"), "colorPipeline") == p3b.at("postProcess").at("colorPipeline") &&
              levelmigrate::Migrate(lifted, true) == lifted,
          "the stale copy stays where it was (the saved bytes keep it), and a second pass changes nothing");

    // The surf's twenty-two knobs of before 2026-12-23: the retired go, those that live stay as they were, the foam gets its own.
    const auto surf = [&](Json render) {
        const Json level = levelmigrate::Migrate(Json{ { "ocean", { { "render", std::move(render) } } } }, true);
        Check(levelmigrate::Migrate(level, true) == level, "a migrated surf comes back unchanged");
        return key(key(level, "ocean"), "render");
    };
    Check(surf({ { "surfSimEnabled", true }, { "surfSimWaveAmplitude", 1.1 }, { "surfSimBreakOnset", 0.1 },
                 { "surfSimTearScale", 7.0 }, { "surfSimFoamCoverageMultiplier", 2.0 }, { "windSpeed", 4.0 } }) ==
              Json{ { "surfSimEnabled", true }, { "surfSimWaveAmplitude", 1.1 }, { "surfSimFoamAmount", 1.0 },
                    { "surfSimFoamShore", OceanRenderConfig{}.surfSimFoamShore }, { "windSpeed", 4.0 } },
          "the surf's retired knobs go, those that live stay, the foam amount is there to be set");
    Check(key(surf({ { "surfSimFoamCoverageMultiplier", 0.0 } }), "surfSimFoamAmount") == 0.0, "a surf without foam stays without");
    Check(surf({ { "surfSimFoamAmount", 0.5 }, { "surfSimFoamShore", 0.25 }, { "surfSimCapWidth", 1.0 } }) ==
              Json{ { "surfSimFoamAmount", 0.5 }, { "surfSimFoamShore", 0.25 } },
          "a level's own foam amount and shore win");
    // The boat wake's foam took the surf's texture the same day: five knobs of its own go, its tile was the old one's metres.
    Check(surf({ { "wakeFoamTile", 2.0 }, { "wakeFoamStretch", 1.0 }, { "wakeFoamSoftness", 0.14 }, { "wakeFoamBoil", 0.06 },
                 { "wakeFoamTileVary", 0.3 }, { "wakeChurnSize", 4.0 }, { "wakeChurn", 0.5 } }) ==
              Json{ { "wakeFoamTile", OceanRenderConfig{}.wakeFoamTile }, { "wakeChurn", 0.5 } },
          "the wake's retired knobs go, its tile is today's, those that live stay");
    Check(surf({ { "wakeFoamTile", 6.0 }, { "wakeChurn", 0.5 } }) == Json{ { "wakeFoamTile", 6.0 }, { "wakeChurn", 0.5 } },
          "a tile set for today's texture stays");
    Check(surf({ { "windSpeed", 4.0 } }) == Json{ { "windSpeed", 4.0 } }, "an ocean that never had them is left alone");

    // The editor's document holds the migrated level: its Post Process object carries what moved.
    EditorSceneDocument document;
    document.ResetFromLevelJson("regression_old_format.json", old);
    document.RebuildEnvironmentEntities();
    const EditorObject* postProcess = nullptr;
    for (const EditorObject& entity : document.Environment())
    {
        if (entity.type == "postProcess") { postProcess = &entity; }
    }
    Check(postProcess != nullptr && key(postProcess->properties, "heightFog") == old.at("atmosphere") &&
              key(postProcess->properties, "gtao") == Json{ { "radius", 3.0 } } &&
              key(postProcess->properties, "cameraExposure") == Json::object(),
          "the editor's Post Process object reads the moved groups (a missing one as {})");
}

// Time-of-day plan T4: setTime / setDate over MCP are the Inspector slider's road -- one
// EditEnvironmentCommand on the Time of Day object, ONE undo entry, the scene's clock moved by the same
// EnvironmentRuntime apply -- and a time is said the way people say it.
void TestTimeOfDayActions(const EditorActionContext& actionCtx)
{
    using nlohmann::json;
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    DirectMcpHost host(actionCtx, stack);
    int nextId = 100;
    const auto call = [&](const std::string& tool, json command)
    {
        return editormcp::HandleMessage({ { "jsonrpc", "2.0" }, { "id", nextId++ }, { "method", "tools/call" },
            { "params", { { "name", tool }, { "arguments", { { "command", std::move(command) } } } } } }, host);
    };
    const auto text = [](const std::optional<json>& reply)
    {
        return (*reply)["result"]["content"][0]["text"].get<std::string>();
    };
    const auto failed = [](const std::optional<json>& reply) { return (*reply)["result"]["isError"].get<bool>(); };
    const auto setTime = [](const char* time)
    {
        return json{ { "action", "setTime" }, { "target", json::object() }, { "params", { { "time", time } } } };
    };

    EditorObject* timeOfDay = nullptr;
    for (EditorObject& entity : ctx.document.Environment())
    {
        if (entity.type == "timeOfDay") { timeOfDay = &entity; }
    }
    Check(timeOfDay != nullptr, "the environment document has a Time of Day");
    EnvironmentRuntime::Apply(ctx, *timeOfDay);
    const auto documentTime = [&]() { return static_cast<float>(timeOfDay->properties.value("time", -1.0)); };
    const auto sceneTime = [&]() { return ctx.scene.GetTimeOfDay().Settings().timeHours; };
    const float authored = documentTime();

    const std::optional<json> preview = call("preview_action", setTime("06:15"));
    Check(text(preview).find("15:00 -> 06:15") != std::string::npos,
        "the preview says which clock it will set: " + text(preview));
    Check(text(preview).find("targets") == std::string::npos,
        "and no object count -- a verb with no noun has none to report: " + text(preview));
    Check(stack.HistorySize() == 0, "and sets nothing");

    const std::optional<json> ran = call("run_action", setTime("06:15"));
    Check(!failed(ran), "setTime 06:15 runs: " + text(ran));
    Check(stack.HistorySize() == 1, "as ONE undo entry");
    Check(Near(documentTime(), 6.25f), "the document holds 06:15");
    Check(Near(sceneTime(), 6.25f), "and the scene's clock is there too -- the slider's own road");

    Check(!failed(call("run_action", setTime("sunset"))) && Near(documentTime(), 18.0f),
        "sunset on the simple path is its dusk");
    Check(!failed(call("run_action", setTime("+2h"))) && Near(documentTime(), 20.0f), "+2h shifts from now");
    Check(!failed(call("run_action", setTime("-30m"))) && Near(documentTime(), 19.5f), "-30m too");
    Check(!failed(call("run_action", setTime("закат"))) && Near(documentTime(), 18.0f), "and it is said in Russian");

    const std::size_t before = stack.HistorySize();
    const std::optional<json> refused = call("run_action", setTime("когда-нибудь"));
    Check(failed(refused) && text(refused).find("is not a time") != std::string::npos,
        "a time it cannot read is refused, saying what it can: " + text(refused));
    Check(stack.HistorySize() == before, "and records nothing");

    const std::optional<json> dated = call("run_action",
        json{ { "action", "setDate" }, { "target", json::object() }, { "params", { { "date", "2026-12-21" } } } });
    Check(!failed(dated) && text(dated).find("real sun and moon positions on") != std::string::npos,
        "setDate runs and says it switched to real positions: " + text(dated));
    Check(timeOfDay->properties["date"] == json::array({ 2026, 12, 21 }) &&
          timeOfDay->properties.value("realPositions", false), "the document holds the date, real positions on");
    Check(ctx.scene.GetTimeOfDay().Settings().realPositions && ctx.scene.GetTimeOfDay().Settings().month == 12,
        "and the scene computes that day");
    // The real sunset is the date's own: Bora Bora in December sets after the simple path's 18:00.
    Check(!failed(call("run_action", setTime("sunset"))) && documentTime() > 18.2f && documentTime() < 19.5f,
        "with real positions sunset is that day's (" + std::to_string(documentTime()) + " h)");

    while (stack.CanUndo())
    {
        stack.Undo(ctx);
    }
    Check(Near(documentTime(), authored) && Near(sceneTime(), authored) && !timeOfDay->properties.value("realPositions", false),
        "undoing it all puts the clock back where it was authored");
}

void TestEnvironmentSettingsAreEnumeratedFromTheLevel()
{
    const EditorSceneDocument document = MakeEnvironmentDocument();
    const std::vector<envsettings::Setting> settings = envsettings::Enumerate(document);

    const envsettings::Setting* strength = envsettings::Find(settings, "wind.strength");
    Check(strength != nullptr, "wind.strength was found in the level");
    Check(strength->kind == envsettings::ValueKind::Number, "and it is a number");
    Check(Near(strength->current.get<float>(), 2.0f), "with its CURRENT value");

    Check(envsettings::Find(settings, "gtao.enabled") != nullptr, "booleans are enumerated");
    const envsettings::Setting* color = envsettings::Find(settings, "timeOfDay.sun.color");
    Check(color && color->kind == envsettings::ValueKind::Vec3,
        "a three-number array is a vector, not three settings");

    // Nesting is walked, but the arrays that are not vectors are left alone: there is no
    // single-value edit for a colour ramp and offering one would only invite a bad edit.
    Check(envsettings::Find(settings, "ocean.render.foamScale") != nullptr,
        "nested sections are reached");
    Check(envsettings::Find(settings, "ocean.absorptionColors") == nullptr,
        "an array that is not a vec3 is not offered as a setting");

    // A bare leaf is fine when it names one knob, and must NOT resolve when it names two.
    Check(envsettings::Find(settings, "intensity") != nullptr, "a unique leaf name resolves");
    Check(envsettings::Find(settings, "nope.nothing") == nullptr, "an unknown path does not");

    Check(envsettings::Find(settings, "WIND.STRENGTH") != nullptr, "lookup is case-insensitive");
}

void TestEnvironmentPreviewShowsBeforeAndAfter(const EditorActionContext& actionCtx)
{
    // scale: the whole point of showing the current value is that "thicker" is relative.
    EditorIntent scale = MakeActionIntent("setEnvironment", Json{ { "scale", 1.5 } });
    scale.target.kind = EditorTargetKind::Environment;
    scale.target.setting = "wind.strength";
    const EditorIntentPreview scalePreview = BuildIntentPreview(actionCtx, scale);
    Check(scalePreview.executable, "a scale edit previews: " + scalePreview.problem);
    Check(scalePreview.summary.find("2 ") != std::string::npos &&
        scalePreview.summary.find("3") != std::string::npos,
        "the preview shows before AND after: " + scalePreview.summary);

    EditorIntent absolute = MakeActionIntent("setEnvironment", Json{ { "value", 0.8 } });
    absolute.target.kind = EditorTargetKind::Environment;
    absolute.target.setting = "gtao.intensity";
    Check(BuildIntentPreview(actionCtx, absolute).executable, "an absolute edit previews");

    // The two ways of saying it are different requests, and guessing between them silently
    // is how a look gets wrecked.
    EditorIntent both = MakeActionIntent("setEnvironment", Json{ { "value", 1.0 }, { "scale", 2.0 } });
    both.target.kind = EditorTargetKind::Environment;
    both.target.setting = "wind.strength";
    Check(!BuildIntentPreview(actionCtx, both).executable, "value AND scale together is refused");

    EditorIntent neither = MakeActionIntent("setEnvironment");
    neither.target.kind = EditorTargetKind::Environment;
    neither.target.setting = "wind.strength";
    Check(!BuildIntentPreview(actionCtx, neither).executable, "neither one is refused");

    // A setting's own type is the contract: a boolean handed 1 would become a number in
    // the level file and quietly stop being read.
    EditorIntent wrongType = MakeActionIntent("setEnvironment", Json{ { "value", 1.0 } });
    wrongType.target.kind = EditorTargetKind::Environment;
    wrongType.target.setting = "gtao.enabled";
    const EditorIntentPreview wrongPreview = BuildIntentPreview(actionCtx, wrongType);
    Check(!wrongPreview.executable && wrongPreview.problem.find("true/false") != std::string::npos,
        "a number where a boolean belongs is refused by type: " + wrongPreview.problem);

    EditorIntent scaledVector = MakeActionIntent("setEnvironment", Json{ { "scale", 2.0 } });
    scaledVector.target.kind = EditorTargetKind::Environment;
    scaledVector.target.setting = "timeOfDay.sun.color";
    Check(!BuildIntentPreview(actionCtx, scaledVector).executable,
        "'scale' on a vector is refused rather than guessed at");

    EditorIntent unknown = MakeActionIntent("setEnvironment", Json{ { "value", 1.0 } });
    unknown.target.kind = EditorTargetKind::Environment;
    unknown.target.setting = "fog.thickness";
    const EditorIntentPreview unknownPreview = BuildIntentPreview(actionCtx, unknown);
    Check(!unknownPreview.executable &&
        unknownPreview.problem.find("fog.thickness") != std::string::npos,
        "an unknown setting is refused BY NAME: " + unknownPreview.problem);
}

void TestEnvironmentEditsGoThroughUndo(const EditorActionContext& actionCtx)
{
    EditorContext& ctx = actionCtx.editor;
    EditorCommandStack stack;
    std::string status;

    const auto gtaoValue = [&ctx](const char* key) -> float
    {
        for (const EditorObject& entity : ctx.document.Environment())
        {
            if (entity.type == "gtao")
            {
                return entity.properties[key].get<float>();
            }
        }
        return -1.0f;
    };

    Check(Near(gtaoValue("intensity"), 0.5f), "gtao.intensity starts at 0.5");

    EditorIntent intent = MakeActionIntent("setEnvironment", Json{ { "scale", 1.5 } });
    intent.target.kind = EditorTargetKind::Environment;
    intent.target.setting = "gtao.intensity";
    const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
    Check(ExecuteIntent(actionCtx, stack, preview, status), status);
    Check(Near(gtaoValue("intensity"), 0.75f),
        "the edit landed in the DOCUMENT, not just in runtime state");
    Check(stack.HistorySize() == 1, "and it is one history entry");

    stack.Undo(ctx);
    Check(Near(gtaoValue("intensity"), 0.5f), "one Ctrl+Z puts the look back");
    stack.Redo(ctx);
    Check(Near(gtaoValue("intensity"), 0.75f), "and redo puts it forward again");

    // A nested path writes where it should and leaves its siblings alone.
    EditorIntent nested = MakeActionIntent("setEnvironment", Json{ { "value", 2.5 } });
    nested.target.kind = EditorTargetKind::Environment;
    nested.target.setting = "gtao.filter.radius";
    const EditorIntentPreview nestedPreview = BuildIntentPreview(actionCtx, nested);
    Check(ExecuteIntent(actionCtx, stack, nestedPreview, status), status);
    for (const EditorObject& entity : ctx.document.Environment())
    {
        if (entity.type == "gtao")
        {
            Check(Near(entity.properties["filter"]["radius"].get<float>(), 2.5f),
                "the nested value was written");
            Check(Near(entity.properties["intensity"].get<float>(), 0.75f),
                "and its siblings were left alone");
        }
    }
}

// The rest pose (editor/assets/MeshRestPose): mesh.json "restRotationDeg" is how a NEW copy lies.
// The Euler inverse it leans on, the yaw composed on top, the automatic "broadest side down" on a
// synthetic cup and on the real shells that stood on their hinges, and the one call every creation
// path makes -- which must leave an asset without a rest pose exactly as it was.
bool SameRotation(const Math::mat4& a, const Math::mat4& b)
{
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
        {
            if (std::fabs(a.m.m[i][j] - b.m.m[i][j]) > 1.0e-4f) { return false; }
        }
    }
    return true;
}

Math::mat4 RotationDeg(const Math::float3& deg)
{
    return Math::mat4::RotationFromEulerXYZRad(
        Math::float3(deg.x * Math::DEG2RAD, deg.y * Math::DEG2RAD, deg.z * Math::DEG2RAD));
}

bool ReadLod0(const std::string& path, std::vector<Math::float3>& positions, std::vector<std::uint32_t>& indices)
{
    MeshCpuData cpu;
    MeshLoadOptions opt;
    opt.generateTangentSpace = false;
    MeshManager manager;
    if (!manager.ParseFileCpu(path, cpu, opt)) { return false; }
    for (const VertexPNTUV& v : cpu.vertices) { positions.emplace_back(v.position); }
    indices = std::move(cpu.indices);
    return !indices.empty();
}

// Extents of the LOD0 geometry turned by `deg`: x, y, z.
Math::float3 PosedExtent(const std::vector<Math::float3>& positions, const std::vector<std::uint32_t>& indices,
    const Math::float3& deg)
{
    const Math::mat4 r = RotationDeg(deg);
    Math::float3 lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
    for (const std::uint32_t i : indices)
    {
        const Math::float3 q = r.TransformPoint(positions[i]);
        lo = Math::float3(std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z));
        hi = Math::float3(std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z));
    }
    return Math::float3(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z);
}

void TestRestPose()
{
    // 1. The inverse rebuilds the same rotation, gimbal lock (y = +-90) included.
    const Math::float3 angles[] = { { 0, 0, 0 }, { 30, 90, -40 }, { 10, -90, 20 }, { 170, 45, -120 },
        { -60, 10, 80 }, { 142.45f, -49.69f, 10.58f } };
    for (const Math::float3& a : angles)
    {
        const Math::mat4 m = RotationDeg(a);
        const Math::float3 back = Math::mat4::EulerXYZRadFromRotation(m);
        Check(SameRotation(m, Math::mat4::RotationFromEulerXYZRad(back)),
            "EulerXYZRadFromRotation rebuilds (" + std::to_string(a.x) + ", " + std::to_string(a.y) + ", " +
            std::to_string(a.z) + "): got (" + std::to_string(back.x * Math::RAD2DEG) + ", " +
            std::to_string(back.y * Math::RAD2DEG) + ", " + std::to_string(back.z * Math::RAD2DEG) + "), _13 " +
            std::to_string(m.m._13) + " _21 " + std::to_string(m.m._21) + " _22 " + std::to_string(m.m._22));
    }

    // 2. ComposeYaw = the rest turn, THEN a yaw about world up (row vectors: rest * yaw).
    const Math::float3 rest(35.0f, 20.0f, -50.0f);
    Check(SameRotation(RotationDeg(restpose::ComposeYaw(rest, 70.0f)),
        RotationDeg(rest) * Math::mat4::RotationY(70.0f * Math::DEG2RAD)),
        "ComposeYaw turns the rested mesh about the vertical");

    // 3. A cup -- dome up at the centre, rim 0.3 below it -- tilted 130 degrees about X, so it lies
    // on its side and mostly upside down. Auto has to find the thin axis AND the rim.
    std::vector<Math::float3> cup;
    std::vector<std::uint32_t> cupIndices;
    constexpr int kRings = 8, kSectors = 24;
    const Math::mat4 tilt = Math::mat4::RotationX(130.0f * Math::DEG2RAD);
    cup.push_back(tilt.TransformPoint(Math::float3(0.0f, 0.3f, 0.0f)));
    for (int ring = 1; ring <= kRings; ++ring)
    {
        const float r = static_cast<float>(ring) / kRings;
        for (int k = 0; k < kSectors; ++k)
        {
            const float a = 6.2831853f * k / kSectors;
            cup.push_back(tilt.TransformPoint(Math::float3(r * std::cos(a), 0.3f * (1.0f - r * r), r * std::sin(a))));
        }
    }
    for (int k = 0; k < kSectors; ++k)
    {
        cupIndices.insert(cupIndices.end(), { 0u, static_cast<std::uint32_t>(1 + k), static_cast<std::uint32_t>(1 + (k + 1) % kSectors) });
    }
    for (int ring = 1; ring < kRings; ++ring)
    {
        for (int k = 0; k < kSectors; ++k)
        {
            const auto a = static_cast<std::uint32_t>(1 + (ring - 1) * kSectors + k);
            const auto b = static_cast<std::uint32_t>(1 + (ring - 1) * kSectors + (k + 1) % kSectors);
            const std::uint32_t c = a + kSectors, d = b + kSectors;
            cupIndices.insert(cupIndices.end(), { a, c, b, b, c, d });
        }
    }
    const std::optional<Math::float3> cupPose = restpose::Auto(cup, cupIndices);
    Check(cupPose.has_value(), "Auto finds a pose for a cup");
    const Math::mat4 posed = RotationDeg(*cupPose);
    const float apexY = posed.TransformPoint(cup[0]).y;
    float rimY = 0.0f, lowest = 1e30f;
    for (int k = 0; k < kSectors; ++k) { rimY += posed.TransformPoint(cup[1 + (kRings - 1) * kSectors + k]).y / kSectors; }
    for (const Math::float3& p : cup) { lowest = std::min(lowest, posed.TransformPoint(p).y); }
    const Math::float3 cupExtent = PosedExtent(cup, cupIndices, *cupPose);
    Check(cupExtent.y < 0.2f * std::min(cupExtent.x, cupExtent.z), "the cup lies flat: y extent " +
        std::to_string(cupExtent.y));
    Check(apexY > rimY + 0.25f, "rim down, dome up: apex " + std::to_string(apexY) + " rim " + std::to_string(rimY));
    Check(std::fabs(lowest + restpose::Lift(cup, *cupPose)) < 1.0e-5f, "the lift puts the lowest point on the pivot");

    // 4. The real shells, which came in 37-56 degrees off flat (the conch on its tip): each lies with
    // its thinnest extent vertical.
    const char* shells[] = { "models/seashells/seashells_node_scoica_01.mesh.bin",
        "models/seashells/seashells_node_scoica_02.mesh.bin", "models/seashells/seashells_node_Cylinder009.mesh.bin" };
    for (const char* shell : shells)
    {
        std::vector<Math::float3> positions;
        std::vector<std::uint32_t> indices;
        Check(ReadLod0(shell, positions, indices), std::string("reads ") + shell);
        const std::optional<Math::float3> pose = restpose::Auto(shell);
        Check(pose.has_value(), std::string("Auto finds a pose for ") + shell);
        const Math::float3 e = PosedExtent(positions, indices, *pose);
        Check(e.y <= e.x && e.y <= e.z, std::string(shell) + " lies on its broadest side: extent " +
            std::to_string(e.x) + " x " + std::to_string(e.y) + " x " + std::to_string(e.z));
    }

    // 5. The call every creation path makes. With a rest pose: the rotation is the pose turned by the
    // yaw, the height the ground plus the lift at the object's scale, x/z untouched. Without one:
    // nothing changes at all.
    const std::filesystem::path tempAsset = std::filesystem::temp_directory_path() / "intent_regression_rest.mesh.json";
    const Math::float3 shellRest(-12.5f, 0.0f, 33.0f);
    {
        std::ofstream out(tempAsset);
        out << Json{ { "geometry", shells[0] }, { "restRotationDeg", Json::array({ shellRest.x, shellRest.y, shellRest.z }) } }.dump();
    }
    Json shell = Json{ { "mesh", tempAsset.string() }, { "position", Json::array({ 1.0f, 2.0f, 3.0f }) },
        { "scale", Json::array({ 2.0f, 2.0f, 2.0f }) } };
    Check(restpose::ApplyToNewObject(shell, 40.0f, 5.0f), "a rest-posed asset is laid");
    const Math::float3 expected = restpose::ComposeYaw(shellRest, 40.0f);
    const Json& rot = shell["rotationDeg"];
    Check(SameRotation(RotationDeg(Math::float3(rot[0].get<float>(), rot[1].get<float>(), rot[2].get<float>())),
        RotationDeg(expected)), "its rotation is the pose turned by the yaw");
    const float lift = restpose::Lift(shells[0], shellRest);
    Check(lift > 0.0f && Near(shell["position"][1].get<float>(), 5.0f + 2.0f * lift),
        "its pivot sits the scaled lift above the ground: " + shell["position"].dump());
    Check(shell["position"][0].get<float>() == 1.0f && shell["position"][2].get<float>() == 3.0f,
        "and x/z stay where they were put");
    std::filesystem::remove(tempAsset);

    Json palm = Json{ { "mesh", "models/coconut_palm/coconut_palm.mesh.json" }, { "position", Json::array({ 1.0f, 2.0f, 3.0f }) },
        { "rotationDeg", Json::array({ 0.0f, 10.0f, 0.0f }) }, { "scale", Json::array({ 1.0f, 1.0f, 1.0f }) } };
    const Json before = palm;
    Check(!restpose::ApplyToNewObject(palm, 40.0f, 5.0f) && palm == before,
        "an asset without a rest pose (a palm) is left exactly as it was");
}

// mesh.json "pivot": "base" moves the model origin to where the mesh meets the ground at bake time.
// The fern_02 variants were split out of one glTF with their layout offsets baked in (the pivot
// 1.0-1.4 m beside three of them). And the option must cost nothing when off: every .bin baked
// before it existed has to stay current, or every Mesh Editor Save turns into a re-bake.
void TestPivotToBase()
{
    MeshLoadOptions palm;
    palm.wantCW = false;
    Check(MeshManager::ApplyManifestOptions("models/coconut_palm/coconut_palm.mesh.json", palm), "reads the palm manifest");
    Check(!palm.pivotToBase, "a manifest without \"pivot\" leaves it off");
    Check(!MeshManager::BinaryNeedsRebake("models/coconut_palm/coconut_palm.mesh.bin", palm),
        "a .bin baked before the option existed is still current");

    MeshLoadOptions fern;
    fern.wantCW = false;
    fern.slotFoliage = { 1.0f };
    fern.pivotToBase = true;
    const std::string out = (std::filesystem::temp_directory_path() / "intent_regression_pivot.mesh.bin").string();
    MeshManager manager;
    Check(manager.BakeToBinary("import_staging/fern_02/fern_02_2k.gltf#node:fern_02_d", out, fern),
        "bakes fern_02_d with its pivot at the base");
    std::vector<Math::float3> positions;
    std::vector<std::uint32_t> indices;
    Check(ReadLod0(out, positions, indices), "reads the baked fern back");
    float minY = 1e30f, maxY = -1e30f;
    for (const std::uint32_t i : indices) { minY = std::min(minY, positions[i].y); maxY = std::max(maxY, positions[i].y); }
    double sx = 0.0, sz = 0.0;
    int n = 0;
    for (const std::uint32_t i : indices)
    {
        if (positions[i].y <= minY + 0.05f * (maxY - minY)) { sx += positions[i].x; sz += positions[i].z; ++n; }
    }
    Check(std::fabs(minY) < 1.0e-4f, "its lowest point is at the origin's height: " + std::to_string(minY));
    Check(n > 0 && std::hypot(sx / n, sz / n) < 0.01, "and its footing is centred on the origin: " +
        std::to_string(sx / n) + ", " + std::to_string(sz / n));
    MeshLoadOptions fernOff = fern;
    fernOff.pivotToBase = false;
    Check(!MeshManager::BinaryNeedsRebake(out, fern) && MeshManager::BinaryNeedsRebake(out, fernOff),
        "the option is part of what a .bin was baked with: turning it off asks for a re-bake");
    std::filesystem::remove(out);
}

// glTF is right-handed and this engine left-handed: read as they were, the coordinates rendered every
// glTF asset as its mirror image (the_bathroom_free back to front against its Sketchfab render, owner
// 2026-10-24). One triangle written to disk says which way round the import puts things: its vertex on
// glTF's -X -- the asset's RIGHT, by the spec (front +Z, up +Y) -- must land on the engine's +X, which is
// the right of anything facing +Z here; and its front face (normal +Z) must keep the winding the PSOs
// call front (FrontCounterClockwise = FALSE: in a left-handed frame the edge cross product of a clockwise
// front face points out of it, along the normal).
void TestGltfHandedness()
{
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "intent_regression_handedness";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    // P0 origin, P1 at -X (the asset's right), P2 at +Y; indices 0, 2, 1 = counter-clockwise seen from +Z,
    // glTF's front face, with the normal +Z.
    const float positions[9] = { 0, 0, 0, -1, 0, 0, 0, 1, 0 };
    const float normals[9] = { 0, 0, 1, 0, 0, 1, 0, 0, 1 };
    const std::uint16_t triangle[4] = { 0, 2, 1, 0 }; // the last is padding to 4 bytes
    {
        std::ofstream bin(dir / "triangle.bin", std::ios::binary | std::ios::trunc);
        bin.write(reinterpret_cast<const char*>(positions), sizeof(positions));
        bin.write(reinterpret_cast<const char*>(normals), sizeof(normals));
        bin.write(reinterpret_cast<const char*>(triangle), sizeof(triangle));
    }
    {
        std::ofstream gltf(dir / "triangle.gltf", std::ios::trunc);
        gltf << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
                R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2}]}],)"
                R"("buffers":[{"uri":"triangle.bin","byteLength":80}],)"
                R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":36},)"
                R"({"buffer":0,"byteOffset":72,"byteLength":6}],)"
                R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[-1,0,0],"max":[0,1,0]},)"
                R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)"
                R"({"bufferView":2,"componentType":5123,"count":3,"type":"SCALAR"}]})";
    }
    MeshCpuData cpu;
    MeshLoadOptions opt; // the runtime load's: wantCW false
    opt.generateTangentSpace = false;
    MeshManager manager;
    Check(manager.ParseFileCpu((dir / "triangle.gltf").string(), cpu, opt) && cpu.vertices.size() == 3 &&
          cpu.indices.size() == 3, "reads the one-triangle glTF");
    if (cpu.vertices.size() != 3 || cpu.indices.size() != 3) { return; }
    const VertexPNTUV& right = cpu.vertices[1];
    Check(right.position.x > 0.99f && std::fabs(right.position.y) < 1e-4f && std::fabs(right.position.z) < 1e-4f,
        "the asset's right (glTF -X) lands on the engine's +X: (" + std::to_string(right.position.x) + ", " +
        std::to_string(right.position.y) + ", " + std::to_string(right.position.z) + ")");
    Check(cpu.vertices[2].position.y > 0.99f, "up stays up");
    const auto& a = cpu.vertices[cpu.indices[0]].position;
    const auto& b = cpu.vertices[cpu.indices[1]].position;
    const auto& c = cpu.vertices[cpu.indices[2]].position;
    const Math::float3 e1(b.x - a.x, b.y - a.y, b.z - a.z), e2(c.x - a.x, c.y - a.y, c.z - a.z);
    const Math::float3 face(e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x);
    const auto& n = cpu.vertices[0].normal;
    Check(n.z > 0.99f, "the normal still faces the front (+Z): z " + std::to_string(n.z));
    Check(face.x * n.x + face.y * n.y + face.z * n.z > 0.0f,
        "the front face is clockwise for the PSOs (its edge cross product points along the normal)");
    std::filesystem::remove_all(dir, ec);
}

// Tessy N1 (docs/tessy_plan.md): a v4 .mesh.bin keeps a v3 bake's vertices and, per (LOD x submesh),
// its triangle SET -- only the order changes, into clusters of at most 128 triangles / 256 vertices
// that never cross a submesh. Read here with a reader of the file format itself, so the check does not
// lean on the code it checks.
namespace tessytest
{
struct BinLod
{
    std::vector<std::uint32_t> idx;
    std::vector<Mesh::Submesh> subs;
    float err = 0.0f;
    std::vector<Mesh::Cluster> clusters;
};
struct Bin
{
    std::uint32_t version = 0;
    std::uint64_t srcHash = 0, optHash = 0;
    std::vector<VertexPNTUV> verts;
    std::vector<BinLod> lods;
    Mesh::Dag dag; // v5 (Tessy N7e): the cluster DAG over LOD0, when the file carries one
};
template <typename T> bool ReadVec(std::ifstream& f, std::vector<T>& v)
{
    std::uint32_t n = 0;
    f.read(reinterpret_cast<char*>(&n), 4);
    if (!f || n > (1u << 26)) { return false; }
    v.resize(n);
    f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(T)));
    return static_cast<bool>(f);
}
struct Header { std::uint32_t magic, version; std::uint64_t src, opt; std::uint32_t vertexCount, lodCount; };
static_assert(sizeof(Header) == 32, "MeshBinHeader");

bool Read(const std::string& path, Bin& out)
{
    std::ifstream f(path, std::ios::binary);
    Header h{};
    f.read(reinterpret_cast<char*>(&h), sizeof(h));
    if (!f || h.magic != 0x4253484Du || h.vertexCount == 0 || h.lodCount == 0) { return false; }
    out = Bin{};
    out.version = h.version;
    out.srcHash = h.src;
    out.optHash = h.opt;
    out.verts.resize(h.vertexCount);
    f.read(reinterpret_cast<char*>(out.verts.data()), static_cast<std::streamsize>(h.vertexCount * sizeof(VertexPNTUV)));
    out.lods.resize(h.lodCount);
    for (BinLod& l : out.lods)
    {
        std::uint32_t ic = 0, sc = 0;
        f.read(reinterpret_cast<char*>(&ic), 4);
        f.read(reinterpret_cast<char*>(&sc), 4);
        f.read(reinterpret_cast<char*>(&l.err), 4);
        l.idx.resize(ic);
        l.subs.resize(sc);
        f.read(reinterpret_cast<char*>(l.idx.data()), static_cast<std::streamsize>(ic * 4u));
        f.read(reinterpret_cast<char*>(l.subs.data()), static_cast<std::streamsize>(sc * sizeof(Mesh::Submesh)));
        if (h.version >= 4u)
        {
            std::uint32_t cc = 0;
            f.read(reinterpret_cast<char*>(&cc), 4);
            if (!f || cc > ic) { return false; }
            l.clusters.resize(cc);
            f.read(reinterpret_cast<char*>(l.clusters.data()), static_cast<std::streamsize>(cc * sizeof(Mesh::Cluster)));
        }
    }
    if (f && h.version >= 5u)
    {
        std::uint32_t hasDag = 0;
        f.read(reinterpret_cast<char*>(&hasDag), 4);
        if (f && hasDag != 0u)
        {
            return ReadVec(f, out.dag.indices) && ReadVec(f, out.dag.clusters) && ReadVec(f, out.dag.lod) &&
                   ReadVec(f, out.dag.levels) && ReadVec(f, out.dag.submeshes);
        }
    }
    return static_cast<bool>(f);
}

// The same mesh as a v3 file: no cluster blocks.
bool WriteV3(const std::string& path, const Bin& b)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    const Header h{ 0x4253484Du, 3u, b.srcHash, b.optHash, static_cast<std::uint32_t>(b.verts.size()),
                    static_cast<std::uint32_t>(b.lods.size()) };
    f.write(reinterpret_cast<const char*>(&h), sizeof(h));
    f.write(reinterpret_cast<const char*>(b.verts.data()), static_cast<std::streamsize>(b.verts.size() * sizeof(VertexPNTUV)));
    for (const BinLod& l : b.lods)
    {
        const std::uint32_t ic = static_cast<std::uint32_t>(l.idx.size()), sc = static_cast<std::uint32_t>(l.subs.size());
        f.write(reinterpret_cast<const char*>(&ic), 4);
        f.write(reinterpret_cast<const char*>(&sc), 4);
        f.write(reinterpret_cast<const char*>(&l.err), 4);
        f.write(reinterpret_cast<const char*>(l.idx.data()), static_cast<std::streamsize>(ic * 4u));
        f.write(reinterpret_cast<const char*>(l.subs.data()), static_cast<std::streamsize>(sc * sizeof(Mesh::Submesh)));
    }
    return static_cast<bool>(f);
}

// A range's triangles, each turned to start at its smallest index (the winding kept), sorted.
std::vector<std::array<std::uint32_t, 3>> Triangles(const std::vector<std::uint32_t>& idx, std::size_t first, std::size_t count)
{
    std::vector<std::array<std::uint32_t, 3>> t;
    for (std::size_t i = first; i + 2 < first + count && i + 2 < idx.size(); i += 3)
    {
        std::array<std::uint32_t, 3> a{ idx[i], idx[i + 1], idx[i + 2] };
        while (a[0] > a[1] || a[0] > a[2]) { std::rotate(a.begin(), a.begin() + 1, a.end()); }
        t.push_back(a);
    }
    std::sort(t.begin(), t.end());
    return t;
}

// Every cluster rule that holds whatever the builder: inside one submesh, covering every triangle once,
// within UE's limits, its box and wind maxima those of its own vertices. Returns the failures' count.
int CheckClusters(const Bin& b, const std::string& what)
{
    int bad = 0;
    for (std::size_t li = 0; li < b.lods.size(); ++li)
    {
        const BinLod& l = b.lods[li];
        const std::string at = what + " LOD" + std::to_string(li);
        std::size_t tris = 0;
        std::uint32_t prevEnd = 0;
        bool ordered = true, inside = true, limits = true, boxes = true, wind = true;
        for (const Mesh::Cluster& c : l.clusters)
        {
            tris += c.triCount;
            ordered = ordered && c.firstIndex >= prevEnd;
            prevEnd = c.firstIndex + c.triCount * 3u;
            bool in = false;
            for (const Mesh::Submesh& s : l.subs)
            {
                in = in || (c.firstIndex >= s.indexOffset && prevEnd <= s.indexOffset + s.indexCount);
            }
            inside = inside && in && prevEnd <= l.idx.size();
            std::vector<std::uint32_t> uniq(l.idx.begin() + c.firstIndex, l.idx.begin() + std::min<std::size_t>(prevEnd, l.idx.size()));
            std::sort(uniq.begin(), uniq.end());
            uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
            limits = limits && c.triCount >= 1u && c.triCount <= Mesh::kClusterMaxTris && uniq.size() <= Mesh::kClusterMaxVerts;
            float along = 0.0f, leaf = 0.0f;
            for (const std::uint32_t v : uniq)
            {
                const VertexPNTUV& x = b.verts[v];
                const float eps = 1e-4f;
                boxes = boxes && std::fabs(x.position.x - c.boxCenter.x) <= c.boxExtent.x + eps &&
                        std::fabs(x.position.y - c.boxCenter.y) <= c.boxExtent.y + eps &&
                        std::fabs(x.position.z - c.boxCenter.z) <= c.boxExtent.z + eps;
                along = std::max(along, static_cast<float>(x.color & 0xFFu) / 255.0f);
                leaf = std::max(leaf, static_cast<float>((x.color >> 16) & 0xFFu) / 255.0f);
            }
            wind = wind && along == c.windAlongMax && leaf == c.windLeafMax;
        }
        Check(tris * 3u == l.idx.size(), at + ": the clusters hold every triangle once (" + std::to_string(tris) + " of " +
                                             std::to_string(l.idx.size() / 3u) + ")");
        Check(ordered && inside, at + ": clusters in index order, each inside one submesh");
        Check(limits, at + ": every cluster within 1..128 triangles and 256 vertices");
        Check(boxes, at + ": every box holds its vertices");
        Check(wind, at + ": the wind maxima are the vertices' own");
        // N6: the meshlets the mesh shader emits give back exactly each cluster's triangles, in order, windings kept,
        // each within kMeshletMaxVerts unique vertices.
        Mesh::ClusterLocalTables local;
        bool meshlets = Mesh::BuildClusterLocal(l.clusters, l.idx, local) && local.clusters.size() == l.clusters.size();
        std::size_t meshletCount = 0, split = 0;
        for (std::size_t ci = 0; meshlets && ci < l.clusters.size(); ++ci)
        {
            const Mesh::Cluster& c = l.clusters[ci];
            const Mesh::ClusterLocal& cl = local.clusters[ci];
            meshlets = cl.meshletCount >= 1u && cl.firstMeshlet + cl.meshletCount <= local.meshlets.size();
            meshletCount += cl.meshletCount;
            split += cl.meshletCount > 1u ? 1u : 0u;
            std::uint32_t k = 0; // the cluster's triangle the next meshlet starts at
            for (std::uint32_t s = 0; meshlets && s < cl.meshletCount; ++s)
            {
                const Mesh::ClusterMeshlet& m = local.meshlets[cl.firstMeshlet + s];
                meshlets = m.vertCount >= 3u && m.vertCount <= Mesh::kMeshletMaxVerts && m.triCount >= 1u;
                for (std::uint32_t j = 0; meshlets && j < m.triCount; ++j, ++k)
                {
                    const std::uint32_t t = local.tris[m.triOffset + j];
                    for (std::uint32_t corner = 0; meshlets && corner < 3u; ++corner)
                    {
                        const std::uint32_t lv = (t >> (corner * 8u)) & 0xFFu;
                        meshlets = k < c.triCount && lv < m.vertCount &&
                                   local.verts[m.vertOffset + lv] == l.idx[c.firstIndex + k * 3u + corner];
                    }
                }
            }
            meshlets = meshlets && k == c.triCount;
        }
        Check(meshlets, at + ": the meshlets rebuild every cluster's triangles exactly, each within " +
                            std::to_string(Mesh::kMeshletMaxVerts) + " vertices (" +
                            std::to_string(meshletCount) + " meshlets, " + std::to_string(split) + " clusters split)");
        bad += (tris * 3u == l.idx.size() && ordered && inside && limits && boxes && wind && meshlets) ? 0 : 1;
    }
    return bad;
}

// Mean box half-diagonal of a builder's clusters over one LOD (the culling's currency: the space a
// cluster spans is what decides how many 1 m pages it is drawn into).
template <class Build>
double MeanHalfDiagonal(const Bin& b, std::size_t lod, Build build, std::size_t* clusterCount)
{
    const BinLod& l = b.lods[lod];
    std::vector<meshopt_Meshlet> ml(meshopt_buildMeshletsBound(l.idx.size(), 256, 32));
    std::vector<unsigned int> mv(l.idx.size());
    std::vector<unsigned char> mt(l.idx.size());
    const std::size_t n = build(ml.data(), mv.data(), mt.data(), l.idx.data(), l.idx.size());
    double sum = 0.0;
    for (std::size_t m = 0; m < n; ++m)
    {
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        for (unsigned int v = 0; v < ml[m].vertex_count; ++v)
        {
            const DirectX::XMFLOAT3& p = b.verts[mv[ml[m].vertex_offset + v]].position;
            const float q[3] = { p.x, p.y, p.z };
            for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], q[k]); hi[k] = std::max(hi[k], q[k]); }
        }
        sum += 0.5 * std::sqrt(double(hi[0] - lo[0]) * (hi[0] - lo[0]) + double(hi[1] - lo[1]) * (hi[1] - lo[1]) +
                               double(hi[2] - lo[2]) * (hi[2] - lo[2]));
    }
    *clusterCount = n;
    return n ? sum / double(n) : 0.0;
}
} // namespace tessytest

void TestTessyClusters()
{
    using namespace tessytest;
    const std::string palmPath = "models/coconut_palm/coconut_palm.mesh.bin";
    Bin palm;
    Check(Read(palmPath, palm), "reads " + palmPath);
    if (palm.lods.empty()) { return; }

    // 1. The upgrade of a v3 file: the same vertices and hashes, every (LOD x submesh) the same
    // triangles, the clusters valid.
    const std::string v3 = (std::filesystem::temp_directory_path() / "intent_regression_tessy_v3.mesh.bin").string();
    Check(WriteV3(v3, palm), "writes the palm as a v3 file");
    std::string report;
    Check(MeshManager::UpgradeBinaryToClusters(v3, &report), "upgrades it: " + report);
    Bin up;
    Check(Read(v3, up) && up.version == 5u, "and it reads back as v5");
    {
        std::string why;
        Check(!up.dag.clusters.empty() && tessy::ValidateDag(up.dag, &why),
              "with a cluster DAG that holds its invariants" + (why.empty() ? std::string() : ": " + why));
    }
    Check(up.verts.size() == palm.verts.size() &&
          std::memcmp(up.verts.data(), palm.verts.data(), palm.verts.size() * sizeof(VertexPNTUV)) == 0,
          "the vertices are byte for byte the same");
    Check(up.srcHash == palm.srcHash && up.optHash == palm.optHash, "the freshness hashes are kept");
    bool sameSets = up.lods.size() == palm.lods.size();
    for (std::size_t li = 0; sameSets && li < palm.lods.size(); ++li)
    {
        const BinLod& a = palm.lods[li];
        const BinLod& b = up.lods[li];
        sameSets = a.idx.size() == b.idx.size() && a.subs.size() == b.subs.size() && a.err == b.err;
        for (std::size_t s = 0; sameSets && s < a.subs.size(); ++s)
        {
            sameSets = a.subs[s].indexOffset == b.subs[s].indexOffset && a.subs[s].indexCount == b.subs[s].indexCount &&
                       Triangles(a.idx, a.subs[s].indexOffset, a.subs[s].indexCount) ==
                       Triangles(b.idx, b.subs[s].indexOffset, b.subs[s].indexCount);
        }
    }
    Check(sameSets, "every LOD's submeshes hold the same triangles, windings included");
    CheckClusters(up, "palm");
    Check(MeshManager::UpgradeBinaryToClusters(v3, &report) && report.find("already") != std::string::npos,
          "a v5 file is left as it is: " + report);
    std::filesystem::remove(v3);

    // 2. A fresh bake writes v5 with clusters and the cluster DAG.
    MeshLoadOptions fern;
    fern.wantCW = false;
    fern.slotFoliage = { 1.0f };
    const std::string baked = (std::filesystem::temp_directory_path() / "intent_regression_tessy_bake.mesh.bin").string();
    MeshManager manager;
    Check(manager.BakeToBinary("import_staging/fern_02/fern_02_2k.gltf#node:fern_02_d", baked, fern), "bakes fern_02_d");
    Bin fernBin;
    Check(Read(baked, fernBin) && fernBin.version == 5u, "the bake is v5");
    CheckClusters(fernBin, "fern bake");
    {
        std::string why;
        Check(!fernBin.dag.clusters.empty() && tessy::ValidateDag(fernBin.dag, &why),
              "the bake carries a cluster DAG that holds its invariants" + (why.empty() ? std::string() : ": " + why));
    }
    Check(!MeshManager::BinaryNeedsRebake(baked, fern), "and current");
    std::filesystem::remove(baked);

    // 3. Why the SAH builder (informational): the space its clusters span on the palm's LOD0, against
    // meshopt_buildMeshlets at the same limits.
    std::size_t nSpatial = 0, nPlain = 0;
    const double spatial = MeanHalfDiagonal(palm, 0, [&](meshopt_Meshlet* m, unsigned int* v, unsigned char* t,
        const std::uint32_t* idx, std::size_t n) {
            return meshopt_buildMeshletsSpatial(m, v, t, idx, n, &palm.verts[0].position.x, palm.verts.size(),
                                                sizeof(VertexPNTUV), 256, 32, 128, 0.5f); }, &nSpatial);
    const double plain = MeanHalfDiagonal(palm, 0, [&](meshopt_Meshlet* m, unsigned int* v, unsigned char* t,
        const std::uint32_t* idx, std::size_t n) {
            return meshopt_buildMeshlets(m, v, t, idx, n, &palm.verts[0].position.x, palm.verts.size(),
                                         sizeof(VertexPNTUV), 256, 128, 0.0f); }, &nPlain);
    std::printf("  tessy: palm LOD0 %zu tris -- spatial %zu clusters, mean half-diagonal %.3f m; plain %zu clusters, %.3f m\n",
                palm.lods[0].idx.size() / 3u, nSpatial, spatial, nPlain, plain);
}

// Tessy N7: the cluster DAG on two staged palms (a regular crown, and date_palm's leaf cards that stop halving) --
// tessy::ValidateDag's invariants (with each group's outputs sharing its error and sphere, which the builder writes,
// they make the cut exact: a group is drawn instead of its inputs exactly when its error fits); the cut's triangles
// falling as the threshold rises, from LOD0's at 0 to the roots' past every error; the fine cuts' AREA near LOD0's --
// a hole (a group dropped) or a double cover (a group and its inputs both drawn) would move it by a group's share.
void TestTessyDag()
{
    using namespace tessytest;
    for (const char* path : { "models/coconut_palm/coconut_palm.mesh.bin", "models/date_palm/date_palm.mesh.bin" })
    {
        Bin bin;
        const bool read = Read(path, bin) && !bin.lods.empty() && !bin.lods[0].clusters.empty();
        Check(read, std::string("reads ") + path + " with its clusters");
        if (!read) { continue; }
      // N7e: built twice -- edge collapses alone, and with meshopt_SimplifyPrune on every slot (whole leaf cards leave;
      // the loader prunes the foliage slots only) -- the same invariants either way.
      for (int prune = 0; prune < 2; ++prune)
      {
        tessy::DagBuildParams params;
        if (prune != 0)
        {
            uint32_t slots = 1u;
            for (const auto& s : bin.lods[0].subs) { slots = std::max(slots, s.materialSlot + 1u); }
            params.slotPrune.assign(slots, 1u);
        }
        Mesh::Dag dag;
        tessy::DagStats st;
        Check(tessy::BuildDag(bin.verts, bin.lods[0].idx, bin.lods[0].clusters, bin.lods[0].subs, params, dag, &st),
              std::string("builds the DAG of ") + path + (prune ? " (pruning)" : ""));
        std::string why;
        Check(tessy::ValidateDag(dag, &why), "it holds its invariants" + (why.empty() ? std::string() : ": " + why));
        Check(st.leafTriangles * 3u == bin.lods[0].idx.size(), "its leaves are LOD0, every triangle");
        Check(st.levels >= 2u && st.rootTriangles < st.leafTriangles, "it has levels above LOD0, the roots smaller");
        const auto area = [&](float t)
        {
            double a = 0.0;
            for (size_t i = 0; i < dag.clusters.size(); ++i)
            {
                if (!(dag.lod[i].lodError <= t && t < dag.lod[i].parentError)) { continue; }
                const Mesh::Cluster& c = dag.clusters[i];
                for (uint32_t k = 0; k < c.triCount; ++k)
                {
                    const auto& p0 = bin.verts[dag.indices[c.firstIndex + k * 3u + 0u]].position;
                    const auto& p1 = bin.verts[dag.indices[c.firstIndex + k * 3u + 1u]].position;
                    const auto& p2 = bin.verts[dag.indices[c.firstIndex + k * 3u + 2u]].position;
                    const double ux = p1.x - p0.x, uy = p1.y - p0.y, uz = p1.z - p0.z;
                    const double vx = p2.x - p0.x, vy = p2.y - p0.y, vz = p2.z - p0.z;
                    const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
                    a += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
                }
            }
            return a;
        };
        double leafArea = 0.0;
        {
            // LOD0's own area, from its index buffer.
            const std::vector<std::uint32_t>& idx = bin.lods[0].idx;
            for (size_t k = 0; k + 2 < idx.size(); k += 3)
            {
                const auto& p0 = bin.verts[idx[k]].position;
                const auto& p1 = bin.verts[idx[k + 1]].position;
                const auto& p2 = bin.verts[idx[k + 2]].position;
                const double ux = p1.x - p0.x, uy = p1.y - p0.y, uz = p1.z - p0.z;
                const double vx = p2.x - p0.x, vy = p2.y - p0.y, vz = p2.z - p0.z;
                const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
                leafArea += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
            }
        }
        const float ts[] = { 0.0f, 0.003f * st.rootError, 0.01f * st.rootError, 0.03f * st.rootError, 0.1f * st.rootError,
                             0.3f * st.rootError, st.rootError, 1e30f };
        uint64_t prev = ~0ull;
        bool falling = true, areaKept = true;
        std::string line;
        for (const float t : ts)
        {
            const uint64_t tris = tessy::DagCutTriangles(dag, t);
            const double ratio = area(t) / std::max(leafArea, 1e-12);
            falling = falling && tris <= prev;
            // Up to a tenth of the roots' error the cut is still a fine surface; past it the simplifier takes leaf
            // cards whole (the palm's roots keep a third of LOD0's area at 0.54 m), which is shrinking, not a hole.
            if (t <= 0.1f * st.rootError) { areaKept = areaKept && ratio > 0.8 && ratio < 1.2; }
            prev = tris;
            char buf[64];
            std::snprintf(buf, sizeof(buf), " %llu (%.2f)", static_cast<unsigned long long>(tris), ratio);
            line += buf;
        }
        std::printf("  tessy.dag %s%s: %u levels, %u clusters (%u roots, %u stuck groups), %.1f ms; cut tris (area / LOD0's) "
                    "at 0..%.3f m:%s\n", path, prune ? " (prune)" : "", st.levels, st.clusters, st.roots, st.stuckGroups, st.ms,
                    st.rootError, line.c_str());
        std::fflush(stdout);
        Check(tessy::DagCutTriangles(dag, 0.0f) <= st.leafTriangles && tessy::DagCutTriangles(dag, 0.0f) > 0u,
              "the cut at 0 is LOD0 or what it simplifies without error");
        Check(tessy::DagCutTriangles(dag, 1e30f) == st.rootTriangles, "past every error the cut is the roots");
        Check(falling, "the cut's triangles never grow as the threshold rises");
        Check(areaKept, "the fine cuts' area stays within 20 % of LOD0's (no hole, no double cover)");
      }
        // FoldTwins: date_palm's fronds are double-sided DUPLICATES (every triangle has a back twin at the same positions).
        // Kept as they are, meshopt sees a non-manifold sheet it never collapses; folded, the DAG simplifies one side and
        // every cluster of the sheet carries the twins of its triangles.
        if (std::strstr(path, "date_palm") != nullptr)
        {
            tessy::DagBuildParams on, off;
            off.foldTwins = false;
            Mesh::Dag dOn, dOff;
            tessy::DagStats sOn, sOff;
            tessy::BuildDag(bin.verts, bin.lods[0].idx, bin.lods[0].clusters, bin.lods[0].subs, on, dOn, &sOn);
            tessy::BuildDag(bin.verts, bin.lods[0].idx, bin.lods[0].clusters, bin.lods[0].subs, off, dOff, &sOff);
            Check(sOn.foldedTriangles > 0u && sOff.foldedTriangles == 0u, "date_palm's double-sided fronds are folded");
            const uint64_t cutOn = tessy::DagCutTriangles(dOn, 0.1f), cutOff = tessy::DagCutTriangles(dOff, 0.1f);
            std::printf("  tessy.dag date_palm folded: %llu double-sided tris; cut at 0.1 m %llu tris (%llu not folded)\n",
                        static_cast<unsigned long long>(sOn.foldedTriangles), static_cast<unsigned long long>(cutOn),
                        static_cast<unsigned long long>(cutOff));
            Check(cutOn * 2u < cutOff, "folded, the cut at 10 cm keeps under half the triangles it kept unfolded");
            // Every cluster of a folded submesh: its second half is its first half's twins -- the same positions, the
            // winding reversed. Per submesh, all of its clusters or none.
            const auto same = [&](uint32_t a, uint32_t b)
            {
                const auto& p = bin.verts[a].position;
                const auto& q = bin.verts[b].position;
                return p.x == q.x && p.y == q.y && p.z == q.z;
            };
            uint32_t foldedSubs = 0u;
            bool consistent = true;
            for (const Mesh::DagSubmesh& s : dOn.submeshes)
            {
                uint32_t mirrored = 0u;
                for (uint32_t c = s.firstCluster; c < s.firstCluster + s.clusterCount; ++c)
                {
                    const Mesh::Cluster& cl = dOn.clusters[c];
                    bool m = cl.triCount % 2u == 0u;
                    const uint32_t half = cl.triCount / 2u;
                    for (uint32_t k = 0; m && k < half; ++k)
                    {
                        const uint32_t* f = &dOn.indices[cl.firstIndex + 3u * k];
                        const uint32_t* b = &dOn.indices[cl.firstIndex + 3u * (half + k)];
                        m = same(f[0], b[0]) && same(f[2], b[1]) && same(f[1], b[2]);
                    }
                    mirrored += m ? 1u : 0u;
                }
                if (mirrored == s.clusterCount && s.clusterCount > 0u) { ++foldedSubs; }
                else if (mirrored != 0u) { consistent = false; }
            }
            Check(foldedSubs >= 1u && consistent, "a folded submesh's every cluster carries its triangles' twins");
        }
    }
}

// A leaf card is a two-sided alpha cutout whose cutout removes materialgen::kLeafCutShare of its
// surface or more. The flags alone made the_bathroom_free's curtains, doors and towels leaf cards
// that swayed indoors; the old rule would fail section 3.
void TestLeafCards()
{
    // 1. The measurement: a unit quad over a 100 x 100 alpha whose left 30 columns are cut, then the
    // same quad with its UVs running 0..2 (the texture repeats -- still 30 %).
    MeshCpuData quad;
    const auto vertex = [](float x, float y, float u, float v)
    {
        VertexPNTUV out{};
        out.position = { x, y, 0.0f };
        out.uv = { u, v };
        return out;
    };
    quad.vertices = { vertex(0, 0, 0, 0), vertex(1, 0, 1, 0), vertex(1, 1, 1, 1), vertex(0, 1, 0, 1),
        vertex(0, 0, 0, 0), vertex(1, 0, 2, 0), vertex(1, 1, 2, 2), vertex(0, 1, 0, 2) };
    quad.indices = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
    quad.submeshes = { { 0, 6, 0 }, { 6, 6, 1 } };
    assets::AlphaImage alpha;
    alpha.width = alpha.height = 100;
    alpha.alpha.assign(100 * 100, 255);
    for (size_t y = 0; y < 100; ++y) { for (size_t x = 0; x < 30; ++x) { alpha.alpha[y * 100 + x] = 0; } }
    const float once = materialgen::MeasureCutShare(quad, 0, alpha, 0.5f);
    const float tiled = materialgen::MeasureCutShare(quad, 1, alpha, 0.5f);
    Check(std::fabs(once - 0.30f) < 0.01f, "a quad over a 30 %-cut alpha measures 30 %: " + std::to_string(once));
    Check(std::fabs(tiled - 0.30f) < 0.01f, "and with its texture repeated twice, still 30 %: " + std::to_string(tiled));
    Check(materialgen::MeasureCutShare(quad, 2, alpha, 0.5f) < 0.0f, "a submesh that is not there is not measured");

    // 2. The rule. The flags first, then the measurement.
    GltfMaterialDesc card;
    card.valid = true;
    card.materialIndex = 3;
    card.doubleSided = true;
    card.alphaMask = true;
    card.albedoPath = "leaf.png";
    Check(materialgen::DecideLeafCard(card, 0.30f).leaf, "a two-sided cutout that cuts 30 % away is a leaf card");
    Check(!materialgen::DecideLeafCard(card, 0.05f).leaf, "one that cuts 5 % away is a surface");
    Check(materialgen::DecideLeafCard(card, -1.0f).leaf, "one that cannot be measured keeps its flags' verdict");
    GltfMaterialDesc single = card;
    single.doubleSided = false;
    Check(!materialgen::DecideLeafCard(single, 0.6f).leaf, "a single-sided cutout is a surface however much it cuts");
    GltfMaterialDesc opaque = card;
    opaque.alphaMask = false;
    Check(!materialgen::DecideLeafCard(opaque, 0.6f).leaf, "an opaque material is a surface");

    // 3. The staged sources it was measured on (import_staging/ is per machine; a missing folder is
    // said, not passed).
    const auto verdictOf = [](const std::vector<materialgen::LeafVerdict>& all, const char* material)
    {
        for (const materialgen::LeafVerdict& v : all) { if (v.name == material) { return v; } }
        return materialgen::LeafVerdict{};
    };
    const auto staged = [](const char* path)
    {
        const bool there = std::filesystem::exists(path);
        if (!there) { std::printf("  (leaf cards: %s is not staged here, not checked)\n", path); }
        return there;
    };
    if (staged("import_staging/fern_02/fern_02_2k.gltf"))
    {
        const auto fern = materialgen::ClassifyLeafCards("import_staging/fern_02/fern_02_2k.gltf");
        Check(verdictOf(fern, "fern_02").leaf, "fern_02 is a leaf card: " + verdictOf(fern, "fern_02").reason);
    }
    if (staged("import_staging/curly_palm/scene.gltf"))
    {
        const auto curly = materialgen::ClassifyLeafCards("import_staging/curly_palm/scene.gltf");
        Check(verdictOf(curly, "Tree_1Mat").leaf, "curly_palm's fronds are leaf cards: " + verdictOf(curly, "Tree_1Mat").reason);
        Check(!verdictOf(curly, "Tree_2Mat").leaf, "its single-sided frond boot is not: " + verdictOf(curly, "Tree_2Mat").reason);
        Check(!verdictOf(curly, "Tree_0Mat").leaf, "nor its trunk: " + verdictOf(curly, "Tree_0Mat").reason);
    }
    if (staged("import_staging/the_bathroom_free/scene.gltf"))
    {
        const auto bathroom = materialgen::ClassifyLeafCards("import_staging/the_bathroom_free/scene.gltf");
        for (const char* material : { "Fabric", "Door_and_windows" })
        {
            const materialgen::LeafVerdict v = verdictOf(bathroom, material);
            Check(v.candidate && v.cutShare >= 0.0f && !v.leaf,
                std::string("the bathroom's ") + material + " is a measured surface: " + v.reason);
        }
        bool anyLeaf = false;
        for (const materialgen::LeafVerdict& v : bathroom) { anyLeaf = anyLeaf || v.leaf; }
        Check(!anyLeaf, "nothing in a bathroom is a leaf card");

        // Glass (thinTranslucent) is decided per NODE: "Cups" is one atlas for the mugs and the
        // tumblers, and only its transmission map says which texels are glass.
        const std::string gltf = "import_staging/the_bathroom_free/scene.gltf";
        const materialgen::GlassVerdict tumbler = materialgen::ClassifyGlass(gltf + "#node:Cup_glass_1", -1);
        Check(tumbler.glass && tumbler.split && tumbler.glassShare > 0.9f,
            "the glass tumbler is glass, its cutout keeping a sliver opaque: " + tumbler.reason);
        const materialgen::GlassVerdict brush = materialgen::ClassifyGlass(gltf + "#node:Cup_glass_2", -1);
        Check(brush.glass && brush.split && brush.glassShare > 0.1f && brush.glassShare < 0.3f,
            "the second tumbler is a fifth glass, the rest opaque: " + brush.reason);
        const materialgen::GlassVerdict mug = materialgen::ClassifyGlass(gltf + "#node:Cup_Ceramic_1", -1);
        Check(!mug.glass && mug.glassShare == 0.0f, "a ceramic mug of the same material is not glass: " + mug.reason);
        const materialgen::GlassVerdict pane = materialgen::ClassifyGlass(gltf + "#node:Wall_corner_shelf", 1);
        Check(pane.glass && !pane.split, "the corner shelf's pane is all glass: " + pane.reason);
        Check(!materialgen::ClassifyGlass(gltf + "#node:Wall_corner_shelf", 0).glass, "and its frame is not");

        // The bake drops a triangle lying under an earlier one of its group in the same plane
        // (MeshManager DropCoplanarDuplicates): the corner shelf carries its niche ceiling twice --
        // 352 triangles authored, 2 of them the second copy, which z-fought the first under DLSS
        // jitter. Wall_Dam1_long's near-duplicates sit ~0.9 mm apart: no tie, all kept.
        const auto lod0Triangles = [](const std::string& path, size_t group) -> size_t
        {
            MeshCpuData cpu;
            MeshLoadOptions options;
            options.generateTangentSpace = false;
            MeshManager parser;
            if (!parser.ParseFileCpu(path, cpu, options) || group >= cpu.submeshes.size()) { return 0; }
            return cpu.submeshes[group].indexCount / 3;
        };
        const size_t shelf = lod0Triangles(gltf + "#node:Wall_corner_shelf.001", 0);
        Check(shelf == 350, "the corner shelf bakes without its duplicated niche ceiling (350 of 352): " + std::to_string(shelf));
        const size_t damaged = lod0Triangles(gltf + "#node:Wall_Dam1_long.001", 0);
        Check(damaged == 1095, "a wall whose near-copies are 0.9 mm apart keeps all 1095: " + std::to_string(damaged));
    }
}

// `intent_regression --rest-pose <mesh.json>...` prints the automatic rest pose of each asset's
// geometry -- the numbers the Mesh Editor's "Lay flat (auto)" writes -- and the lift that goes with it.
int PrintRestPoses(int count, char** paths)
{
    int failures = 0;
    for (int i = 0; i < count; ++i)
    {
        std::ifstream file(paths[i]);
        const Json asset = Json::parse(file, nullptr, false, true);
        const std::string geometry = asset.is_object() ? asset.value("geometry", std::string()) : std::string();
        const std::optional<Math::float3> pose = restpose::Auto(geometry);
        if (!pose)
        {
            std::printf("%s: cannot read geometry '%s'\n", paths[i], geometry.c_str());
            ++failures;
            continue;
        }
        std::printf("%s: \"restRotationDeg\": [%.2f, %.2f, %.2f]  lift %.4f m\n", paths[i], pose->x, pose->y,
            pose->z, restpose::Lift(geometry, *pose));
    }
    return failures;
}

// `intent_regression --dump <level.json> <gbnf-out> <prompt-out>` writes the grammar and
// the system prompt this editor would send for a REAL level. It exists so the contract
// can be exercised against a live llama-server with the exact bytes the editor uses --
// a hand-retyped approximation would test a different contract than the one that ships.
int DumpForLevel(const char* levelPath, const char* gbnfOut, const char* promptOut)
{
    EditorSceneDocument document;
    if (!document.LoadFromLevelFile(levelPath))
    {
        std::fprintf(stderr, "FAIL: cannot load %s\n", levelPath);
        return 1;
    }
    AssetRegistry assets;
    assets.Refresh();

    // The editor's own settings, for the one thing in the prompt that comes from outside
    // the level: which model file is loaded. Dumping without it would produce a prompt that
    // differs from the shipping one in the paragraph telling the model what it is -- and a
    // dump that differs from what ships is the thing this mode exists to avoid.
    std::string modelName;
    if (std::ifstream state("editor_state.json"); state)
    {
        try
        {
            const Json root = Json::parse(state);
            const auto editor = root.find("levelEditor");
            if (editor != root.end() && editor->is_object())
            {
                modelName = intentprompt::ModelNameFromPath(
                    LlmIntentSource::LoadSettings(*editor).modelPath);
            }
        }
        catch (const std::exception&)
        {
            // A settings file nobody can parse is not a reason to refuse a dump.
        }
    }

    const intentschema::Vocabulary vocabulary = intentschema::BuildVocabulary(document, assets);
    const std::string gbnf = intentschema::BuildGbnf(vocabulary);
    const std::string prompt =
        intentprompt::BuildSystemPrompt(document, assets, vocabulary, modelName);
    std::printf("dump: model in the prompt = %s\n",
        modelName.empty() ? "(none configured)" : modelName.c_str());

    const auto write = [](const char* path, const std::string& text) -> bool
    {
        std::FILE* file = nullptr;
        if (fopen_s(&file, path, "wb") != 0 || !file)
        {
            return false;
        }
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
        return true;
    };
    if (!write(gbnfOut, gbnf) || !write(promptOut, prompt))
    {
        std::fprintf(stderr, "FAIL: cannot write dump files\n");
        return 1;
    }

    std::printf("level %s: %zu objects, %zu filter names, %zu spawnable assets\n",
        levelPath, document.Objects().size(), vocabulary.needles.size(), vocabulary.assets.size());
    std::printf("grammar %zu bytes -> %s\n", gbnf.size(), gbnfOut);
    std::printf("prompt  %zu bytes -> %s\n", prompt.size(), promptOut);
    return 0;
}

// `intent_regression --stream <endpoint> <phrase>` sends ONE chat request through the
// editor's own LlmIntentSource and reports how the answer arrived: when the first piece
// landed, and how many pieces there were.
//
// It exists because the chat had no headless path at all, and the thing most worth proving
// about it cannot be proved by reading the code -- whether the answer is delivered as it is
// generated or in one lump at the end. With "stream": false the first byte arrives with the
// last, and every second until then looks like a hang. One arrival for the whole answer is
// a FAILURE here, not a pass.
//
// Needs a llama-server already running; it is not part of the gate for that reason.
int StreamProbe(const char* endpoint, const char* phrase)
{
    LlmIntentSettings settings;
    settings.endpoint = endpoint;
    settings.autoStart = false;          // talk to whatever is already there
    settings.modelPath = "probe";        // Available() only checks these are set
    settings.serverExe = "probe";
    LlmIntentSource model(std::move(settings));

    const std::string prompt =
        std::string("<|im_start|>system\nYou are a helpful assistant embedded in a "
            "DirectX 12 game engine's level editor. Answer concisely, in the language the "
            "user writes in.<|im_end|>\n<|im_start|>user\n") + phrase +
        "<|im_end|>\n<|im_start|>assistant\n";

    std::printf("streaming probe: \"%s\" -> %s\n", phrase, endpoint);
    const auto start = std::chrono::steady_clock::now();
    model.BeginFreeform(prompt, 0.7f, 4096);

    const auto elapsed = [&start]()
    {
        return std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start).count();
    };

    double firstPieceSec = -1.0;
    std::size_t arrivals = 0;
    std::size_t lastSize = 0;
    std::string text;
    std::string error;
    bool truncated = false;
    for (;;)
    {
        const IntentParseState state = model.PollFreeform(text, error, truncated);
        const std::size_t size = model.FreeformPartial().size();
        if (size != lastSize)
        {
            if (firstPieceSec < 0.0)
            {
                firstPieceSec = elapsed();
            }
            lastSize = size;
            ++arrivals;
        }
        if (state == IntentParseState::Ready || state == IntentParseState::Failed)
        {
            const double total = elapsed();
            if (state == IntentParseState::Failed)
            {
                std::printf("FAILED after %.1fs: %s\n", total, error.c_str());
                return 1;
            }
            std::printf("  first piece at : %.1fs\n", firstPieceSec);
            std::printf("  whole answer at: %.1fs\n", total);
            std::printf("  arrivals       : %zu\n", arrivals);
            std::printf("  answer chars   : %zu\n", text.size());
            if (arrivals <= 1)
            {
                std::puts("FAIL: the answer arrived in ONE piece -- that is not streaming");
                return 1;
            }
            std::printf("PASS: answer arrived in %zu pieces, the first %.0f%% of the way in\n",
                arrivals, firstPieceSec / (total > 0.0 ? total : 1.0) * 100.0);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));   // a frame
    }
}

// `intent_regression --talk <prompt-file> <answer-file> [max-tokens]` holds ONE turn of a
// conversation with the model editor_state.json is configured for, and times it.
//
// THE PROMPT FILE IS THE WHOLE PROMPT, ChatML markers and all, in UTF-8. The caller owns the
// conversation and appends each answer to it by hand, which is deliberate twice over: a
// Windows command line cannot carry Cyrillic through reliably, and a multi-turn discussion
// needs its history byte-identical under the caller's control -- that is what the server's
// prefix cache keys on, and it is the difference between a 20 s turn and a 3 s one.
//
// Unlike --stream, this prints what the model actually SAID. --stream answers "do tokens
// arrive in pieces"; this one answers "what does this model know", so the text is the point.
int TalkProbe(const char* promptFile, const char* answerFile, int maxTokens)
{
    std::ifstream in(promptFile, std::ios::binary);
    if (!in)
    {
        std::printf("cannot open prompt file: %s\n", promptFile);
        return 2;
    }
    const std::string prompt((std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>());
    in.close();

    // The editor's own settings, so this talks to the same weights on the same endpoint with
    // the same gpuLayers. Reading them beats retyping them: a probe that quietly differs from
    // the editor measures a configuration nobody runs.
    LlmIntentSettings settings;
    {
        std::ifstream state("editor_state.json", std::ios::binary);
        if (state)
        {
            Json json = Json::parse(state, nullptr, false);
            if (!json.is_discarded())
            {
                const auto it = json.find("levelEditor");
                if (it != json.end() && it->is_object())
                {
                    settings = LlmIntentSource::LoadSettings(*it);
                }
            }
        }
    }
    settings.autoStart = true;
    // Said now rather than discovered by waiting. editor_state.json is read by a RELATIVE
    // path, so a probe started from another directory gets defaults -- no model path, and
    // then three minutes of polling for a server nobody asked to start.
    if (settings.modelPath.empty() || settings.serverExe.empty())
    {
        std::puts("no model configured -- run this from the repository root, where "
            "editor_state.json is");
        return 2;
    }

    LlmIntentSource model(std::move(settings));
    const auto start = std::chrono::steady_clock::now();
    const auto elapsed = [&start]()
    {
        return std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start).count();
    };

    // EnsureServerReady polls rather than waits -- the editor has frames to draw while a
    // 38 GB model loads, and this tool inherits that. So the waiting happens here.
    std::string status;
    while (!model.EnsureServerReady(status))
    {
        if (elapsed() > 180.0)
        {
            std::printf("server never came up after %.0fs: %s\n", elapsed(), status.c_str());
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    const double serverSec = elapsed();
    std::printf("server ready at : %.1fs\n", serverSec);
    std::printf("prompt chars    : %zu (~%zu tokens at 3 chars/token)\n",
        prompt.size(), prompt.size() / 3);

    model.BeginFreeform(prompt, 0.7f, maxTokens);

    double firstPieceSec = -1.0;
    std::size_t lastSize = 0;
    std::string text;
    std::string error;
    bool truncated = false;
    for (;;)
    {
        const IntentParseState state = model.PollFreeform(text, error, truncated);
        const std::size_t size = model.FreeformPartial().size();
        if (size != lastSize)
        {
            if (firstPieceSec < 0.0)
            {
                firstPieceSec = elapsed();
            }
            lastSize = size;
        }
        if (state == IntentParseState::Ready || state == IntentParseState::Failed)
        {
            const double total = elapsed();
            if (state == IntentParseState::Failed)
            {
                std::printf("FAILED after %.1fs: %s\n", total, error.c_str());
                return 1;
            }
            std::ofstream out(answerFile, std::ios::binary);
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
            out.close();

            // The two halves are worth separating. Time to the first token is PREFILL -- it
            // scales with the prompt and is nearly free on a cache hit; everything after is
            // generation, which scales with the answer and never gets cheaper.
            std::printf("first token at  : %.1fs (prefill %.1fs)\n",
                firstPieceSec, firstPieceSec - serverSec);
            std::printf("answer done at  : %.1fs\n", total);
            std::printf("answer chars    : %zu%s\n", text.size(),
                truncated ? "   TRUNCATED -- raise max-tokens" : "");
            const double genSec = total - firstPieceSec;
            if (genSec > 0.0)
            {
                // Characters, because the server reports no token count on this path. Three
                // chars per token is what the editor itself budgets mixed Russian and
                // English with, so the derived figure is comparable with its numbers.
                std::printf("generation      : %.1fs, %.0f chars/s (~%.1f tok/s)\n",
                    genSec, text.size() / genSec, text.size() / genSec / 3.0);
            }
            std::printf("written to      : %s\n", answerFile);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}

// ----------------------------------------------------- undo restores what was there
//
// docs/bug_review_2026-10-01.md. Commands whose Undo put back something other than what was
// there. Each was right for the case its author tried -- a real change to a key the object
// carried -- and wrong for the ones nobody tried: asking for the state the object already had,
// and a key the object did not carry at all because its mesh asset supplies it.

void TestShowingWhatIsShownUndoesToShown(const EditorActionContext& envActionCtx)
{
    EditorContext& ctx = envActionCtx.editor;
    EditorCommandStack stack;
    std::string status;
    const auto enabled = [&ctx](uint64_t id) { return ctx.document.Find({ id })->enabled; };

    // The command alone. Undo applied !enabled, which is the state before only when Execute
    // really flipped it: "show" on a shown palm, Ctrl+Z, and the palm was hidden.
    ctx.document.Find({ 1 })->enabled = true;
    Check(stack.Execute(ctx, std::make_unique<SetEnabledCommand>(EditorObjectId{ 1 }, true)), "show runs");
    stack.Undo(ctx);
    Check(enabled(1), "show on a shown object, then undo: still shown");
    ctx.document.Find({ 1 })->enabled = false;
    Check(stack.Execute(ctx, std::make_unique<SetEnabledCommand>(EditorObjectId{ 1 }, false)), "hide runs");
    stack.Undo(ctx);
    Check(!enabled(1), "hide on a hidden object, then undo: still hidden");
    // A real change still round-trips, and Redo does not move the point Undo returns to.
    ctx.document.Find({ 1 })->enabled = true;
    stack.Execute(ctx, std::make_unique<SetEnabledCommand>(EditorObjectId{ 1 }, false));
    stack.Undo(ctx);
    Check(enabled(1), "hide then undo: shown again");
    stack.Redo(ctx);
    Check(!enabled(1), "redo: hidden again");
    stack.Undo(ctx);
    Check(enabled(1), "a second undo still returns to shown");

    // The Outliner's eye runs setEnabled over the whole selection: here a shown palm, the ocean
    // (shown) and a hidden palm. Only the hidden palm has anything to change. Before, the shown
    // palm got a no-op command, the environment entity's no-op edit refused to run, the fold rolled
    // back -- and the rollback's inverted Undo HID the palm that had been shown all along. (This was
    // the sun until the Time of Day replaced the Directional Light: the clock has no on/off.)
    stack.Clear();
    ctx.document.Find({ 1 })->enabled = true;
    ctx.document.Find({ 2 })->enabled = false;
    const std::vector<EditorObjectId> mixed{ EditorObjectId{ 1 }, EditorObjectId{ 903 }, EditorObjectId{ 2 } };
    Check(RunEditorAction(envActionCtx, stack, MakeActionIntent("setEnabled", Json{ { "enabled", true } }),
        mixed, status), "showing a mixed selection runs: " + status);
    Check(enabled(1) && enabled(2), "both palms are shown");
    Check(stack.HistorySize() == 1, "as one undo entry");
    stack.Undo(ctx);
    Check(enabled(1), "undo leaves the palm that was shown, shown");
    Check(!enabled(2), "and hides the one that was hidden");

    // Nothing to change is said, and nothing is recorded.
    ctx.document.Find({ 2 })->enabled = true;
    stack.Clear();
    Check(!RunEditorAction(envActionCtx, stack, MakeActionIntent("setEnabled", Json{ { "enabled", true } }),
        { EditorObjectId{ 1 }, EditorObjectId{ 2 } }, status), "showing what is all shown does nothing");
    Check(status == "Already shown", "and says so: " + status);
    Check(stack.HistorySize() == 0, "and records nothing");
}

// "Give it this material" means every slot, and Undo gives back the keys the object had: an
// ABSENT key stays absent, so what the mesh asset supplies is inherited again rather than frozen
// into an override (an empty one, which then shadowed the asset for good once saved).
void TestWholeObjectMaterial(const EditorActionContext& actionCtx)
{
    EditorSceneDocument document;
    document.Objects().push_back(MakeMeshWithKey(1, "Box", "mesh", "models/box/box.mesh.json", {}));
    document.Objects().push_back(MakeMeshWithKey(2, "Tent", "mesh", "models/tent/tent.mesh.json", {}));
    EditorObject explicitEmpty = MakeMeshWithKey(3, "Box_002", "mesh", "models/box/box.mesh.json", {});
    explicitEmpty.properties["material"] = "";
    document.Objects().push_back(explicitEmpty);
    EditorObject ownList = MakeMeshWithKey(4, "Tent_002", "mesh", "models/tent/tent.mesh.json", {});
    ownList.properties["materials"] = Json::array({ "tent_0", "bronze", "tent_2" });
    document.Objects().push_back(ownList);
    EditorSelection selection;
    EditorContext ctx{ actionCtx.editor.renderer, actionCtx.editor.scene, actionCtx.editor.levelManager,
        document, selection };
    EditorCommandStack stack;
    const auto own = [&document](uint64_t id) -> const Json& { return document.Find({ id })->properties; };
    const auto effective = [&document](uint64_t id)
    {
        return SceneObjectFactory::ResolveMeshAsset(EditorSceneDocument::ObjectToJson(*document.Find({ id })));
    };

    // A one-slot box that inherits bronze from models/box/box.mesh.json.
    Check(effective(1).value("material", "") == "bronze", "the box inherits bronze from its asset");
    Check(stack.Execute(ctx, std::make_unique<SetMaterialCommand>(EditorObjectId{ 1 }, "tent_0")), "assign runs");
    Check(effective(1).value("material", "") == "tent_0", "the box takes the new material");
    Check(!own(1).contains("materials"), "a one-slot box is given no slot list");
    stack.Undo(ctx);
    Check(!own(1).contains("material"), "undo removes the key the box never had, not an empty override");
    Check(effective(1).value("material", "") == "bronze", "so bronze is inherited again");

    // An explicit empty material is a value, and comes back as one.
    stack.Execute(ctx, std::make_unique<SetMaterialCommand>(EditorObjectId{ 3 }, "tent_0"));
    stack.Undo(ctx);
    Check(own(3).contains("material") && own(3)["material"] == "", "an explicit empty material comes back as it was");

    // The tent inherits a three-slot list. The scalar alone changed nothing on screen: the factory
    // hands the list to the slots and never reads the scalar.
    stack.Execute(ctx, std::make_unique<SetMaterialCommand>(EditorObjectId{ 2 }, "bronze"));
    {
        std::unique_ptr<RenderableObjectBase> runtime =
            SceneObjectFactory::CreateStaticMeshFromJson(EditorSceneDocument::ObjectToJson(*document.Find({ 2 })));
        GBufferRenderable* gb = runtime ? runtime->As<GBufferRenderable>() : nullptr;
        Check(gb != nullptr, "the tent builds");
        for (size_t slot = 0; slot < 3; ++slot)
        {
            Check(gb->SlotPreset(slot) == "bronze",
                "every tent slot draws bronze, slot " + std::to_string(slot) + " has '" + gb->SlotPreset(slot) + "'");
        }
    }
    stack.Undo(ctx);
    Check(!own(2).contains("material") && !own(2).contains("materials"), "undo leaves the tent with neither key");
    Check(effective(2)["materials"] == Json::array({ "tent_0", "tent_1", "tent_2" }),
        "so the asset's list is inherited again");

    // An object's own list is replaced slot for slot, and undo returns it exactly.
    stack.Execute(ctx, std::make_unique<SetMaterialCommand>(EditorObjectId{ 4 }, "bronze"));
    Check(own(4)["materials"] == Json::array({ "bronze", "bronze", "bronze" }), "an own list becomes bronze in every slot");
    stack.Undo(ctx);
    Check(own(4)["materials"] == Json::array({ "tent_0", "bronze", "tent_2" }), "undo returns the exact list");
    Check(!own(4).contains("material"), "without a scalar it never had");
    stack.Redo(ctx);
    Check(own(4)["materials"] == Json::array({ "bronze", "bronze", "bronze" }), "redo assigns it again");
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // A Debug assert or abort() is a line on stderr and exit 3, never the CRT's "Debug Error!" window: this tool runs
    // unattended, and that window landed on the owner's screen (2026-11-27, an assert in a new test).
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    if (argc == 5 && std::string(argv[1]) == "--dump")
    {
        return DumpForLevel(argv[2], argv[3], argv[4]);
    }
    if (argc >= 3 && std::string(argv[1]) == "--rest-pose")
    {
        return PrintRestPoses(argc - 2, argv + 2);
    }
    if (argc == 4 && std::string(argv[1]) == "--stream")
    {
        return StreamProbe(argv[2], argv[3]);
    }
    if ((argc == 4 || argc == 5) && std::string(argv[1]) == "--talk")
    {
        return TalkProbe(argv[2], argv[3], argc == 5 ? std::atoi(argv[4]) : 8192);
    }
    if (argc == 3 && std::string(argv[1]) == "--job-parent")
    {
        return JobParent(argv[2]);
    }
    std::puts("Intent regression: editor command layer");
    try
    {
        TestRegistryIntegrity();
        TestQueryListIntegrity();
        TestParamsCannotBeInvented();
        std::puts("Intent regression: registry and parameter typing OK");

        GrammarIntentSource grammar;
        EditorSceneDocument document = MakePalmDocument();
        TestGrammarDeclinesRatherThanGuesses(grammar, document);
        TestGrammarEmitsOnlyRealActions(grammar, document);
        TestGrammarSentenceShapes(grammar, document);
        std::puts("Intent regression: grammar OK");

        auto renderer = std::make_unique<Renderer>();
        auto scene = std::make_unique<Scene>();
        LevelManager levels;
        EditorSelection selection;
        EditorContext ctx{ *renderer, *scene, levels, document, selection };

        AssetRegistry assets;
        assets.Refresh();
        EditorExtensionRegistry extensions;
        EditorExtensionRegistry::RegisterBuiltins(extensions);
        const EditorActionContext actionCtx{ ctx, assets, extensions };

        TestSelectorReachesTheSameObjectsAsSearch(actionCtx, grammar);
        TestSelectedZoneMeansItsArea(actionCtx);
        TestWholeLevelIsRefusedEvenIfAnIntentAsksForIt(actionCtx);
        TestAssetResolution(actionCtx, grammar);
        TestPreviewDescribesWhatRuns(actionCtx);
        TestGroupsAreFilterable(actionCtx);
        TestNarrowingsCannotEvaporate(actionCtx);
        TestVocabularyOffersNothingUnreachable(document, assets);
        TestTheModelSeesAZoneItJustMade(document, assets);
        TestRefusalsNameTheRealReason(actionCtx);
        std::puts("Intent regression: selector, assets and refusals OK");

        TestOnePhraseIsOneUndo(actionCtx, grammar);
        TestMcpDrivesTheSameRoad(actionCtx);
        TestPhysicsRoad(actionCtx);
        TestTransforms(actionCtx, grammar);
        TestRandomizeIsVariedAndDeterministic(actionCtx);
        TestReplace(actionCtx, grammar);
        TestSpawnPlacement(actionCtx);
        TestPlaceIsExact(actionCtx);
        TestBuoyancyIsAFlagThatUndoes(actionCtx);
        TestCastShadowIsAFlagThatUndoes(actionCtx);
        TestRenderStateHandOver(); // R7.1
        TestWorldTablesForgetAnObject(); // R7.2b, R7.2c
        TestPhysicsHearsTheObject(); // R7.2c
        TestTheFrameTableIsWhole(); // R8.2
        TestEditorRaceTracks(actionCtx);
        TestRaceCourseAndBot(actionCtx);
        TestJobs(actionCtx); // gameplay plan J2
        TestJobsInTheEditor(actionCtx); // gameplay plan J3
        TestNightLampLabels();          // gameplay plan J5: the lamps a player buys, the tent
        TestLightsForSale(actionCtx);
        TestTentSleep(actionCtx);
        TestFinds(actionCtx); // gameplay plan J8
        TestCargo(); // gameplay plan J6
        TestSalvage(actionCtx); // gameplay plan J7
        TestChase(); // gameplay plan J9
        TestNightLampsSwitch();
        {
            // Plan L: the palm document with two lamps beside it (the palm one has no environment).
            EditorSceneDocument lampDocument = MakePalmDocument();
            EditorObject point;
            point.id.value = 920;
            point.type = "pointLight";
            point.name = "Porch Light";
            point.properties = Json{ { "enabled", true }, { "position", Json::array({ 1.0, 2.0, 3.0 }) },
                                     { "radius", 6.0 }, { "luminousFluxLm", 3000.0 } };
            lampDocument.Environment().push_back(point);
            EditorObject spot = point;
            spot.id.value = 921;
            spot.type = "spotLight";
            spot.name = "Street Light";
            spot.properties["range"] = 14.0;
            spot.properties["name"] = "ring spot 3"; // the level's own name; the entity is labelled by type and index
            lampDocument.Environment().push_back(spot);
            EditorSelection lampSelection;
            EditorContext lampCtx{ *renderer, *scene, levels, lampDocument, lampSelection };
            const EditorActionContext lampActionCtx{ lampCtx, assets, extensions };
            TestLampsComeOnAtNight(lampActionCtx);
            TestLightsForSaleInTheEditor(lampActionCtx); // gameplay plan J5
            TestMoveReachesLights(lampActionCtx);
            TestSetLightRetunes(lampActionCtx);
            TestAddLightsIsExact(lampActionCtx);
        }
        TestSurfaceAndColourUndo(actionCtx);
        TestRestPose();
        TestPivotToBase();
        TestGltfHandedness();
        TestTessyClusters();
        TestTessyDag();
        TestLeafCards();
        TestSpawnJoinsTheGroupItsKindUses(actionCtx);
        TestTheWholeScatterPhrase(actionCtx);
        TestWholeObjectMaterial(actionCtx);
        std::puts("Intent regression: actions OK");

        // The environment family runs on its own document: the palm document has no
        // environment entities, and a test that silently finds nothing proves nothing.
        // Placement runs on its own scattered document: the palm document has everything
        // on one line, where "distribute along x" has nothing to prove.
        {
            EditorSceneDocument placementDocument = MakeScatteredDocument();
            EditorSelection placementSelection;
            EditorContext placementCtx{ *renderer, *scene, levels, placementDocument,
                placementSelection };
            const EditorActionContext placementActionCtx{ placementCtx, assets, extensions };
            TestAlignSharesOneAxisOnly(placementActionCtx);
        }
        {
            EditorSceneDocument placementDocument = MakeScatteredDocument();
            EditorSelection placementSelection;
            EditorContext placementCtx{ *renderer, *scene, levels, placementDocument,
                placementSelection };
            const EditorActionContext placementActionCtx{ placementCtx, assets, extensions };
            TestDistributeOrdersBeforeSpacing(placementActionCtx);
        }
        {
            EditorSceneDocument placementDocument = MakeScatteredDocument();
            EditorSelection placementSelection;
            EditorContext placementCtx{ *renderer, *scene, levels, placementDocument,
                placementSelection };
            const EditorActionContext placementActionCtx{ placementCtx, assets, extensions };
            TestSnapLeavesHeightAloneByDefault(placementActionCtx);
        }
        std::puts("Intent regression: align/distribute/snap OK");

        TestIsolateShowsAsWellAsHides(actionCtx, grammar);
        TestFrameMovesTheCameraAndNothingElse(actionCtx, grammar);
        TestSelectSimilarReadsTheSelection(actionCtx, grammar);
        std::puts("Intent regression: isolate/frame/similar OK");

        TestQuestionsAnswerWithoutChangingAnything(actionCtx, grammar);
        std::puts("Intent regression: questions OK");

        TestEnvironmentSettingsAreEnumeratedFromTheLevel();
        TestOldSunBecomesTheTimeOfDay();
        TestAnOldLevelIsReadAsTodays(); // R9.5
        TestALevelKeyOfAnotherTypeDoesNotEndTheEditor(*scene); // R9.6b
        {
            EditorSceneDocument envDocument = MakeEnvironmentDocument();
            EditorSelection envSelection;
            EditorContext envCtx{ *renderer, *scene, levels, envDocument, envSelection };
            const EditorActionContext envActionCtx{ envCtx, assets, extensions };
            TestEnvironmentPreviewShowsBeforeAndAfter(envActionCtx);
            TestEnvironmentEditsGoThroughUndo(envActionCtx);
            TestShowingWhatIsShownUndoesToShown(envActionCtx);
            TestTimeOfDayActions(envActionCtx);
        }
        std::puts("Intent regression: environment OK");

        TestGeneratedGrammar(document, assets);
        TestModelAnswersAreRead();
        TestKeyTableReadsAsTheHandCodeDid(); // R9.1
        TestEnvironmentSectionsWriteAsBefore(); // R9.2
        TestSunWindAndLampKeysReadAsBefore(); // R22.c
        TestJsonFieldsAreReadWithoutThrowing();
        TestALevelFieldReadsAsValueDid(); // R9.6a
        TestPlayerProfile();              // gameplay plan J1
        TestProfileSlotIsTheSessions();   // gameplay plan J1
        TestSettingsSeriesRestores();
        TestModelRepliesOfAnyShape();
        TestTheModelServersEndpointAnswerAndStop();
        TestTheBuildsPythonAndItsJob();
        TestAToolPathCannotLeaveTheRepository();
        TestTheModelReadsOnlyTheSearchRootsAndACostlyPatternIsAnAnswer();
        TestAMaterialOfTheWrongTypeIsAnErrorNotACrash();
        TestAMaterialMapNamedInCyrillicKeepsItsName();
        TestAMeshBinThatLiesIsAnErrorNotACrash();
        TestParticleFieldsOfAnotherTypeAreLeftAlone();
        TestAFontTgaIsSizedByItsBytesNotItsHeader();
        TestModelSettingsRoundTrip();
        TestRefusalWritesANoteForTheImplementer();
        TestOnlyOrganisingActionsMayTakeTheWholeLevel();
        TestAnUnwantedArgumentIsRefusedNotDropped(actionCtx);
        TestAParameterOfAnotherTypeIsAnAnswerNotACrash(actionCtx); // R9.6d
        TestACompositeThatThrowsTakesBackWhatItDid(actionCtx);     // wave 3 review
        TestAPartialReadSaysHowMuchIsLeft();
        TestAnUnrunLookupIsNeverShown();
        TestGrammarIsWellFormed(document, assets);
        TestThinkingIsStrippedBeforeTheAnswerIsParsed();
        TestThePromptNamesTheLoadedModel(document, assets);
        TestEverySearchableRootIsReachableAndAdvertised();
        TestCodeOutranksContentInABroadSearch();
        {
            auto applyScene = std::make_unique<Scene>(); // its own: the applies below leave their values in it
            TestTheEditorAppliesFieldsOfAnotherType(*renderer, *applyScene, levels); // R9.6c
        }
        std::puts("PASS: intent layer parses, previews, places, undoes, and the model contract holds");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
