#include "editor/ui/ImportPanelInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include "editor/assets/AssetRegistry.h"
#include "editor/assets/MaterialFileGen.h" // I3: write named material files from glTF at import
#include "rendering/meshes/MeshManager.h" // CountSubmeshes for the slot count; ParseFileCpu to size an .obj
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kMaxMeshGroups: the shadow caster-group
                                                // budget the chunk-grid control spends from
#include "imgui.h"

// R21.3: the Import window's details pane: a texture set's, a skybox's and a mesh's options, a batch's, and the
// widgets they share.
namespace importpanel
{
    // TextDisabled that wraps at the pane edge: the details pane is resizable, and a path or a
    // sentence must not run off it (ImGui's TextDisabled never wraps).
    void TextDisabledWrapped(const std::string& text)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    // One field of a license text ("author:", "title:"), value trimmed and cut before a " (url)".
    std::string LicenseField(const std::string& text, const char* key)
    {
        std::istringstream in(text);
        std::string line;
        const std::string wanted = key;
        while (std::getline(in, line))
        {
            std::string lower = line;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const size_t at = lower.find(wanted);
            if (at == std::string::npos) { continue; }
            std::string value = line.substr(at + wanted.size());
            const size_t paren = value.find(" (");
            if (paren != std::string::npos) { value.resize(paren); }
            const size_t v0 = value.find_first_not_of(" \t");
            return v0 == std::string::npos ? std::string() : value.substr(v0);
        }
        return {};
    }

    // What the importer will write for one glTF material slot, in one line -- from the same verdict
    // (materialgen::ClassifyLeafCards) and the same choice the import uses. `choice`: 0 = auto (the
    // verdict), 1 = leaf card, 2 = surface.
    std::string MaterialImportPreview(const GltfMaterialDesc& d, int slot,
        const materialgen::LeafVerdict& verdict, int choice)
    {
        std::string line = "slot " + std::to_string(slot);
        if (!d.name.empty()) { line += " '" + d.name + "'"; }
        if (!d.albedoPath.empty()) { line += " (" + fs::path(d.albedoPath).filename().string() + ")"; }
        if (!d.valid) { return line + ": no material - the slot imports as 'auto'"; }
        float cutoff = 0.5f;
        const bool cutout = materialgen::IsAlphaCutout(d, &cutoff);
        const bool leaf = choice == 1 || (choice == 0 && verdict.leaf);
        char what[160];
        if (leaf && cutout)
        {
            snprintf(what, sizeof(what), "leaf card - twoSidedFoliage, alpha cutout %.2f, wind foliage", cutoff);
        }
        else if (leaf)
        {
            snprintf(what, sizeof(what), "leaf card - twoSidedFoliage, opaque, wind foliage");
        }
        else if (cutout)
        {
            snprintf(what, sizeof(what), "surface - alpha cutout %.2f, %s", cutoff,
                d.doubleSided ? "two-sided" : "single-sided");
        }
        else if (d.doubleSided)
        {
            snprintf(what, sizeof(what), "opaque; two-sided only if the surface is open (measured at import)");
        }
        else
        {
            snprintf(what, sizeof(what), "opaque");
        }
        line += std::string(": ") + what;
        // Auto says why; a choice says it was one.
        if (choice != 0) { line += " (chosen; measured: " + verdict.reason + ")"; }
        else if (verdict.candidate) { line += ". " + verdict.reason; }
        return line;
    }
} // namespace importpanel

// R21.3: the helpers live in namespace importpanel (ImportPanelInternal.h), split by responsibility over
// ImportPanel*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace importpanel;

void ImportPanel::LoadDetails(const Item& item)
{
    detailsPath_ = item.path;
    if (item.kind == Kind::TextureSet) { LoadTextureDetails(item); }
    else if (item.kind == Kind::Mesh) { LoadMeshDetails(item); }
    // A skybox's two questions (face size, calibration) are importer-wide values: nothing to seed.
}

void ImportPanel::LoadTextureDetails(const Item& item)
{
    dialogItem_ = item;
    dialogFiles_.clear();
    dialogCreatePreset_ = true;

    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(item.path, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        if (ec) { break; }
        if (!it->is_regular_file(ec)) { continue; }
        if (!IsConvertibleTexture(LowerExt(it->path()))) { continue; }
        DialogFile df;
        df.rel = fs::relative(it->path(), item.path, ec).generic_string();
        df.role = GuessTextureRole(it->path());
        std::error_code sizeEc;
        const uintmax_t bytes = fs::file_size(it->path(), sizeEc);
        if (!sizeEc)
        {
            char sizeText[32];
            snprintf(sizeText, sizeof(sizeText), "%.1f MB", double(bytes) / (1024.0 * 1024.0));
            df.sizeText = sizeText;
        }
        df.selected = true;
        dialogFiles_.push_back(std::move(df));
    }
    std::sort(dialogFiles_.begin(), dialogFiles_.end(),
        [](const DialogFile& a, const DialogFile& b) { return a.rel < b.rel; });
}

void ImportPanel::DrawSkyboxDetails(const Item& item)
{
    const float footerH = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 2.0f;
    ImGui::BeginChild("##skyBody", ImVec2(0.0f, -footerH), false);

    ImGui::SetNextItemWidth(140.0f);
    const char* faces[] = { "512", "1024", "2048" };
    int faceIdx = skyboxFaceSize_ >= 2048 ? 2 : (skyboxFaceSize_ >= 1024 ? 1 : 0);
    if (ImGui::Combo("Cube face size", &faceIdx, faces, 3))
    {
        skyboxFaceSize_ = faceIdx == 2 ? 2048 : (faceIdx == 1 ? 1024 : 512);
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "Edge of one cube face, in texels. The prefiltered specular sibling inherits it and "
            "spends 8 mips getting down to roughness 1, so this is also the sharpness ceiling for "
            "mirror reflections.");
    }

    ImGui::SetNextItemWidth(220.0f);
    ImGui::SliderFloat("Sky brightness", &skyTargetMedianLuma_, 0.0f, 0.6f, "%.3f");
    ImGui::SameLine();
    if (ImGui::SmallButton("Middle grey")) { skyTargetMedianLuma_ = 0.18f; }
    if (skyTargetMedianLuma_ <= 0.0f)
    {
        ImGui::TextDisabled("Calibration OFF: the source's radiance is written as-is.");
    }
    ImGui::Checkbox("Sun out of the sky's lighting", &skyRemoveSunFromIbl_);
    TextDisabledWrapped("Also writes the IBL siblings: _spec (GGX-prefiltered), _diffuse "
                        "(irradiance), and the shared brdf_lut.");

    // The reasoning stays one click away rather than being a wall above the controls.
    ImGui::Spacing();
    if (ImGui::TreeNode("What these do"))
    {
        ImGui::TextWrapped(
            "Sky brightness is the calibration target: the MEDIAN luminance the cubemap is scaled to. "
            "HDRI libraries are not calibrated to this engine's linear scale -- Poly Haven skies land "
            "around 0.6-0.9, and the manual exposure multiplier is 0.18*8 = 1.44, so an un-normalised "
            "sky puts roughly half its pixels above 1.0 before the tone curve even runs.");
        ImGui::TextWrapped(
            "The scale goes on the CUBE, so it reaches every consumer at once: background, ocean "
            "reflection, compose, and the prefiltered IBL siblings. Correcting this on the camera "
            "instead would darken the whole scene to fix one asset.");
        ImGui::TextWrapped(
            "0.18 = middle grey and is the default. Lower darkens the sky AND everything the sky "
            "lights, because it also feeds the water's reflection and the ambient fill. 0 disables "
            "calibration and keeps the source's own radiance.");
        ImGui::TextDisabled("The applied factor is logged as 'sky calib ... (+/-N.NN EV)'.");
        ImGui::Spacing();
        ImGui::TextWrapped(
            "Sun out of the sky's lighting: the sun disc is removed from the _spec and _diffuse "
            "siblings -- what the engine LIGHTS with. The display cube keeps it, so the sky still "
            "looks the same when you look up.");
        ImGui::TextWrapped(
            "Measured on rustig_koppie: the disc is 91.7% of the horizontal illuminance. An irradiance "
            "cube built from that is not a sky, it is a second sun spread over the whole hemisphere -- "
            "shadowless, occluded by nothing, and impossible to out-shine with the directional light "
            "that is supposed to BE the sun. It is why raising the sun never made the shadows read.");
        ImGui::TextWrapped(
            "Turn it OFF only for a sky used with no directional light of its own; then the fill is "
            "the only thing lighting the scene and it needs the sun in it.");
        ImGui::TextDisabled("The split is logged as 'sky sun REMOVED ... sun N + sky N'; those two "
                            "numbers are what to set the directional light from.");
        ImGui::TreePop();
    }
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::BeginDisabled(running_.load());
    if (ImGui::Button(item.alreadyInProject ? "Re-import" : "Import", ImVec2(120.0f, 0.0f)))
    {
        BeginImport(item, {}, true);
    }
    ImGui::EndDisabled();
}

void ImportPanel::DrawTextureDetails()
{
    int selCount = 0;
    for (const auto& f : dialogFiles_) { if (f.selected) { ++selCount; } }

    ImGui::TextDisabled("Textures to convert");
    ImGui::SameLine();
    if (ImGui::SmallButton("All")) { for (auto& f : dialogFiles_) { f.selected = true; } }
    ImGui::SameLine();
    if (ImGui::SmallButton("None")) { for (auto& f : dialogFiles_) { f.selected = false; } }
    ImGui::SameLine();
    ImGui::TextDisabled("%d of %d", selCount, static_cast<int>(dialogFiles_.size()));

    // File list fills the pane; the preset checkbox + Import stay pinned below it.
    const float footerH = ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetStyle().ItemSpacing.y;
    ImGui::BeginChild("##texFiles", ImVec2(0.0f, -footerH), true);
    for (size_t i = 0; i < dialogFiles_.size(); ++i)
    {
        DialogFile& f = dialogFiles_[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::Checkbox(f.rel.c_str(), &f.selected);
        if (!f.role.empty())
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "[%s]", f.role.c_str());
        }
        if (!f.sizeText.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", f.sizeText.c_str());
        }
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::Checkbox("Create material preset (synthesize MR)", &dialogCreatePreset_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "On: albedo + rough(+metal) + normal -> one material file in data/materials/.\n"
            "Off: just convert the selected images to DDS (no material).");
    }

    ImGui::BeginDisabled(selCount == 0 || running_.load());
    if (ImGui::Button(dialogItem_.alreadyInProject ? "Re-import" : "Import", ImVec2(120.0f, 0.0f)))
    {
        // Everything selected = a FULL import (empty whitelist): the destination folder is
        // synced to the run, stale outputs of deleted sources get cleaned. A subset = a
        // merge import: only the selected maps are converted/copied, existing outputs of
        // unselected maps are left untouched (unchecking never deletes).
        std::vector<std::string> includeRel;
        for (const auto& f : dialogFiles_) { if (f.selected) { includeRel.push_back(f.rel); } }
        if (includeRel.size() == dialogFiles_.size()) { includeRel.clear(); }
        BeginImport(dialogItem_, includeRel, dialogCreatePreset_);
    }
    ImGui::EndDisabled();
}

void ImportPanel::LoadMeshDetails(const Item& item)
{
    meshDialogItem_ = item;
    meshDialogNormalizeSpawn_ = false;
    meshDialogTargetM_ = 6.0f;
    meshDialogTopLevelNodes_ = ListSplittableTopLevelNodes(item.gltfFile);
    meshDialogSplitTopLevelNodes_ = false;

    const fs::path manifestPath = ImportManifestPath(ProjectDest(item), false);
    const float existingScale = ReadManifestSpawnScale(manifestPath);
    const std::vector<std::string> existingSplitNodes =
        ReadManifestSplitNodes(manifestPath);
    std::error_code ec;
    if (fs::is_regular_file(manifestPath, ec))
    {
        meshDialogNormalizeSpawn_ = existingScale > 0.0f;
    }
    if (existingScale > 0.0f)
    {
        meshDialogBakeIntoVertices_ = false; // it was imported as a spawnScale; keep it one
    }
    if (existingScale > 0.0f && item.worldSizeM > 0.0f)
    {
        meshDialogScaleMode_ = MeshScaleMode::TargetSide;
        meshDialogTargetM_ = item.worldSizeM * existingScale;
    }
    if (!existingSplitNodes.empty() && meshDialogTopLevelNodes_.size() > 1)
    {
        meshDialogSplitTopLevelNodes_ = true;
    }
    // A size baked INTO THE VERTICES is not in the import manifest at all -- it is the asset's own
    // mesh.json "bakeScale" (a split import: every part carries the same one). Seeding only from
    // the manifest left "Correct scale" off, and Re-import then baked the source's own size back
    // in: a palm imported at 4.5 m came back at its authored 11.2 m.
    {
        const fs::path meshAssetRoot = fs::path(ProjectDest(item)); // models/<name>/, see RecreateMeshAssets
        fs::path meshJson = meshAssetRoot / (item.name + ".mesh.json");
        if (!fs::is_regular_file(meshJson, ec) && !existingSplitNodes.empty())
        {
            meshJson = meshAssetRoot /
                (item.name + "_node_" + MeshAssetFileComponent(existingSplitNodes.front()) + ".mesh.json");
        }
        const float bakedScale = ReadAssetBakeScale(meshJson);
        if (bakedScale > 0.0f && bakedScale != 1.0f)
        {
            meshDialogNormalizeSpawn_ = true;
            meshDialogBakeIntoVertices_ = true;
            if (item.worldSizeM > 0.0f)
            {
                meshDialogScaleMode_ = MeshScaleMode::TargetSide;
                meshDialogTargetM_ = item.worldSizeM * bakedScale;
            }
            else
            {
                meshDialogScaleMode_ = MeshScaleMode::Multiplier;
                meshDialogMultiplier_ = bakedScale;
            }
        }
    }

    // LOD settings are deliberately STICKY across selections — the workflow is "tune the
    // sliders once, stamp several meshes with them". Seeding them per-asset was tried and
    // reverted the same day (2026-08-21): a mesh whose json carried no knobs silently reset
    // the widgets and the next bake threw the user's tuning away. The Reset button under the
    // sliders is the way back to defaults; what an asset ACTUALLY baked with lives in its
    // mesh.json, which non-dialog re-imports and the Mesh Editor's Save read directly.

    // Mesh chunking: seed from what the asset ALREADY carries, so selecting it shows the
    // truth rather than the previous mesh's widget state. Whole-file assets only (a split import
    // writes one sidecar per node and none of them is chunked — see RecreateMeshAssets).
    const int existingChunkGrid = ReadAssetChunkGrid(
        fs::path(ProjectDest(item)) / (item.name + ".mesh.json"));
    meshDialogChunk_ = existingChunkGrid > 0;
    meshDialogChunkGrid_ = existingChunkGrid > 0 ? existingChunkGrid : 6;
    // v1 chunks single-submesh meshes only. Read it once here (the bake would otherwise reject the
    // request and log it where nobody looks) so the pane can say so before the user commits.
    meshDialogSubmeshCount_ = static_cast<int>(
        std::max<size_t>(MeshManager::CountSubmeshes(item.gltfFile), 1));
    // "<N> tris" appears in both DescribeObj's and DescribeGltf's meta strings; 0 if absent.
    meshDialogTriCount_ = 0;
    if (const size_t at = item.meta.find(" tris"); at != std::string::npos)
    {
        size_t b = at;
        while (b > 0 && std::isdigit(static_cast<unsigned char>(item.meta[b - 1]))) { --b; }
        if (b < at) { meshDialogTriCount_ = std::atoi(item.meta.c_str() + b); }
    }

    // What each slot's material file will say -- the same calls WriteImportedMeshAsset and
    // MaterialFileGen make, so the preview cannot promise what the import does not do. The leaf
    // verdict is measured here (the geometry parsed, each two-sided cutout's alpha decoded): the
    // one moment the person can still say otherwise.
    meshDialogMaterials_.clear();
    meshDialogLeaf_.clear();
    meshDialogLeafChoice_.clear();
    if (IsGltfPath(item.gltfFile))
    {
        meshDialogLeaf_ = materialgen::ClassifyLeafCards(item.gltfFile);
        for (int slot = 0; slot < static_cast<int>(meshDialogLeaf_.size()); ++slot)
        {
            meshDialogMaterials_.push_back(MeshManager::DescribeGltfMaterial(item.gltfFile, slot));
        }
        meshDialogLeafChoice_.assign(meshDialogLeaf_.size(), 0);
    }
}

bool ImportPanel::LodSettingsNonDefault() const
{
    return meshDialogLodRatio_ != 1.0f || meshDialogLodError_ != 1.0f ||
           meshDialogLodPermissive_ || meshDialogLodPrune_ ||
           meshDialogLod3Mode_ != 0 || meshDialogFoliageKeep_ != 0.35f ||
           meshDialogLod3Ratio_ != 1.0f || meshDialogLod3Error_ != 1.0f ||
           meshDialogInnerRatio_ != 0.5f || meshDialogInnerError_ != 0.15f ||
           meshDialogFoliageGrow_ != 1.0f || meshDialogUvWeight_ != 0.0f ||
           meshDialogNormalWeight_ != 0.5f;
}

void ImportPanel::DrawMeshDetails(AssetRegistry& registry)
{
    const float footerH = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 2.0f;
    ImGui::BeginChild("##meshBody", ImVec2(0.0f, -footerH), false);

    // --- Size ------------------------------------------------------------------------------------
    ImGui::SeparatorText("Size");
    const bool haveSize = meshDialogItem_.worldSizeM > 0.0f;
    if (haveSize)
    {
        ImGui::Text("Authored longest side: %.3f m", meshDialogItem_.worldSizeM);
        if (meshDialogItem_.worldSizeM > 50.0f)
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f), "- likely centimetre-authored");
        }
    }
    else
    {
        ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
            "Mesh size could not be determined from the glTF bounds.");
    }

    // A multiplier needs no measured size, so only the target-side mode depends on the bounds.
    ImGui::Checkbox("Correct scale", &meshDialogNormalizeSpawn_);
    ImGui::BeginDisabled(!meshDialogNormalizeSpawn_);

    int mode = static_cast<int>(meshDialogScaleMode_);
    ImGui::SameLine();
    ImGui::BeginDisabled(!haveSize);
    if (ImGui::RadioButton("Target longest side", &mode, 0))
    {
        meshDialogScaleMode_ = MeshScaleMode::TargetSide;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::RadioButton("Multiplier", &mode, 1))
    {
        meshDialogScaleMode_ = MeshScaleMode::Multiplier;
    }
    if (!haveSize && meshDialogScaleMode_ == MeshScaleMode::TargetSide)
    {
        meshDialogScaleMode_ = MeshScaleMode::Multiplier; // the only mode that still works
    }

    float factor = 1.0f;
    if (meshDialogScaleMode_ == MeshScaleMode::TargetSide)
    {
        ImGui::SetNextItemWidth(110.0f);
        ImGui::InputFloat("Target longest side (m)", &meshDialogTargetM_, 0.0f, 0.0f, "%.2f");
        meshDialogTargetM_ = std::clamp(meshDialogTargetM_, 0.01f, 1000.0f);
        factor = haveSize ? meshDialogTargetM_ / meshDialogItem_.worldSizeM : 1.0f;
    }
    else
    {
        ImGui::SetNextItemWidth(110.0f);
        ImGui::InputFloat("Multiply by", &meshDialogMultiplier_, 0.0f, 0.0f, "%.4f");
        meshDialogMultiplier_ = std::clamp(meshDialogMultiplier_, 0.0001f, 10000.0f);
        ImGui::SameLine();
        if (ImGui::SmallButton("cm -> m")) { meshDialogMultiplier_ = 0.01f; }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("The usual case: the asset was authored in centimetres.");
        }
        factor = meshDialogMultiplier_;
    }

    ImGui::Checkbox("Bake into vertices", &meshDialogBakeIntoVertices_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(
            "ON  - the factor is applied to the VERTEX POSITIONS when the .mesh.bin is baked.\n"
            "      The mesh ends up in metres and instances spawn at scale 1, so bounds, the\n"
            "      size readout and anything else reading model space all agree.\n\n"
            "OFF - the old behaviour: a spawnScale on the asset. It corrects only the SPAWN;\n"
            "      model space stays in the source unit, which is why the tent mesh measures\n"
            "      418 x 227 x 284 and every instance carries scale 0.0107.\n\n"
            "Changing the factor re-bakes: it is part of the geometry freshness hash.");
    }
    const char* where = meshDialogBakeIntoVertices_ ? "into the vertices" : "as the asset's spawn scale";
    if (haveSize)
    {
        ImGui::TextDisabled("%.3f m -> %.3f m   (x %.6f, %s)", meshDialogItem_.worldSizeM,
            meshDialogItem_.worldSizeM * factor, factor, where);
    }
    else
    {
        ImGui::TextDisabled("x %.6f, %s", factor, where);
    }
    ImGui::EndDisabled();

    // What the confirm path consumes. Exactly one of the two is non-neutral.
    meshDialogBakeScale_ = (meshDialogNormalizeSpawn_ && meshDialogBakeIntoVertices_)
        ? factor : 1.0f;
    meshDialogPendingSpawnScale_ = (meshDialogNormalizeSpawn_ && !meshDialogBakeIntoVertices_)
        ? factor : 0.0f;

    // --- Parts -----------------------------------------------------------------------------------
    if (meshDialogTopLevelNodes_.size() > 1)
    {
        ImGui::SeparatorText("Parts");
        ImGui::Checkbox("Split by top-level nodes", &meshDialogSplitTopLevelNodes_);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
                "Create one spawnable content-browser asset per top-level prop.\n"
                "The glTF stays as one file; each asset uses a #node selector.");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%d props detected",
            static_cast<int>(meshDialogTopLevelNodes_.size()));
        if (meshDialogSplitTopLevelNodes_)
        {
            ImGui::Indent();
            const size_t previewCount = std::min<size_t>(
                meshDialogTopLevelNodes_.size(), 6);
            for (size_t i = 0; i < previewCount; ++i)
            {
                ImGui::BulletText("%s", meshDialogTopLevelNodes_[i].c_str());
            }
            if (previewCount < meshDialogTopLevelNodes_.size())
            {
                ImGui::TextDisabled("... and %d more",
                    static_cast<int>(meshDialogTopLevelNodes_.size() - previewCount));
            }
            ImGui::Unindent();
        }
    }

    // --- Materials -------------------------------------------------------------------------------
    ImGui::SeparatorText("Materials");
    if (meshDialogMaterials_.empty())
    {
        ImGui::TextDisabled("No glTF materials (OBJ): every slot imports as 'auto'.");
    }
    else
    {
        for (size_t i = 0; i < meshDialogMaterials_.size(); ++i)
        {
            const GltfMaterialDesc& d = meshDialogMaterials_[i];
            const materialgen::LeafVerdict& verdict = meshDialogLeaf_[i];
            int& choice = meshDialogLeafChoice_[i];
            ImGui::PushID(static_cast<int>(i));
            if (d.valid)
            {
                // Leaf card or surface, per material: auto is the measured verdict, the other two
                // are the person's word and reach existing assets too (see the note below).
                const std::string autoLabel = verdict.leaf ? "Auto: leaf card" : "Auto: surface";
                const char* labels[] = { autoLabel.c_str(), "Leaf card", "Surface" };
                // Wide enough for the longest label and the arrow: at 8.5 font sizes "Auto: surface"
                // was clipped to "Auto: surfac".
                ImGui::SetNextItemWidth(ImGui::CalcTextSize("Auto: leaf card").x +
                    ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f);
                ImGui::Combo("##leaf", &choice, labels, IM_ARRAYSIZE(labels));
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip(
                        "Leaf card: twoSidedFoliage shading (light through the leaf) and wind sway.\n"
                        "Surface: lit as an opaque card, rigid.\n"
                        "Auto measures how much of the surface the alpha cutout removes:\n"
                        "a leaf card cuts %.0f%% or more away; a curtain or a door barely any.",
                        materialgen::kLeafCutShare * 100.0f);
                }
                ImGui::SameLine();
            }
            else
            {
                ImGui::Bullet();
            }
            ImGui::TextWrapped("%s", MaterialImportPreview(d, static_cast<int>(i), verdict, choice).c_str());
            ImGui::PopID();
        }
        TextDisabledWrapped("Auto: what a NEW asset and its NEW data/materials file get; an existing one keeps "
            "what it has. Leaf card / Surface: applied on Import, Re-import and Recreate, to the existing "
            "assets too -- their wind slot and their material's shading are switched, every other edit stays.");
    }

    // --- LOD generation (collapsed: the defaults are the shipped chain and rarely need touching) ---
    ImGui::Spacing();
    const bool lodChanged = LodSettingsNonDefault();
    if (ImGui::CollapsingHeader(lodChanged ? "LOD generation  (changed)###lodGeneration" :
                                             "LOD generation  (defaults)###lodGeneration"))
    {
        ImGui::TextDisabled("Three coarser levels, built per submesh over the SAME vertex buffer.");

        // Chunking and the harsh last level are a known-bad pair, and nothing downstream catches
        // it -- the bake succeeds and the damage only shows up as deformed dunes and low-sun
        // shadow banding much later. Stated here, next to the toggle, rather than in a comment
        // nobody reads at 2am.
        if (meshDialogChunk_ && meshDialogLod3Mode_ == 1)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.62f, 0.16f, 1.0f));
            ImGui::TextWrapped("Chunking is ON and so is Aggressive LOD3. Terrain manifests turn "
                               "LOD3 off: its loose 0.25 error budget deforms dune silhouettes, and "
                               "the far-clipmap shadow casters are tuned against low-sun banding.");
            ImGui::PopStyleColor();
            if (ImGui::SmallButton("Turn off Aggressive LOD3")) { meshDialogLod3Mode_ = 2; }
            ImGui::Spacing();
        }

        ImGui::SeparatorText("Every level (LOD1-3)");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Triangle target", &meshDialogLodRatio_, 0.25f, 2.0f, "x%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Scales the per-level triangle targets: 50 / 25 / 12.5 %% of LOD0 (UE's chain, an\n"
                              "asset with no leaf cards), 50 / 25 / 12 %% (foliage, terrain).\n"
                              "Below 1 = more aggressive LODs, above 1 = keep more geometry.");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Error budget", &meshDialogLodError_, 0.01f, 4.0f, "x%.2f", ImGuiSliderFlags_Logarithmic);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("UE's chain (no leaf cards): a CAP on the simplifier's error, a share of the mesh's\n"
                              "size -- 1 = none (UE's MaxDeviation 0), 0.1 = a tenth: the cure for one collapse that\n"
                              "ruins a level (the import's LOD warnings say when). Foliage and terrain: a multiplier\n"
                              "over their 0.02 / 0.05 / 0.12 budgets (relative to mesh extents).");

        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Normal weight", &meshDialogNormalWeight_, 0.0f, 2.0f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Attribute-aware simplification on EVERY slot, weighting the NORMAL.\n"
                              "LODs are index buffers over ONE shared vertex buffer, so a surviving\n"
                              "vertex keeps the normal computed for the LOD0 surface around it; a\n"
                              "position-only collapse is blind to that, and the shading normal stops\n"
                              "matching the geometry it is drawn on. This costs normal distortion like\n"
                              "position error instead. It shows on terrain under a low sun (a degree of\n"
                              "normal error is a large N.L change) and on smooth glossy surfaces: at 0\n"
                              "small_yacht's hull showed wedges of light 3 m from the eye. The Tessy DAG\n"
                              "takes the same weight. Default 0.5 for a new import (the yacht is baked at\n"
                              "0.5); 0 = the old position-only bake, byte for byte. A bulk re-import keeps\n"
                              "each asset's own mesh.json value (absent = 0).");

        ImGui::Checkbox("Allow collapses across attribute seams", &meshDialogLodPermissive_);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "meshopt_SimplifyPermissive.\n\n"
                "WARNING - wrecks masked FOLIAGE. Alpha-card leaves hit a hard topological floor\n"
                "without it (a palm's frond slot barely reduces across the whole chain), and turning\n"
                "it on does reduce them AND reports a LOWER geometric error - but the leaf blades\n"
                "collapse into spikes, because a position-only metric cannot see that a leaf's shape\n"
                "lives in its silhouette and UV island. Check the wireframe, not the error number.\n\n"
                "Fine for solid props (rocks, trunks, hard-surface) that have UV seams but real volume.");
        ImGui::Checkbox("Drop small disconnected parts", &meshDialogLodPrune_);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("meshopt_SimplifyPrune. Removes whole loose components once their\n"
                              "removal fits the error budget. No effect on meshes whose parts are\n"
                              "large (a palm frond is one connected 80-triangle grid, not loose cards).");

        ImGui::SeparatorText("LOD3 only (the last, harshest level)");
        {
            const char* modes[] = { "Auto (aggressive only with leaf cards)", "Aggressive", "Normal (UE-like, 12%%)" };
            ImGui::SetNextItemWidth(260.0f);
            ImGui::Combo("LOD3", &meshDialogLod3Mode_, modes, 3);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Aggressive: the LAST level cuts hard -- solid slots to ~5%% of their triangles at a\n"
                              "loose error budget (0.25 of the mesh's size), foliage slots via the leaf prune below.\n"
                              "Normal: 12%% at the 0.12 budget, as LODs 1-2 (UE's chain halves to 12.5%% with no budget).\n"
                              "Auto (the default, nothing written): aggressive only for an asset with leaf-card slots --\n"
                              "a tree's LOD3 switches by the distance/radius curve, anything else's by its deviation,\n"
                              "and the harsh budget put a boat's LOD3 kilometres out. Terrain: Normal.");
        // Both multipliers scale LOD3's AGGRESSIVE bases and are read nowhere else, so with the
        // toggle off they are inert. Greyed rather than hidden: the value still round-trips through
        // mesh.json, and a control that silently does nothing is worse than one that says so.
        ImGui::BeginDisabled(meshDialogLod3Mode_ == 2);
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("LOD3 triangle target", &meshDialogLod3Ratio_, 0.25f, 4.0f, "x%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("LOD3's OWN multiplier over its harsh base target (5%% solid; also\n"
                              "scales the kept-leaf interior decimation). Separate from the chain-\n"
                              "wide Triangle target above, so the last level can be pushed alone.");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("LOD3 error budget", &meshDialogLod3Error_, 0.25f, 4.0f, "x%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("LOD3's OWN multiplier over its loose base error (0.25 of mesh extent).\n"
                              "Raise it when stubborn small parts (husk scales) refuse to collapse\n"
                              "at the default budget.");
        ImGui::EndDisabled();

        ImGui::SeparatorText("Foliage only (slots marked in windFoliage)");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Leaf UV weight", &meshDialogUvWeight_, 0.0f, 2.0f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Every level. Attribute-aware simplification for foliage slots: makes UV\n"
                              "distortion cost like position error, so collapses stop smearing the\n"
                              "leaf texture into streaks. ~0.5-1.0 is the useful range; 0 = classic\n"
                              "position-only collapse.");

        // The leaf prune is LOD3-only AND never runs on a chunked mesh (BuildLodsCpu gates it on
        // !chunkedSubsets, because it APPENDS vertices and a chunk's submesh table cannot absorb
        // that). On terrain the whole group is dead weight, so say so instead of letting four
        // sliders imply they do something.
        const bool pruneDead = meshDialogChunk_;
        ImGui::BeginDisabled(pruneDead);
        if (pruneDead)
        {
            ImGui::TextDisabled("Leaf prune (LOD3) - not run on a chunked mesh");
        }
        else
        {
            ImGui::TextDisabled("Leaf prune - LOD3 only");
        }
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Foliage prune keep", &meshDialogFoliageKeep_, 0.0f, 1.0f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("LOD3 foliage: fraction of whole leaves KEPT (the rest are removed and\n"
                              "the survivors grow by 1/sqrt(keep) to hold the silhouette density).\n"
                              "Leaf slots come from windFoliage. 0 or 1 = no prune (plain meshopt,\n"
                              "which stalls on alpha-card crowns).");
        // 0 or 1 means the prune never runs, and these three only describe what it does to the
        // leaves it keeps.
        const bool pruneOff = !(meshDialogFoliageKeep_ > 0.0f && meshDialogFoliageKeep_ < 1.0f);
        ImGui::BeginDisabled(pruneOff);
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Leaf inner target", &meshDialogInnerRatio_, 0.05f, 1.0f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("LOD3: fraction of the KEPT leaves' triangles that survives the interior\n"
                              "decimation (LockBorder pins each card's outline, so the inside can be\n"
                              "crushed hard - the silhouette cannot move). Lower = flatter leaves.");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Leaf inner error", &meshDialogInnerError_, 0.02f, 0.6f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Error budget for the leaf interior decimation (relative to mesh extent).\n"
                              "Raise it if the inner target is not being reached.");
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderFloat("Leaf grow", &meshDialogFoliageGrow_, 0.0f, 1.5f, "%.2f");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How much the kept leaves inflate to compensate the pruned area.\n"
                              "1 = full 1/sqrt(keep) compensation (holds silhouette density but can\n"
                              "read FLUFFIER than the source crown), 0 = survivors stay authored size.");
        ImGui::EndDisabled(); // pruneOff
        ImGui::EndDisabled(); // pruneDead (chunked mesh)

        if (lodChanged)
        {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f), "Non-default LOD settings");
            ImGui::SameLine();
            if (ImGui::SmallButton("Reset"))
            {
                meshDialogLodRatio_ = 1.0f;
                meshDialogLodError_ = 1.0f;
                meshDialogLodPermissive_ = false;
                meshDialogLodPrune_ = false;
                meshDialogLod3Mode_ = 0;
                meshDialogFoliageKeep_ = 0.35f;
                meshDialogLod3Ratio_ = 1.0f;
                meshDialogLod3Error_ = 1.0f;
                meshDialogInnerRatio_ = 0.5f;
                meshDialogInnerError_ = 0.15f;
                meshDialogFoliageGrow_ = 1.0f;
                meshDialogUvWeight_ = 0.0f;
                meshDialogNormalWeight_ = 0.5f;
            }
        }
    }

    // --- Mesh chunking (collapsed: only large ground/terrain surfaces want it) --------------------
    // NOT shadow-only any more. A chunked mesh is LODed and drawn PER CHUNK from the camera, and the
    // same per-chunk tier drives its shadow casters — caster == receiver by construction, which is
    // what retired the terrain self-shadow artefacts. The shadow side additionally gains per-chunk
    // bounds, so a shadow page rasterizes only the tiles that reach it instead of the whole surface.
    const bool splitting = meshDialogSplitTopLevelNodes_ && meshDialogTopLevelNodes_.size() > 1;
    const bool multiSubmesh = meshDialogSubmeshCount_ > 1;
    const bool blocked = splitting || multiSubmesh;
    char chunkHeader[96];
    if (meshDialogChunk_ && !blocked)
    {
        snprintf(chunkHeader, sizeof(chunkHeader), "Mesh chunking  (%d x %d)###meshChunking",
            meshDialogChunkGrid_, meshDialogChunkGrid_);
    }
    else
    {
        snprintf(chunkHeader, sizeof(chunkHeader), "Mesh chunking  (off)###meshChunking");
    }
    if (ImGui::CollapsingHeader(chunkHeader))
    {
        ImGui::TextDisabled("Splits LOD0 into a grid of tiles that LOD and draw independently.");
        ImGui::BeginDisabled(blocked);
        ImGui::Checkbox("Split into chunks", &meshDialogChunk_);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip(
                "For LARGE GROUND SURFACES (terrain, an island, a big floor) - not for props.\n\n"
                "CAMERA: each tile picks its own LOD by its own distance, so a 400 m surface stops\n"
                "being one LOD decision. SHADOWS: each tile is a separate caster with its own\n"
                "bounds, so a shadow page draws only the tiles that reach it - and because the\n"
                "caster uses the SAME per-chunk LOD the camera just drew, the surface can no longer\n"
                "shadow itself with geometry it is not showing.\n\n"
                "Tiles are simplified with their shared borders LOCKED, so coarse LODs cannot crack\n"
                "apart at the seams. LOD0 is a loss-free reorder of the original triangles.");
        }
        if (multiSubmesh)
        {
            ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
                "Unavailable: %d material submeshes (chunking is single-submesh only).",
                meshDialogSubmeshCount_);
        }
        else if (splitting)
        {
            ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
                "Unavailable while \"Split by top-level nodes\" is on - the parts are props.");
        }

        ImGui::BeginDisabled(blocked || !meshDialogChunk_);
        ImGui::SetNextItemWidth(150.0f);
        // ONE %d: ImGui formats the slider label with exactly one int argument, so a "%d x %d"
        // format would read a second one off the stack. The grid shape is spelled out below.
        ImGui::SliderInt("Tiles per axis", &meshDialogChunkGrid_, 1, 100, "%d");
        ImGui::EndDisabled();
        meshDialogChunkGrid_ = std::clamp(meshDialogChunkGrid_, 1, 100);

        if (meshDialogChunk_ && !blocked)
        {
            const int grid = meshDialogChunkGrid_;
            const int tiles = grid * grid;
            if (grid < 2)
            {
                ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
                    "1 x 1 is the whole mesh - the bake leaves it unchunked.");
            }
            else if (meshDialogItem_.worldSizeM > 0.0f)
            {
                // Tiles over the mesh's XZ box; empty cells emit nothing, so this is an upper bound.
                ImGui::TextDisabled("%d x %d = up to %d tiles, ~%.1f m each.", grid, grid, tiles,
                    meshDialogItem_.worldSizeM / static_cast<float>(grid));
            }
            else
            {
                ImGui::TextDisabled("%d x %d = up to %d tiles.", grid, grid, tiles);
            }

            // WHAT ACTUALLY LIMITS THE GRID: triangles per tile, not tile count. Tiles simplify
            // with their shared borders LOCKED, so only a tile's INTERIOR can reduce — as tiles
            // shrink the perimeter/area ratio rises and the LOD chain collapses. Measured on the
            // 82,944-triangle island (LOD3 as a fraction of LOD0; lower is better):
            //   384 tris/tile -> 0.17    176 -> 0.33    102 -> 0.43    46 -> 0.57    11 -> 1.00
            // i.e. past roughly 300 triangles per tile the coarse LODs stop paying for themselves,
            // and by ~50 they do nothing at all. That happens well BEFORE memory becomes the issue.
            if (meshDialogTriCount_ > 0)
            {
                const double perTile = static_cast<double>(meshDialogTriCount_) / tiles;
                if (perTile < 100.0)
                {
                    ImGui::TextColored(ImVec4(0.92f, 0.35f, 0.30f, 1.0f),
                        "~%.0f triangles per tile - too fine: locked tile borders leave nothing\n"
                        "to simplify, so the coarse LODs will barely reduce (or not at all).", perTile);
                }
                else if (perTile < 300.0)
                {
                    ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
                        "~%.0f triangles per tile - the coarse LODs start losing their reduction\n"
                        "here (locked borders). Prefer 300+ per tile.", perTile);
                }
                else
                {
                    ImGui::TextDisabled("~%.0f triangles per tile.", perTile);
                }
            }

            // The other cost is linear and dominated by GPU BUFFERS: per-(page, group) draw args +
            // per-(page, group) counter + per-(view, group) Rung-0 args. Page-setup GPU time is
            // ~19 ns/frame per group (measured at 1042 groups), i.e. negligible next to the memory.
            const double kBytesPerGroup =
                static_cast<double>(vsm::kPoolPageCount) * (sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) + sizeof(std::uint32_t)) +
                static_cast<double>(render::MaxShadowViews()) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) * render::kFrameCount;
            const double mb = tiles * kBytesPerGroup / (1024.0 * 1024.0);
            const bool heavy = mb > 64.0;
            if (heavy)
            {
                ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
                    "%d caster groups = ~%.0f MB of shadow buffers (%.0f KB each). No hard cap, but\n"
                    "this is real VRAM, shared with every other mesh in the level.",
                    tiles, mb, kBytesPerGroup / 1024.0);
            }
            else
            {
                ImGui::TextDisabled("%d caster groups = ~%.1f MB of shadow buffers (%.0f KB each),"
                                    " shared per level.", tiles, mb, kBytesPerGroup / 1024.0);
            }
        }
    }
    ImGui::EndChild();
    ImGui::Separator();

    // Zero when the correction went into the vertices -- the asset must NOT also carry a
    // spawnScale, or the factor would be applied twice.
    const float selectedSpawnScale = meshDialogPendingSpawnScale_;
    const std::vector<std::string> selectedSplitNodes =
        meshDialogSplitTopLevelNodes_ ? meshDialogTopLevelNodes_ :
        std::vector<std::string>{};
    // 0 rather than -1: an explicit "no chunks" must ERASE a chunkGrid the asset already carries,
    // or clearing the checkbox would silently leave the old value in mesh.json.
    const int selectedChunkGrid =
        (meshDialogChunk_ && selectedSplitNodes.empty() && meshDialogSubmeshCount_ <= 1)
            ? meshDialogChunkGrid_ : 0;
    // The per-material leaf/surface choices that are not "auto", by glTF material index.
    std::map<int, bool> selectedLeafChoices;
    for (size_t i = 0; i < meshDialogLeaf_.size() && i < meshDialogLeafChoice_.size(); ++i)
    {
        if (meshDialogLeafChoice_[i] != 0 && meshDialogLeaf_[i].materialIndex >= 0)
        {
            selectedLeafChoices[meshDialogLeaf_[i].materialIndex] = meshDialogLeafChoice_[i] == 1;
        }
    }

    ImGui::BeginDisabled(running_.load());
    if (ImGui::Button(meshDialogItem_.alreadyInProject ? "Re-import" : "Import", ImVec2(120.0f, 0.0f)))
    {
        const MeshLoadOptions dialogLod = DialogLodOptions();
        BeginImport(meshDialogItem_, {}, true, {}, {}, selectedSpawnScale,
            selectedSplitNodes, true, selectedChunkGrid, &dialogLod, &selectedLeafChoices);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!meshDialogItem_.alreadyInProject || running_.load());
    const bool recreateMeshJson = ImGui::Button("Recreate JSON + re-bake bin");
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip(
            "Regenerate the spawnable .mesh.json asset(s) AND re-bake the .mesh.bin geometry\n"
            "from the staging source - that is what applies changed scale / LOD / chunk settings.\n"
            "Textures are not re-converted and nothing is copied out of staging.");
    }
    if (recreateMeshJson)
    {
        const MeshLoadOptions dialogLod = DialogLodOptions();
        // A leaf/surface choice rewrites material definitions in place; the session's caches hold
        // those by path, so they are published below like the async import's (see PollImport).
        const std::map<std::string, std::uint64_t> materialsBefore = SnapshotMaterialDefinitions();
        const bool recreated = RecreateMeshAssets(meshDialogItem_,
            selectedSpawnScale, selectedSplitNodes, selectedChunkGrid, &dialogLod, &selectedLeafChoices);
        status_ = recreated ?
            (selectedSplitNodes.empty() ?
                "Recreated mesh JSON for " + meshDialogItem_.name :
                "Recreated " + std::to_string(selectedSplitNodes.size()) +
                " split mesh JSON files for " + meshDialogItem_.name) :
            "Failed to recreate mesh JSON for " + meshDialogItem_.name;
        lodWarnings_ = TakeLodWarnings();
        if (recreated && !lodWarnings_.empty())
        {
            status_ += "  -- " + std::to_string(lodWarnings_.size()) + " LOD warning(s), each with a fix (below)";
        }
        statusIsError_ = !recreated;
        if (recreated)
        {
            registry.Refresh();
            // Feed the SAME invalidation the async flow gets (see Draw's tail): the re-baked
            // bin + rewritten json, keyed by asset name so placed instances respawn.
            lastImportedName_ = meshDialogItem_.name;
            lastImportedFiles_.clear();
            const fs::path dst = ProjectDest(meshDialogItem_);
            lastImportedFiles_.push_back(NormalizeRelativePath(
                dst / (meshDialogItem_.name + ".mesh.json")));
            lastImportedFiles_.push_back(NormalizeRelativePath(
                dst / (meshDialogItem_.name + ".mesh.bin")));
            for (std::string& changed : ChangedMaterialDefinitions(materialsBefore, SnapshotMaterialDefinitions()))
            {
                lastImportedFiles_.push_back(std::move(changed));
            }
            pendingInvalidate_ = true;
        }
    }
}

void ImportPanel::DrawBatchDetails()
{
    ImGui::Text("%d items selected", static_cast<int>(batch_.size()));
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear")) { batch_.clear(); }
    ImGui::Separator();

    int bigNewMeshes = 0;
    const float footerH = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 2.0f;
    ImGui::BeginChild("##batchBody", ImVec2(0.0f, -footerH), false);
    for (const std::string& path : batch_)
    {
        const Item* item = FindItem(path);
        if (!item) { continue; }
        ImGui::TextColored(KindColor(item->kind), "%-4s", KindLabel(item->kind));
        ImGui::SameLine();
        ImGui::TextUnformatted(item->name.c_str());
        ImGui::SameLine();
        ImGui::TextColored(ImportStatusColor(item->importStatus), "%s", ImportStatusBadge(item->importStatus));
        if (item->kind == Kind::Mesh && !item->alreadyInProject && item->worldSizeM > 50.0f)
        {
            ++bigNewMeshes;
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f), "%.0f m", item->worldSizeM);
        }
    }
    ImGui::Spacing();
    ImGui::TextWrapped(
        "Each one imports with the settings it already has: a re-import repeats the asset's own "
        "mesh.json and import manifest; a NEW mesh comes in at its authored size, unsplit, with "
        "the default LODs. One at a time, in this order.");
    if (bigNewMeshes > 0)
    {
        ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
            "%d new mesh%s measure%s over 50 m (likely centimetres): import %s alone to set a size.",
            bigNewMeshes, bigNewMeshes == 1 ? "" : "es", bigNewMeshes == 1 ? "s" : "",
            bigNewMeshes == 1 ? "it" : "them");
    }
    ImGui::EndChild();
    ImGui::Separator();

    ImGui::BeginDisabled(running_.load() || !reimportQueue_.empty());
    char label[48];
    snprintf(label, sizeof(label), "Import %d", static_cast<int>(batch_.size()));
    if (ImGui::Button(label, ImVec2(120.0f, 0.0f)))
    {
        for (const std::string& path : batch_)
        {
            if (FindItem(path)) { reimportQueue_.push_back(path); }
        }
    }
    ImGui::EndDisabled();
}

void ImportPanel::DrawDetails(AssetRegistry& registry)
{
    if (batch_.size() > 1)
    {
        DrawBatchDetails();
        return;
    }
    const Item* found = FindItem(selectedPath_);
    if (!found)
    {
        int waiting = 0;
        for (const Item& it : items_) { if (NeedsImport(it)) { ++waiting; } }
        ImGui::TextDisabled("Pick an item on the left to see how it imports.");
        ImGui::TextDisabled("%d of %d staged item%s need%s importing.", waiting,
            static_cast<int>(items_.size()), items_.size() == 1 ? "" : "s", waiting == 1 ? "s" : "");
        ImGui::Spacing();
        ImGui::TextDisabled("Ctrl+click or Shift+click picks several to import in one go.");
        return;
    }
    const Item item = *found; // copy: an import finishing below rescans items_
    if (detailsPath_ != item.path) { LoadDetails(item); }

    // --- Header: what it is, where it goes, whose it is --------------------------------------------
    ImGui::TextColored(KindColor(item.kind), "%s", KindLabel(item.kind));
    ImGui::SameLine();
    ImGui::TextUnformatted(item.name.c_str());
    ImGui::SameLine();
    const bool importing = running_.load() && activeItem_.path == item.path;
    if (importing)
    {
        ImGui::TextColored(ImVec4(0.55f, 0.80f, 1.0f, 1.0f), "importing...");
    }
    else
    {
        ImGui::TextColored(ImportStatusColor(item.importStatus), "%s", ImportStatusBadge(item.importStatus));
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", ImportStatusHint(item.importStatus)); }
    }
    TextDisabledWrapped(item.meta);

    if (item.license.empty())
    {
        ImGui::TextColored(ImVec4(0.90f, 0.70f, 0.20f, 1.0f), "No license");
        ImGui::SameLine();
        ImGui::TextDisabled("- add source.txt or license.txt so CREDITS.md records it");
    }
    else
    {
        const std::string licenseType = LicenseSummary(item.license);
        const std::string author = LicenseField(item.license, "author:");
        ImGui::TextColored(ImVec4(0.50f, 0.85f, 0.50f, 1.0f), "%s",
            licenseType.empty() ? "Credited" : licenseType.c_str());
        if (!author.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("by %s", author.c_str());
        }
        if (ImGui::IsItemHovered() && ImGui::BeginTooltip())
        {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36.0f);
            ImGui::TextUnformatted(item.license.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }
    TextDisabledWrapped(fs::path(item.path).generic_string() + "  ->  " +
        (moveIntoProject_ ? fs::path(ProjectDest(item)).generic_string() : std::string("(stays in import_staging)")));
    ImGui::Separator();

    if (item.kind == Kind::Mesh) { DrawMeshDetails(registry); }
    else if (item.kind == Kind::TextureSet) { DrawTextureDetails(); }
    else { DrawSkyboxDetails(item); }
}

#endif // WITH_EDITOR
