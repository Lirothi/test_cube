#include "editor/ui/ImportPanelInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>

#include "editor/assets/MaterialFileGen.h" // I3: write named material files from glTF at import
#include "rendering/meshes/MeshManager.h" // CountSubmeshes for the slot count; ParseFileCpu to size an .obj
#include "rendering/meshes/LodSwitchReport.h" // the LOD warnings an import reports, each with its fix
#include <mutex>
#include "meshoptimizer.h"                // meshopt_Simplify* flags for the LOD import options

#pragma warning(push)
#pragma warning(disable: 26819)
#include "core/logging/Log.h"
#pragma warning(pop)

// R21.3: writing an imported asset: material files from glTF, the mesh asset's .mesh.json and its LOD warnings,
// preset paths, material snapshots, the credits.
namespace importpanel
{
    // I3: promote a glTF's runtime "auto" materials to real named material files, one per submesh
    // slot, so imported meshes are fully authorable (editable in the material editor, reusable).
    // Uses the SAME ordinal->material mapping the runtime uses (MeshManager::DescribeGltfMaterial),
    // so materials[i] lines up with submesh i. Textures come out as the imported models/<name>/
    // DDS paths (H2 resolves them); glTF factors are already baked into those DDS by H6, so a param
    // is only written when the corresponding texture is ABSENT. Existing files are preserved (a
    // re-import keeps material-editor edits; the DDS behind them is overwritten in place). Returns
    // the per-slot names ("auto" for null-material slots); empty on parse failure.
    std::vector<std::string> GenerateMaterialFilesForGltf(const std::string& geometry,
        const std::string& baseName, LeafPlan& leafPlan)
    {
        std::vector<std::string> names;
        // .obj has no embedded PBR materials to promote. Return nothing so the mesh.json is written
        // WITHOUT a materials key (same shape as models/box/box.mesh.json) and the slot is assigned by
        // hand in the Mesh Editor — better than emitting a bogus "auto" the runtime cannot resolve.
        if (!IsGltfPath(geometry)) { return names; }
        const std::vector<int> materialOf = SlotMaterialIndices(geometry);
        // Parsed at most once for all slots, and only if some slot's glTF says doubleSided.
        materialgen::SurfaceMeasure surface;
        for (size_t i = 0; i < materialOf.size(); ++i)
        {
            // Preserve existing files (overwrite=false) so a re-import keeps material-editor edits.
            const std::string result = materialgen::WriteFromGltf(
                geometry, static_cast<int>(i), baseName + "_" + std::to_string(i), /*overwrite=*/false,
                &surface, leafPlan.Leaf(materialOf[i]));
            names.push_back(result.empty() ? std::string("auto") : result);
        }
        return names;
    }

    // mesh.json "chunkGrid" of an already-imported asset; 0 = absent or off. The import dialog seeds
    // its chunking control from this, so re-opening the dialog shows what the asset really carries
    // instead of whatever the last-opened mesh left in the widget.
    // mesh.json "bakeScale": the unit correction an import folded into the vertices. 1 = none.
    float ReadAssetBakeScale(const fs::path& meshJsonPath)
    {
        std::ifstream in(meshJsonPath);
        if (!in) { return 1.0f; }
        const nlohmann::json j = nlohmann::json::parse(in, nullptr, false, true);
        if (!j.is_object()) { return 1.0f; }
        const auto it = j.find("bakeScale");
        return it != j.end() && it->is_number() ? it->get<float>() : 1.0f;
    }

    int ReadAssetChunkGrid(const fs::path& meshJsonPath)
    {
        std::ifstream in(meshJsonPath);
        if (!in) { return 0; }
        const nlohmann::json j = nlohmann::json::parse(in, nullptr, false, true);
        if (!j.is_object()) { return 0; }
        const auto it = j.find("chunkGrid");
        if (it == j.end() || !it->is_number_integer()) { return 0; }
        const int grid = it->get<int>();
        return grid > 0 ? grid : 0;
    }

    // The LOD warnings the bakes of the running import left (WriteImportedMeshAsset runs on the import's worker thread),
    // each with what to do; the window takes them when the import ends (TakeLodWarnings) and shows them under its status,
    // MCP's import_status lists them. Every one is also a Warning in the session log.
    std::mutex g_lodWarningsMutex;

    std::vector<std::string> g_lodWarnings;

    void NoteLodWarnings(const std::string& asset, const lodreport::Report& report)
    {
        if (report.warnings.empty())
        {
            LOG_INFO(logging::LogCategory::Asset, "import {}: LOD switching sane ({} levels)", asset, report.rows.size());
            return;
        }
        std::lock_guard<std::mutex> lock(g_lodWarningsMutex);
        for (const lodreport::Warning& w : report.warnings)
        {
            LOG_WARNING(logging::LogCategory::Asset, "import {}: LOD: {} Fix: {}", asset, w.text, w.fix);
            g_lodWarnings.push_back(asset + ": " + w.text + " Fix: " + w.fix);
        }
    }

    std::vector<std::string> TakeLodWarnings()
    {
        std::lock_guard<std::mutex> lock(g_lodWarningsMutex);
        std::vector<std::string> out = std::move(g_lodWarnings);
        g_lodWarnings.clear();
        return out;
    }

    // W7.1b: `binGeometry` is our baked .mesh.bin under models/<name>/ (what the runtime loads;
    // mesh.json "geometry"). `sourceGltf` is the staging glTF (mesh.json "source"), used to BAKE the
    // .bin and to generate material files — the glTF is never copied into models/ anymore.
    bool WriteImportedMeshAsset(const fs::path& path,
        const std::string& binGeometry,
        const std::string& sourceGltf,
        float spawnScale,
        const std::string& materialBaseName,
        const MeshLoadOptions& lodOpt,
        int chunkGrid, // -1 = keep the asset's existing value; see RecreateMeshAssets
        // true = ignore lodOpt's LOD/bakeScale fields and reproduce what THIS asset's
        // mesh.json carries (non-dialog re-imports must not inherit dialog leftovers).
        bool preserveLodFromAsset,
        LeafPlan& leafPlan)
    {
        nlohmann::json asset = nlohmann::json::object();
        std::ifstream existingFile(path);
        if (existingFile)
        {
            nlohmann::json existing = nlohmann::json::parse(
                existingFile, nullptr, false, true);
            if (!existing.is_discarded() && existing.is_object())
            {
                asset = std::move(existing); // preserve Mesh Editor overrides
            }
        }

        // A leaf asset's first import picks its windStrength from its height once the bake has
        // measured it (below); a re-import keeps whatever the asset already says.
        bool autoWindStrength = false;

        // Bake the staging glTF -> our binary geometry (CPU-only). Match the runtime mesh load:
        // wantCW=false winding, plus the mesh.json's authored recomputeNormalSlots (a Mesh Editor
        // override survives re-import here) — otherwise the baked winding/normals would drift.
        MeshLoadOptions bakeOpt;
        bakeOpt.generateTangentSpace = true;
        bakeOpt.wantCW = false;
        // LOD knobs chosen in the import dialog (defaults reproduce the shipped chain exactly).
        // EVERY LOD field must ride along: this copy dropped the LOD3 knobs when they were
        // added and the dialog's checkbox/sliders silently did nothing (user-hit 2026-08-21).
        bakeOpt.lodRatioScale = lodOpt.lodRatioScale;
        bakeOpt.lodErrorScale = lodOpt.lodErrorScale;
        bakeOpt.lodSimplifyOptions = lodOpt.lodSimplifyOptions;
        bakeOpt.lod3Aggressive = lodOpt.lod3Aggressive;
        bakeOpt.lod3RatioScale = lodOpt.lod3RatioScale;
        bakeOpt.lod3ErrorScale = lodOpt.lod3ErrorScale;
        bakeOpt.foliagePruneKeep = lodOpt.foliagePruneKeep;
        bakeOpt.foliageInnerRatio = lodOpt.foliageInnerRatio;
        bakeOpt.foliageInnerError = lodOpt.foliageInnerError;
        bakeOpt.foliageGrow = lodOpt.foliageGrow;
        bakeOpt.foliageUvWeight = lodOpt.foliageUvWeight;
        bakeOpt.lodNormalWeight = lodOpt.lodNormalWeight;
        // Per-slot per-level drop lists are Mesh Editor overrides — preserve across re-imports.
        const auto readDropSlots = [&asset](const char* key, std::vector<uint32_t>& out)
        {
            if (!asset.contains(key) || !asset[key].is_array()) { return; }
            for (const nlohmann::json& s : asset[key])
            {
                if (s.is_number_integer()) { out.push_back(s.get<uint32_t>()); }
            }
        };
        readDropSlots("lod1DropSlots", bakeOpt.lod1DropSlots);
        readDropSlots("lod2DropSlots", bakeOpt.lod2DropSlots);
        readDropSlots("lod3DropSlots", bakeOpt.lod3DropSlots);
        // Unit correction baked into the vertices (see MeshLoadOptions::bakeScale). Rides the same
        // channel as the LOD knobs, and like them it is part of HashOptions, so changing it makes
        // an existing .mesh.bin stale instead of being silently reused.
        bakeOpt.bakeScale = lodOpt.bakeScale;
        if (preserveLodFromAsset)
        {
            // Reproduce the asset's OWN settings (same keys the Mesh Editor's Save reads).
            // Defaults here MUST equal MeshLoadOptions' defaults — the writer below erases
            // default-valued keys.
            bakeOpt.lodRatioScale = jsonfield::Value(asset, "lodRatioScale", 1.0f);
            bakeOpt.lodErrorScale = jsonfield::Value(asset, "lodErrorScale", 1.0f);
            bakeOpt.lodSimplifyOptions =
                (jsonfield::Value(asset, "lodPermissive", false) ? meshopt_SimplifyPermissive : 0u) |
                (jsonfield::Value(asset, "lodDropSmallParts", false) ? meshopt_SimplifyPrune : 0u);
            if (const auto la = asset.find("lod3Aggressive"); la != asset.end() && la->is_boolean()) { bakeOpt.lod3Aggressive = la->get<bool>(); }
            else { bakeOpt.lod3Aggressive.reset(); } // absent = harsh only with a foliage slot (Lod3AggressiveOf)
            bakeOpt.lod3RatioScale = jsonfield::Value(asset, "lod3RatioScale", 1.0f);
            bakeOpt.lod3ErrorScale = jsonfield::Value(asset, "lod3ErrorScale", 1.0f);
            bakeOpt.foliagePruneKeep = jsonfield::Value(asset, "foliagePruneKeep", 0.35f);
            bakeOpt.foliageInnerRatio = jsonfield::Value(asset, "foliageInnerRatio", 0.5f);
            bakeOpt.foliageInnerError = jsonfield::Value(asset, "foliageInnerError", 0.15f);
            bakeOpt.foliageGrow = jsonfield::Value(asset, "foliageGrow", 1.0f);
            bakeOpt.foliageUvWeight = jsonfield::Value(asset, "foliageUvWeight", 0.0f);
            bakeOpt.lodNormalWeight = jsonfield::Value(asset, "lodNormalWeight", 0.0f);
            bakeOpt.bakeScale = jsonfield::Value(asset, "bakeScale", 1.0f);
        }
        // A node split out of a multi-object glTF sits where that file's LAYOUT put it -- fern_02's
        // variants stand a metre apart, so three of them baked with the pivot beside the plant. On a
        // FIRST import the pivot goes to the node's own base; an asset that already exists keeps what
        // its manifest says, because switching it on moves the geometry under every placed copy.
        if (asset.contains("pivot") && asset["pivot"].is_string())
        {
            bakeOpt.pivotToBase = asset["pivot"].get<std::string>() == "base";
        }
        else if (!asset.contains("geometry") && sourceGltf.find("#node:") != std::string::npos)
        {
            bakeOpt.pivotToBase = true;
        }
        if (asset.contains("recomputeNormalSlots") && asset["recomputeNormalSlots"].is_array())
        {
            for (const nlohmann::json& s : asset["recomputeNormalSlots"])
            {
                if (s.is_number_integer()) { bakeOpt.recomputeNormalSlots.push_back(s.get<uint32_t>()); }
            }
        }
        // windFoliage tells the bake which slots are wood, so the along-limb weight can be a distance
        // from the wood surface instead of a per-component ramp. A re-import that dropped it would
        // silently re-introduce the step at every junction a leaf was cut at.
        const bool hadFoliage = asset.contains("windFoliage") && asset["windFoliage"].is_array();
        if (hadFoliage)
        {
            for (const nlohmann::json& f : asset["windFoliage"])
            {
                if (f.is_number()) { bakeOpt.slotFoliage.push_back(f.get<float>()); }
            }
        }
        const std::vector<int> materialOf = IsGltfPath(sourceGltf) ? SlotMaterialIndices(sourceGltf) : std::vector<int>{};
        if (!hadFoliage && !materialOf.empty())
        {
            // First import: which slots are LEAVES (the measured rule, the person's choice on top --
            // LeafPlan), decided HERE, before the bake -- the bake's wind weights need it, and a
            // foliage asset imported without it stood rigid in a wind that swayed every hand-set-up
            // palm beside it. The material files below follow the same plan.
            std::vector<float> foliage(materialOf.size(), 0.0f);
            bool anyFoliage = false;
            for (size_t i = 0; i < materialOf.size(); ++i)
            {
                if (leafPlan.Leaf(materialOf[i]))
                {
                    foliage[i] = 1.0f;
                    anyFoliage = true;
                }
            }
            if (anyFoliage)
            {
                bakeOpt.slotFoliage = foliage;
                asset["windFoliage"] = foliage;
                autoWindStrength = !asset.contains("windStrength");
            }
        }
        else if (hadFoliage && !materialOf.empty())
        {
            // A re-import keeps what the asset says -- except where the person chose. That choice is
            // why they re-imported: a curtain read as a leaf card is fixed by saying "surface" here,
            // not by editing three files by hand.
            std::vector<float> foliage = bakeOpt.slotFoliage;
            foliage.resize(std::max(foliage.size(), materialOf.size()), 0.0f);
            bool changed = false;
            for (size_t i = 0; i < materialOf.size(); ++i)
            {
                const std::optional<bool> chosen = leafPlan.Chosen(materialOf[i]);
                if (chosen && (foliage[i] > 0.0f) != *chosen)
                {
                    foliage[i] = *chosen ? 1.0f : 0.0f;
                    changed = true;
                }
            }
            if (changed)
            {
                bakeOpt.slotFoliage = foliage;
                asset["windFoliage"] = foliage;
                const bool anyFoliage = std::any_of(foliage.begin(), foliage.end(), [](float f) { return f > 0.0f; });
                if (anyFoliage) { autoWindStrength = !asset.contains("windStrength"); }
                else { asset.erase("windStrength"); } // absent == rigid, as the Mesh Editor's 0 writes it
            }
        }
        // Mesh chunking. The bake and mesh.json MUST agree: the .bin carries no flag of its own,
        // so mesh.json's "chunkGrid" is the ONLY thing that tells the runtime these submeshes are
        // spatial chunks rather than material groups. Resolve it once here and use that one value
        // for both the bake and the file — a re-import that baked chunks without writing the key
        // (or wrote the key without baking chunks) would leave the asset lying about itself.
        int effectiveChunkGrid = chunkGrid;
        if (effectiveChunkGrid < 0) // no explicit choice -> preserve what the asset already says
        {
            effectiveChunkGrid = (asset.contains("chunkGrid") && asset["chunkGrid"].is_number_integer())
                ? asset["chunkGrid"].get<int>() : 0;
        }
        if (effectiveChunkGrid < 0) { effectiveChunkGrid = 0; }
        bakeOpt.chunkGrid = static_cast<unsigned int>(effectiveChunkGrid);
        std::vector<float> uvDensity;
        float bakedHeightM = 0.0f;
        {
            MeshManager mm;
            if (!mm.BakeToBinary(sourceGltf, binGeometry, bakeOpt, &uvDensity, &bakedHeightM)) { return false; }
        }
        if (autoWindStrength)
        {
            // The level's sway (wind.foliageSwayMeters x strength) is METRES at the canopy, tuned on
            // the 6-7 m palms. Handed to a 1.3 m ground palm at windStrength 1 the same metres are a
            // 30-degree lean, and every imported fern and grass tuft bent flat in a breeze that
            // barely moved the palms beside it. Scaling the strength by the plant's height keeps
            // the LEAN roughly equal across sizes; the floor keeps the smallest tufts alive.
            constexpr float kWindReferenceHeightM = 6.0f;
            const float spawn = jsonfield::Value(asset, "spawnScale", 1.0f);
            const float heightM = bakedHeightM * (spawn > 0.0f ? spawn : 1.0f);
            const float strength = heightM > 0.0f
                ? std::round(std::clamp(heightM / kWindReferenceHeightM, 0.1f, 1.0f) * 100.0f) / 100.0f
                : 1.0f;
            asset["windStrength"] = strength;
            LOG_INFO(logging::LogCategory::Asset,
                "import {}: foliage {:.2f} m tall -> windStrength {:.2f} (sway is metres at the canopy, "
                "tuned on {:.0f} m palms)", sourceGltf, heightM, strength, kWindReferenceHeightM);
        }

        asset["geometry"] = binGeometry;
        asset["source"] = sourceGltf;
        // First import (no material binding yet): promote the glTF's auto-materials to named files
        // (read from the SOURCE glTF; their texture paths are repointed staging->models by the
        // caller). Generate when the asset has no binding yet OR carries a stale "auto": "auto" used
        // to mean "resolve from the glTF at runtime", but the baked .mesh.bin pipeline never loads
        // the glTF at runtime, so every slot needs a concrete named material. A slot whose glTF group
        // is genuinely null-material stays "auto" (drawn flat). Valid named materials are preserved
        // (Mesh Editor edits survive re-import — WriteFromGltf keeps existing files).
        const auto isAuto = [](const nlohmann::json& j)
        {
            return j.is_string() && j.get<std::string>() == "auto";
        };
        bool needsGen = !asset.contains("material") && !asset.contains("materials");
        if (!needsGen && asset.contains("material")) { needsGen = isAuto(asset["material"]); }
        if (!needsGen && asset.contains("materials") && asset["materials"].is_array())
        {
            for (const nlohmann::json& n : asset["materials"]) { if (isAuto(n)) { needsGen = true; break; } }
        }
        if (needsGen)
        {
            asset.erase("material");
            asset.erase("materials");
            const std::vector<std::string> names =
                GenerateMaterialFilesForGltf(sourceGltf, materialBaseName, leafPlan);
            bool anyNamed = false;
            for (const std::string& n : names) { if (n != "auto") { anyNamed = true; break; } }
            // names.empty() == the source has no promotable materials at all (.obj). Leave BOTH
            // keys off, matching models/box/box.mesh.json; "auto" would be a binding the runtime cannot
            // resolve now that nothing loads the glTF at draw time.
            if (names.empty()) { /* no material binding; assign one in the Mesh Editor */ }
            else if (!anyNamed) { asset["material"] = "auto"; }
            else if (names.size() == 1) { asset["material"] = names[0]; }
            else { asset["materials"] = names; }
        }
        // The person's leaf/surface choice reaches material files that already exist too: a
        // re-import keeps them (Material Editor edits), which would leave a curtain chosen as a
        // surface still lit as a leaf. Only the shading keys switch; every other edit stays.
        for (size_t i = 0; i < materialOf.size(); ++i)
        {
            const std::optional<bool> chosen = leafPlan.Chosen(materialOf[i]);
            if (!chosen) { continue; }
            std::string material;
            if (asset.contains("materials") && asset["materials"].is_array() && i < asset["materials"].size() &&
                asset["materials"][i].is_string())
            {
                material = asset["materials"][i].get<std::string>();
            }
            else if (i == 0 && asset.contains("material") && asset["material"].is_string())
            {
                material = asset["material"].get<std::string>();
            }
            if (!material.empty() && material != "auto") { materialgen::ApplyLeafShading(material, *chosen); }
        }
        if (spawnScale > 0.0f) { asset["spawnScale"] = spawnScale; }
        else { asset.erase("spawnScale"); }
        // Written from the SAME value the bake just used (see above).
        if (effectiveChunkGrid > 0) { asset["chunkGrid"] = effectiveChunkGrid; }
        else { asset.erase("chunkGrid"); }

        // EVERY LOD setting the bake just used lands in the manifest, or it dies on the next
        // Save: the Mesh Editor re-bakes from mesh.json, and a setting that lived only in this
        // dialog silently rolls the geometry back to defaults (user-hit 2026-08-21: a tuned
        // date_palm LOD3 went 339 -> 1045 triangles the moment Save was pressed). Non-default
        // only, defaults erased — the same style as chunkGrid above.
        const auto writeLodF = [&asset](const char* key, float v, float def)
        {
            if (v != def) { asset[key] = v; }
            else { asset.erase(key); }
        };
        writeLodF("lodRatioScale", bakeOpt.lodRatioScale, 1.0f);
        writeLodF("lodErrorScale", bakeOpt.lodErrorScale, 1.0f);
        if ((bakeOpt.lodSimplifyOptions & meshopt_SimplifyPermissive) != 0u) { asset["lodPermissive"] = true; }
        else { asset.erase("lodPermissive"); }
        if ((bakeOpt.lodSimplifyOptions & meshopt_SimplifyPrune) != 0u) { asset["lodDropSmallParts"] = true; }
        else { asset.erase("lodDropSmallParts"); }
        if (bakeOpt.lod3Aggressive.has_value()) { asset["lod3Aggressive"] = *bakeOpt.lod3Aggressive; }
        else { asset.erase("lod3Aggressive"); } // auto: harsh only with a foliage slot
        writeLodF("lod3RatioScale", bakeOpt.lod3RatioScale, 1.0f);
        writeLodF("lod3ErrorScale", bakeOpt.lod3ErrorScale, 1.0f);
        writeLodF("foliagePruneKeep", bakeOpt.foliagePruneKeep, 0.35f);
        writeLodF("foliageInnerRatio", bakeOpt.foliageInnerRatio, 0.5f);
        writeLodF("foliageInnerError", bakeOpt.foliageInnerError, 0.15f);
        writeLodF("foliageGrow", bakeOpt.foliageGrow, 1.0f);
        writeLodF("foliageUvWeight", bakeOpt.foliageUvWeight, 0.0f);
        writeLodF("lodNormalWeight", bakeOpt.lodNormalWeight, 0.0f);
        // The unit correction folded into the vertices must round-trip like the LOD knobs, or
        // the next Save/bulk re-import would re-bake the mesh at the SOURCE unit scale.
        writeLodF("bakeScale", bakeOpt.bakeScale, 1.0f);
        if (bakeOpt.pivotToBase) { asset["pivot"] = "base"; }
        // Texture streaming A1: the per-slot UV density the bake just measured. Derived data, so it
        // is always rewritten -- a stale value would mis-size every mip request for the asset.
        if (!uvDensity.empty()) { asset["uvDensity"] = uvDensity; }
        else { asset.erase("uvDensity"); }
        // lod3DropSlots flowed asset -> bakeOpt above and stays in `asset` as-is.

        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) { return false; }
        std::ofstream out(path, std::ios::trunc);
        if (!out) { return false; }
        out << asset.dump(2) << '\n';
        if (!out) { return false; }
        // What the bake made of the LODs, with what to do about anything out of its sane range (the Mesh Editor's "LOD
        // switching" shows the same).
        MeshManager::BinaryInfo baked;
        if (MeshManager::DescribeMeshBinary(binGeometry, baked))
        {
            NoteLodWarnings(path.filename().string(), lodreport::Build(baked, asset, lodreport::ManifestHasFoliage(asset)));
        }
        return true;
    }

    // After moving a texture set out of staging, repoint its material file(s) because the backend
    // wrote them with import_staging/ paths, which now dangle.
    void RepointPresetPaths(const std::string& stagingPrefix, const std::string& destPrefix)
    {
        std::error_code ec;
        for (const fs::directory_entry& entry :
            fs::directory_iterator("data/materials", fs::directory_options::skip_permission_denied, ec))
        {
            if (ec) { break; }
            std::error_code fileEc;
            if (!entry.is_regular_file(fileEc) || LowerExt(entry.path()) != ".json") { continue; }

            std::string content;
            {
                std::ifstream in(entry.path());
                if (!in) { continue; }
                std::ostringstream ss;
                ss << in.rdbuf();
                content = ss.str();
            }
            // Separator-agnostic. The generator now writes forward slashes, but presets produced
            // before that fix carry "import_staging\rocks\textures/x.png" — backslashes, escaped
            // by JSON, so a plain forward-slash prefix search never matched and this whole repoint
            // silently did nothing. Normalising the CONTENT first (JSON escapes a backslash as two
            // characters, so both forms collapse to one) makes it match either way.
            for (size_t i = 0; i + 1 < content.size(); ++i)
            {
                if (content[i] == '\\' && content[i + 1] == '\\') { content.erase(i, 1); content[i] = '/'; }
                else if (content[i] == '\\') { content[i] = '/'; }
            }
            bool changed = false;
            for (size_t pos = 0; (pos = content.find(stagingPrefix, pos)) != std::string::npos; )
            {
                content.replace(pos, stagingPrefix.size(), destPrefix);
                pos += destPrefix.size();
                changed = true;
            }
            if (!changed) { continue; }
            std::ofstream out(entry.path(), std::ios::trunc);
            if (out) { out << content; }
        }
    }

    // data/materials/*.json with their write times. An import writes material definitions from
    // three places (the backend's WritePresets, RecreateMeshAssets, and RepointPresetPaths above),
    // so rather than have each of them report, snapshot the folder before the import and diff it
    // after: whatever moved is what the running session's preset table has to re-read. Diffing
    // write times avoids comparing a file clock against a wall clock -- only equality is used.
    std::map<std::string, std::uint64_t> SnapshotMaterialDefinitions()
    {
        std::map<std::string, std::uint64_t> out;
        std::error_code ec;
        for (const fs::directory_entry& entry :
            fs::directory_iterator("data/materials", fs::directory_options::skip_permission_denied, ec))
        {
            if (ec) { break; }
            std::error_code fileEc;
            if (!entry.is_regular_file(fileEc) || LowerExt(entry.path()) != ".json") { continue; }
            out.emplace(entry.path().generic_string(), FileWriteTime(entry.path()));
        }
        return out;
    }

    // Paths in `after` that are new or whose write time changed.
    std::vector<std::string> ChangedMaterialDefinitions(
        const std::map<std::string, std::uint64_t>& before,
        const std::map<std::string, std::uint64_t>& after)
    {
        std::vector<std::string> changed;
        for (const auto& [path, writeTime] : after)
        {
            const auto it = before.find(path);
            if (it == before.end() || it->second != writeTime) { changed.push_back(path); }
        }
        return changed;
    }

    // One "## <name>" section per asset. The header must match the WHOLE line: a substring test
    // took "## coconut_palm" for "## coconut" and never credited the coconut. A re-import rewrites
    // a section whose text changed, so an entry written from an older, shorter reading heals.
    void WriteCreditsEntry(const std::string& name, const std::string& license)
    {
        if (license.empty()) { return; }
        const fs::path path = "CREDITS.md";
        std::string existing;
        {
            std::ifstream in(path);
            if (in) { std::ostringstream ss; ss << in.rdbuf(); existing = ss.str(); }
        }
        std::string section = "## " + name + "\n" + license;
        if (section.back() != '\n') { section += '\n'; }
        section += '\n';

        const std::string header = "## " + name + "\n";
        size_t begin = std::string::npos;
        for (size_t at = existing.find(header); at != std::string::npos; at = existing.find(header, at + 1))
        {
            if (at == 0 || existing[at - 1] == '\n') { begin = at; break; }
        }
        std::string updated;
        if (begin == std::string::npos)
        {
            updated = existing.empty() ? std::string("# Asset credits\n\n") : existing;
            updated += section;
        }
        else
        {
            size_t end = existing.find("\n## ", begin);
            end = end == std::string::npos ? existing.size() : end + 1;
            if (existing.compare(begin, end - begin, section) == 0) { return; }
            updated = existing.substr(0, begin) + section + existing.substr(end);
        }
        std::ofstream out(path, std::ios::trunc);
        if (!out) { return; }
        out << updated;
        LOG_INFO(logging::LogCategory::Asset, "CREDITS.md: {} '{}' ({})",
            begin == std::string::npos ? "added" : "updated", name, LicenseSummary(license));
    }
} // namespace importpanel

#endif // WITH_EDITOR
