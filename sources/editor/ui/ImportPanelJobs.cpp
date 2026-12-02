#include "editor/ui/ImportPanelInternal.h"
#if WITH_EDITOR

#include "core/memory/MemScope.h"

#include <algorithm>
#include <cstdio>
#include "core/diagnostics/DiagPaths.h"

#include "assets/AssetImporter.h"
#include "editor/assets/AssetRegistry.h"
#include "editor/assets/MaterialFileGen.h" // I3: write named material files from glTF at import
#include "rendering/meshes/MeshManager.h" // CountSubmeshes for the slot count; ParseFileCpu to size an .obj

// R21.3: the import job: starting one (the window's Import, a reimport, the MCP door) and polling it to its end.
// R21.3: the helpers live in namespace importpanel (ImportPanelInternal.h), split by responsibility over
// ImportPanel*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace importpanel;

bool ImportPanel::RecreateMeshAssets(const Item& item, float spawnScale,
    const std::vector<std::string>& splitNodes, int chunkGrid,
    const MeshLoadOptions* dialogLod, const std::map<int, bool>* leafChoices)
{
    if (item.kind != Kind::Mesh || item.gltfFile.empty()) { return false; }

    // Every mesh bake funnels through here. dialogLod is a click-time snapshot of the import
    // dialog's knobs; null (bulk "Re-import all changed", per-resource rows) means each asset
    // re-bakes with the settings its OWN mesh.json carries — never the dialog's leftovers.
    const bool preserveLodFromAsset = dialogLod == nullptr;
    const MeshLoadOptions lodOpt = dialogLod ? *dialogLod : MeshLoadOptions{};
    // One plan for every asset this import writes (see LeafPlan): the whole file is measured once.
    LeafPlan leafPlan;
    leafPlan.file = item.gltfFile;
    if (leafChoices) { leafPlan.chosen = *leafChoices; }

    std::error_code relEc;
    const fs::path rel = fs::relative(
        fs::path(item.gltfFile), fs::path(item.path), relEc);
    if (relEc || !IsSafeRelativePath(rel)) { return false; }

    // The mesh.json files live in the asset's own folder, beside its .mesh.bin and textures: a
    // split pack of a hundred nodes used to spill a hundred files into models/ itself, between
    // every other asset (the_bathroom_free, 2026-10-23).
    const fs::path dst = ProjectDest(item);           // models/<name>
    const fs::path meshAssetRoot = dst;               // models/<name>/<name>[_node_<part>].mesh.json
    const std::string source = item.gltfFile;         // import_staging/<name>/scene.gltf (stays there)
    if (splitNodes.empty())
    {
        const std::string binGeom = (dst / (item.name + ".mesh.bin")).generic_string();
        return WriteImportedMeshAsset(
            meshAssetRoot / (item.name + ".mesh.json"), binGeom, source, spawnScale, item.name,
            lodOpt, chunkGrid, preserveLodFromAsset, leafPlan);
    }

    for (const std::string& node : splitNodes)
    {
        const std::string component = MeshAssetFileComponent(node);
        const fs::path meshAssetPath = meshAssetRoot /
            (item.name + "_node_" + component + ".mesh.json");
        const std::string binGeom =
            (dst / (item.name + "_node_" + component + ".mesh.bin")).generic_string();
        // Split parts are individual props, not one large surface: chunking them would spend a
        // shadow caster group per tile of an object that occupies a handful of pages anyway. The
        // dialog greys the control out when splitting is on; this makes it true for every caller.
        if (!WriteImportedMeshAsset(meshAssetPath, binGeom,
                source + "#node:" + node, spawnScale, item.name + "_" + component, lodOpt, 0,
                preserveLodFromAsset, leafPlan))
        {
            return false;
        }
    }
    return true;
}

bool ImportPanel::BeginReimport(const EditorAssetRecord& asset, AssetRegistry& registry)
{
    if (running_.load())
    {
        status_ = "Another asset import is already running.";
        statusIsError_ = true;
        return false;
    }
    if (asset.importSourcePath.empty())
    {
        status_ = "This asset has no source under import_staging/.";
        statusIsError_ = true;
        return false;
    }

    Rescan();
    const fs::path requested(asset.importSourcePath);
    for (const Item& item : items_)
    {
        std::error_code ec;
        bool matches = fs::equivalent(fs::path(item.path), requested, ec);
        if (ec)
        {
            ec.clear();
            const fs::path itemAbsolute = fs::absolute(item.path, ec).lexically_normal();
            ec.clear();
            const fs::path requestedAbsolute = fs::absolute(requested, ec).lexically_normal();
            matches = !ec && itemAbsolute == requestedAbsolute;
        }
        if (!matches) { continue; }

        const fs::path destination(ProjectDest(item));
        fs::path outputRelative;
        bool isProjectResource = false;
        ec.clear();
        // Every kind's destination is a DIRECTORY now (skyboxes included, see ProjectDest), so one
        // containment test covers all of them.
        outputRelative = fs::absolute(asset.path, ec).lexically_normal().lexically_relative(
            fs::absolute(destination, ec).lexically_normal());
        isProjectResource = !ec && IsSafeRelativePath(outputRelative);

        // Material presets, staging records and the mesh assets represent the whole import. The
        // texture/mesh records below are true per-resource reimports. A .mesh.json sits inside
        // models/<name>/ but is no copied output: it has no producing source in the manifest,
        // and the per-resource path would read it as an orphan and DELETE it.
        std::string assetName = fs::path(asset.path).filename().string();
        std::transform(assetName.begin(), assetName.end(), assetName.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool isMeshAsset = assetName.size() > 10 &&
            assetName.compare(assetName.size() - 10, 10, ".mesh.json") == 0;
        if (!isProjectResource || isMeshAsset)
        {
            BeginImport(item, {}, true);
            return true;
        }

        std::vector<std::string> existingSources;
        std::vector<std::string> missingSources;
        for (const std::string& relative : asset.importSourceFiles)
        {
            std::error_code sourceEc;
            const fs::path sourceFile = item.kind == Kind::Skybox ?
                fs::path(item.path) : (fs::path(item.path) / relative);
            if (fs::is_regular_file(sourceFile, sourceEc))
            {
                existingSources.push_back(relative);
            }
            else { missingSources.push_back(relative); }
        }

        // No producer remains (or this is a legacy orphan): remove this one
        // mapped output, leaving every sibling in the folder untouched.
        if (existingSources.empty())
        {
            std::error_code removeEc;
            if (!fs::remove(fs::path(asset.path), removeEc) || removeEc)
            {
                status_ = "Could not remove stale output: " + asset.path;
                statusIsError_ = true;
                return false;
            }
            if (!RemoveOutputFromManifest(
                    ImportManifestPath(destination, false),
                    outputRelative.generic_string(), asset.importSourceFiles))
            {
                status_ = "Removed output, but failed to update its import manifest.";
                statusIsError_ = true;
                registry.Refresh();
                Rescan();
                return false;
            }
            status_ = "Removed stale output: " + asset.path;
            statusIsError_ = false;
            registry.Refresh();
            Rescan();
            return true;
        }

        BeginImport(item, existingSources, true,
            { outputRelative.generic_string() }, missingSources);
        return true;
    }

    status_ = "Staged source is no longer available: " + asset.importSourcePath;
    statusIsError_ = true;
    return false;
}

void ImportPanel::BeginImport(const Item& item,
    const std::vector<std::string>& includeRel,
    bool registerPreset,
    const std::vector<std::string>& targetOutputs,
    const std::vector<std::string>& removedSources,
    float meshSpawnScale,
    const std::vector<std::string>& meshSplitNodes,
    bool meshSplitChoiceProvided,
    int meshChunkGrid,
    const MeshLoadOptions* meshLodFromDialog,
    const std::map<int, bool>* meshLeafChoices)
{
    if (running_.load()) { return; }
    activeItem_ = item;
    // Snapshot NOW, not at finalize: the dialog fields are live widgets and the user is free
    // to open another mesh's dialog while the worker converts textures.
    activeMeshLodOpt_ = meshLodFromDialog ?
        std::make_unique<MeshLoadOptions>(*meshLodFromDialog) : nullptr;
    activeMeshLeafChoices_ = meshLeafChoices ? *meshLeafChoices : std::map<int, bool>{};
    // Baseline for "which material definitions did this run touch" — see PollImport.
    materialsBeforeImport_ = SnapshotMaterialDefinitions();
    activeTargetOutputs_.clear();
    for (const std::string& output : targetOutputs)
    {
        activeTargetOutputs_.push_back(NormalizeRelativePath(output));
    }
    activeRemovedSources_ = removedSources;
    // Any subset (dialog file selection or per-resource reimport) merges into the existing
    // manifest and must not delete sibling outputs; only a full import owns the whole folder.
    activeMergeManifest_ = !includeRel.empty() || !activeTargetOutputs_.empty();
    activeMeshSpawnScale_ = 0.0f;
    activeMeshChunkGrid_ = meshChunkGrid; // -1 from every non-dialog caller = preserve the asset's
    activeMeshSplitGltf_.clear();
    activeMeshSplitNodes_.clear();
    if (item.kind == Kind::Mesh)
    {
        const fs::path manifestPath = ImportManifestPath(ProjectDest(item), false);
        activeMeshSpawnScale_ = meshSpawnScale >= 0.0f ? meshSpawnScale :
            ReadManifestSpawnScale(manifestPath);
        if (meshSplitChoiceProvided)
        {
            activeMeshSplitNodes_ = meshSplitNodes;
            std::error_code relativeEc;
            const fs::path relative = fs::relative(
                fs::path(item.gltfFile), fs::path(item.path), relativeEc);
            if (!relativeEc && IsSafeRelativePath(relative))
            {
                activeMeshSplitGltf_ = relative.generic_string();
            }
        }
        else
        {
            activeMeshSplitNodes_ = ReadManifestSplitNodes(
                manifestPath, &activeMeshSplitGltf_);
        }
    }
    running_.store(true);
    workerFailures_.store(0);
    progressDone_.store(0);
    progressTotal_.store(0);
    workerManifestJson_.clear();
    joinPending_ = true;
    status_ = "Importing " + item.name + " ...";
    statusIsError_ = false;

    // Snapshot options for the worker (avoid racing the UI).
    assets::ImportOptions opt;
    opt.maxTextureSize = maxTextureSize_;
    opt.skyTargetMedianLuma = skyTargetMedianLuma_;
    opt.skyRemoveSunFromIbl = skyRemoveSunFromIbl_; // P16.3
    opt.highQuality = highQuality_;
    opt.flipGreen = flipGreen_;
    opt.centerNormals = centerNormals_;
    opt.useGpu = useGpu_;
    opt.skyboxFaceSize = skyboxFaceSize_;
    opt.logPath = diag::LogPath("asset_import.log");
    opt.registerPreset = registerPreset;
    opt.includeRel = includeRel;
    opt.progressDone = &progressDone_;   // atomics live in this panel, which outlives the worker
    opt.progressTotal = &progressTotal_;
    if (item.kind == Kind::Skybox) { opt.skyboxHdr = item.path; }
    else { opt.stagingDir = item.path; }

    std::vector<std::string> manifestIncludeRel = includeRel;
    if (activeMergeManifest_)
    {
        const fs::path destination(ProjectDest(item));
        const fs::path manifestPath = ImportManifestPath(destination, false);
        std::error_code manifestEc;
        if (!fs::is_regular_file(manifestPath, manifestEc))
        {
            // Establish a complete baseline for a legacy import so untouched
            // sibling resources do not become dirty when the manifest appears.
            manifestIncludeRel.clear();
        }
    }

    const std::string sourcePath = item.path;
    worker_ = std::thread([this, opt, sourcePath, manifestIncludeRel]()
    {
        MEM_SCOPE(MemTag::EditorImport); // memory profiling M3
        const int failures = assets::RunImport(opt); // CPU-heavy BC7 — off the UI thread
        if (failures == 0)
        {
            workerManifestJson_ = BuildSourceManifestJson(sourcePath, manifestIncludeRel);
        }
        workerFailures_.store(failures);
        running_.store(false);
    });
}

bool ImportPanel::StartMeshImport(const std::string& name, float targetSizeM, bool split,
    const std::map<std::string, std::string>& surfaces, std::string& outStatus)
{
    if (running_.load() || joinPending_)
    {
        outStatus = "an import is already running (" + activeItem_.name + "); ask import_status";
        return false;
    }
    Rescan();
    const auto it = std::find_if(items_.begin(), items_.end(),
        [&name](const Item& item) { return item.name == name; });
    if (it == items_.end())
    {
        outStatus = "import_staging has no '" + name + "'; it holds:";
        for (const Item& item : items_) { outStatus += " " + item.name; }
        return false;
    }
    if (it->kind != Kind::Mesh)
    {
        outStatus = "'" + name + "' is not a mesh (no glTF/GLB/OBJ inside); only meshes import from here";
        return false;
    }
    // The dialog's confirm path with its defaults: normalise into the vertices (bake scale), no
    // spawnScale on the asset, no chunking, the LOD knobs as the window currently holds them.
    MeshLoadOptions lod = DialogLodOptions();
    lod.bakeScale = 1.0f;
    if (targetSizeM > 0.0f)
    {
        if (it->worldSizeM <= 0.0f)
        {
            outStatus = "'" + name + "' has no measurable size, so it cannot be normalised to " +
                std::to_string(targetSizeM) + " m; import it with targetSizeM 0";
            return false;
        }
        lod.bakeScale = targetSizeM / it->worldSizeM;
    }
    std::vector<std::string> nodes;
    if (split)
    {
        nodes = ListSplittableTopLevelNodes(it->gltfFile);
        if (nodes.size() < 2) { nodes.clear(); }
    }
    // Leaf card or surface, per glTF material: the measured verdict, or what `surfaces` says. A name
    // the file does not have is refused rather than dropped -- an unmatched "surface" would import
    // the curtain as a leaf card anyway, with an answer that said it would not.
    const std::vector<materialgen::LeafVerdict> verdicts =
        IsGltfPath(it->gltfFile) ? materialgen::ClassifyLeafCards(it->gltfFile) : std::vector<materialgen::LeafVerdict>{};
    std::map<int, bool> choices;
    for (const auto& [material, what] : surfaces)
    {
        if (what != "leaf" && what != "surface")
        {
            outStatus = "surfaces['" + material + "'] is '" + what + "'; it takes \"leaf\" or \"surface\"";
            return false;
        }
        bool found = false;
        for (const materialgen::LeafVerdict& v : verdicts)
        {
            if (v.materialIndex >= 0 && v.name == material)
            {
                choices[v.materialIndex] = what == "leaf";
                found = true;
            }
        }
        if (!found)
        {
            outStatus = "'" + name + "' has no material '" + material + "'; its materials:";
            for (const materialgen::LeafVerdict& v : verdicts)
            {
                if (v.materialIndex >= 0) { outStatus += " '" + v.name + "'"; }
            }
            if (verdicts.empty()) { outStatus += " none (not a glTF)"; }
            return false;
        }
    }
    const Item item = *it;
    selectedPath_ = item.path; // the window opens on what is importing
    batch_.clear();
    revealPending_ = true;
    BeginImport(item, {}, true, {}, {}, 0.0f, nodes, true, 0, &lod, &choices);
    char scale[96];
    std::snprintf(scale, sizeof(scale), "longest side %.3f m -> %.3f m (x%.4f in the vertices)",
        item.worldSizeM, item.worldSizeM * lod.bakeScale, lod.bakeScale);
    outStatus = "importing " + item.name + " (" + item.meta + "); " + scale +
        (nodes.empty() ? std::string("; one asset") :
                         "; split into " + std::to_string(nodes.size()) + " assets");
    // Every material and what it becomes -- a NEW asset's; an existing one keeps what it has
    // unless `surfaces` named it.
    std::string materials;
    for (const materialgen::LeafVerdict& v : verdicts)
    {
        if (v.materialIndex < 0) { continue; }
        const auto chosen = choices.find(v.materialIndex);
        materials += (materials.empty() ? "" : "; ") + ("'" + v.name + "' ") +
            (chosen != choices.end()
                ? std::string(chosen->second ? "leaf card" : "surface") + " (as asked; measured: " + v.reason + ")"
                : v.reason);
    }
    if (!materials.empty())
    {
        outStatus += ". Materials (a new asset's; an existing one keeps its own unless named in surfaces): " +
            materials;
    }
    return true;
}

void ImportPanel::PollImport(AssetRegistry& registry, bool& finishedOut)
{
    if (!joinPending_ || running_.load()) { return; }

    // Worker finished: join, then do the main-thread finalize (file copy + credits + refresh).
    if (worker_.joinable()) { worker_.join(); }
    joinPending_ = false;
    const int failures = workerFailures_.load();

    std::error_code ec;
    if (failures == 0)
    {
        // Every file this run (re)wrote, collected as it is written. See LastImportedFiles().
        lastImportedFiles_.clear();
        // Move the CONVERTED asset into the engine tree, by type. We copy only engine-ready files
        // (.dds + glTF/bin) — never the raw PNG/JPG/source.txt — so the project tree stays clean.
        // Generated .dds are then deleted from staging (they're "converted", shouldn't linger); the
        // raw sources + glTF stay in staging so the asset can be re-imported.
        //   Mesh       -> models/<name>/    (glTF + bin + DDS siblings; textures resolve relatively)
        //   TextureSet -> textures/<name>/  (DDS only — the AssetRegistry root that indexes .dds)
        //   Skybox     -> textures/<name>.dds
        const fs::path dst = ProjectDest(activeItem_);
        std::string destLabel = "converted (kept in staging)";
        bool finalizeFailed = false;
        std::set<std::string> projectOutputs;
        if (moveIntoProject_)
        {
            if (activeItem_.kind == Kind::Skybox)
            {
                // RunImport wrote <staging>/<name>.dds next to the source .hdr, PLUS the F7 IBL
                // derivatives (<name>_spec.dds, <name>_diffuse.dds) and the scene-independent
                // brdf_lut.dds. All of them have to travel, or the level installs a sky whose
                // split-sum siblings are still sitting in staging and the runtime silently falls
                // back to the box-filtered mip chain -- the exact failure F7/F8 exist to remove.
                fs::create_directories(fs::path(dst).parent_path(), ec);

                const auto moveOne = [&](const fs::path& from, const fs::path& to) -> bool
                {
                    std::error_code mec;
                    if (!fs::exists(from, mec)) { return false; }
                    mec.clear();
                    fs::rename(from, to, mec);
                    if (mec) // cross-volume rename can fail — fall back to copy + delete
                    {
                        mec.clear();
                        fs::copy_file(from, to, fs::copy_options::overwrite_existing, mec);
                        if (!mec)
                        {
                            std::error_code removeEc;
                            fs::remove(from, removeEc);
                        }
                    }
                    if (mec) { return false; }
                    projectOutputs.insert(NormalizeRelativePath(to.filename()));
                    // The manifest wants the name inside the set folder; the cache invalidation
                    // wants the path the level actually loads.
                    lastImportedFiles_.push_back(NormalizeRelativePath(to));
                    return true;
                };

                // dst is the SET FOLDER (textures/<name>/). The cube keeps its own name inside it
                // so the level path stays self-describing: textures/<name>/<name>.dds.
                fs::path produced = fs::path(activeItem_.path);
                produced.replace_extension(".dds");
                const fs::path stagingDir = produced.parent_path();
                const std::wstring stem = produced.stem().wstring();
                const fs::path dstDir(dst);
                fs::create_directories(dstDir, ec);

                finalizeFailed = !moveOne(produced, dstDir / (stem + L".dds"));
                if (!finalizeFailed)
                {
                    // Siblings keep the cube's stem so the runtime finds them from the level's
                    // skybox path by name alone.
                    moveOne(stagingDir / (stem + L"_spec.dds"), dstDir / (stem + L"_spec.dds"));
                    moveOne(stagingDir / (stem + L"_diffuse.dds"), dstDir / (stem + L"_diffuse.dds"));
                    // Scene independent and shared by every level -- it belongs to no single sky,
                    // so it goes to the textures ROOT rather than into this set's folder.
                    std::error_code lutEc;
                    const fs::path lutSrc = stagingDir / L"brdf_lut.dds";
                    if (fs::exists(lutSrc, lutEc))
                    {
                        const fs::path lutDst = fs::path(kTexturesRoot) / L"brdf_lut.dds";
                        lutEc.clear();
                        fs::rename(lutSrc, lutDst, lutEc);
                        if (lutEc)
                        {
                            lutEc.clear();
                            fs::copy_file(lutSrc, lutDst, fs::copy_options::overwrite_existing, lutEc);
                            if (!lutEc) { std::error_code rm; fs::remove(lutSrc, rm); }
                        }
                        if (!lutEc) { lastImportedFiles_.push_back(NormalizeRelativePath(lutDst)); }
                    }
                }
            }
            else
            {
                // Walk the staging folder once: copy engine-ready files (preserving subfolders),
                // and remember which .dds to delete from staging afterward.
                std::vector<fs::path> generatedDds;
                for (auto it = fs::recursive_directory_iterator(activeItem_.path, ec);
                     it != fs::recursive_directory_iterator(); it.increment(ec))
                {
                    if (ec) { break; }
                    if (!it->is_regular_file(ec)) { continue; }
                    const std::string ext = LowerExt(it->path());
                    // W7.1b: copy only converted textures (.dds) into models/. Geometry ships as
                    // our baked .mesh.bin (written by RecreateMeshAssets below); the glTF + its .bin
                    // stay in import_staging/ (source, kept for re-import).
                    if (ext != ".dds") { continue; }

                    std::error_code rec;
                    const fs::path rel = fs::relative(it->path(), activeItem_.path, rec);
                    if (rec || !IsSafeRelativePath(rel))
                    {
                        finalizeFailed = true;
                        continue;
                    }
                    const std::string normalizedRel = NormalizeRelativePath(rel);
                    // Per-resource reimports copy only their mapped output; a dialog
                    // subset import copies everything this run produced.
                    if (!activeTargetOutputs_.empty() &&
                        std::find(activeTargetOutputs_.begin(), activeTargetOutputs_.end(),
                            normalizedRel) == activeTargetOutputs_.end())
                    {
                        continue;
                    }
                    const fs::path target = dst / rel;
                    fs::create_directories(target.parent_path(), rec);
                    if (!rec)
                    {
                        fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, rec);
                    }
                    if (rec)
                    {
                        finalizeFailed = true;
                    }
                    else
                    {
                        projectOutputs.insert(normalizedRel);
                        lastImportedFiles_.push_back(NormalizeRelativePath(target));
                        if (ext == ".dds") { generatedDds.push_back(it->path()); }
                    }
                }
                for (const fs::path& d : generatedDds)
                {
                    std::error_code rrec;
                    fs::remove(d, rrec);
                }

                if (!finalizeFailed && !activeMergeManifest_)
                {
                    // A FULL import owns the destination folder: synchronize it to
                    // this run so deleted sources cannot leave stale DDS or mesh
                    // files behind. Subset/per-resource imports never delete —
                    // outputs of earlier imports survive.
                    RemoveStaleProjectOutputs(dst, projectOutputs);
                }
                else if (!finalizeFailed)
                {
                    projectOutputs = EnumerateProjectOutputs(dst);
                }

                // A texture set's material preset was written by the backend pointing into
                // import_staging/ — repoint it to the moved copy so it doesn't dangle.
                if (!finalizeFailed && activeItem_.kind == Kind::TextureSet)
                {
                    RepointPresetPaths("import_staging/" + activeItem_.name + "/",
                        "textures/" + activeItem_.name + "/");
                }
            }
            if (!finalizeFailed)
            {
                finalizeFailed = !WriteImportManifest(workerManifestJson_, projectOutputs,
                    fs::path(activeItem_.path), ImportManifestPath(dst, false),
                    activeMergeManifest_, activeRemovedSources_, activeMeshSpawnScale_,
                    activeMeshSplitGltf_, activeMeshSplitNodes_);
            }

            // Emit first-class mesh assets inside the imported pack directory. A whole-pack
            // import owns models/<name>/<name>.mesh.json; a split import owns one sidecar per
            // selected top-level node, models/<name>/<name>_node_<part>.mesh.json. Existing
            // sidecars retain Mesh Editor overrides when re-imported.
            if (!finalizeFailed && activeItem_.kind == Kind::Mesh &&
                !activeItem_.gltfFile.empty())
            {
                finalizeFailed = !RecreateMeshAssets(activeItem_,
                    activeMeshSpawnScale_, activeMeshSplitNodes_, activeMeshChunkGrid_,
                    activeMeshLodOpt_.get(), &activeMeshLeafChoices_);
                // W7.1b: RecreateMeshAssets generated material files from the STAGING glTF, so their
                // texture paths point into import_staging/; repoint them to the copied models/ DDS
                // (mirrors the TextureSet repoint above). No-op on re-import (files preserved).
                if (!finalizeFailed)
                {
                    RepointPresetPaths("import_staging/" + activeItem_.name + "/",
                        "models/" + activeItem_.name + "/");
                }
            }
            destLabel = finalizeFailed ? ("FINALIZE FAILED -> " + dst.string()) :
                ("-> " + dst.string());
        }
        else
        {
            // "Move into project" off: the converted .dds stay in import_staging/ and that is what
            // a material pointing into staging loads. Publish those, or an in-place re-import is
            // exactly as invisible as the one this mechanism exists to fix.
            if (activeItem_.kind == Kind::Skybox)
            {
                fs::path produced = fs::path(activeItem_.path);
                produced.replace_extension(".dds");
                const fs::path stagingDir = produced.parent_path();
                const std::wstring stem = produced.stem().wstring();
                for (const std::wstring& sibling :
                    { stem + L".dds", stem + L"_spec.dds", stem + L"_diffuse.dds",
                      std::wstring(L"brdf_lut.dds") })
                {
                    const fs::path p = stagingDir / sibling;
                    std::error_code sec;
                    if (fs::exists(p, sec)) { lastImportedFiles_.push_back(NormalizeRelativePath(p)); }
                }
            }
            else
            {
                for (auto it = fs::recursive_directory_iterator(activeItem_.path, ec);
                     it != fs::recursive_directory_iterator(); it.increment(ec))
                {
                    if (ec) { break; }
                    std::error_code fileEc;
                    if (!it->is_regular_file(fileEc) || LowerExt(it->path()) != ".dds") { continue; }
                    lastImportedFiles_.push_back(NormalizeRelativePath(it->path()));
                }
            }
        }
        if (!finalizeFailed)
        {
            WriteCreditsEntry(activeItem_.name, activeItem_.license);
        }
        // Material DEFINITIONS are rewritten too — by the backend's WritePresets, by
        // RecreateMeshAssets, and by the repoint above — and a running session holds those in
        // MaterialDataManager's preset table, which is just as path-keyed as the texture caches.
        // Diffing the folder catches all three writers without each having to report.
        for (std::string& changed : ChangedMaterialDefinitions(
                 materialsBeforeImport_, SnapshotMaterialDefinitions()))
        {
            lastImportedFiles_.push_back(std::move(changed));
        }
        registry.Refresh();
        Rescan(); // pick up the new alreadyInProject state
        // The details pane re-reads what the import wrote (manifest scale, split, chunk grid).
        if (detailsPath_ == activeItem_.path) { detailsPath_.clear(); }
        status_ = finalizeFailed ? ("Import FINALIZE FAILED for " + activeItem_.name) :
            ("Imported " + activeItem_.name + "  " + destLabel);
        lodWarnings_ = TakeLodWarnings();
        if (!lodWarnings_.empty())
        {
            status_ += "  -- " + std::to_string(lodWarnings_.size()) + " LOD warning(s), each with a fix (below; Mesh Editor > "
                       "LOD switching)";
        }
        statusIsError_ = finalizeFailed;
        lastImportedName_ = finalizeFailed ? std::string() : activeItem_.name;
        finishedOut = !finalizeFailed;
    }
    else
    {
        status_ = "Import FAILED (" + std::to_string(failures) + ") — see asset_import.log";
        statusIsError_ = true;
    }
}

#endif // WITH_EDITOR
