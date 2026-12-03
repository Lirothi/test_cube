#include "editor/ui/MeshEditorPanel.h"
#if WITH_EDITOR

#include "core/JsonField.h" // R9.6: jsonfield::Value -- value()'s conversions, no throw outside the loader

#include "editor/assets/MeshRestPose.h"
#include "rendering/meshes/MeshManager.h"

#include "ocean/BuoyancyJson.h"
#include "physics/CollisionJson.h"
#include "rendering/shadows/TessySettings.h" // the Tessy section: the process's DAG prune / fold and tessy.lod
#include "rendering/meshes/TessyBuildKnobs.h" // R24: the DAG prune / fold

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <vector>

// R21.3: the Mesh Editor's sections of one asset -- buoyancy (pontoons), the vessel, the LOD switch, Tessy, the
// rest pose, the wind's foliage per slot (from MeshEditorPanel.cpp, bodies verbatim).

float MeshEditorPanel::WindFoliageForSlot(size_t slot) const
{
    const auto it = doc_.find("windFoliage");
    if (it == doc_.end() || !it->is_array() || slot >= it->size()) { return 0.0f; }
    const auto& v = (*it)[slot];
    return v.is_number() ? v.get<float>() : 0.0f;
}

void MeshEditorPanel::DrawBuoyancySection(int& hoveredPontoonThisFrame)
{
    buoyancy::Settings settings;
    if (const auto block = doc_.find("buoyancy"); block != doc_.end()) { buoyancy::ReadSettings(*block, settings); }
    const std::string geometry = jsonfield::Value(doc_, "geometry", std::string());
    const buoyancy::Layout layout = buoyancy::Resolve(settings, geometry);
    bool changed = false;

    ImGui::TextDisabled("Used by placed instances whose Inspector says \"Floats on the ocean\".");
    if (!layout.Valid())
    {
        ImGui::TextColored(ImVec4(0.96f, 0.62f, 0.16f, 1.0f),
            "No pontoons: nothing of this mesh is below its waterline at this draft.");
    }

    // --- How it floats ------------------------------------------------------------------------
    bool autoDraft = settings.draft < 0.0f;
    if (ImGui::Checkbox("Automatic draft", &autoDraft))
    {
        settings.draft = autoDraft ? -1.0f : layout.draft;
        changed = true;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Automatic = a quarter of the hull's height (keel to gunwale, %.2f m here).",
            layout.hullHeight);
    }
    ImGui::BeginDisabled(autoDraft);
    float draft = autoDraft ? layout.draft : settings.draft;
    if (ImGui::SliderFloat("Draft (m)", &draft, 0.01f, std::max(layout.hullHeight, 0.05f), "%.3f"))
    {
        settings.draft = std::max(draft, 0.0f);
        changed = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("How deep the hull sits in calm water: the waterline above the mesh's lowest\n"
                          "point. Automatic pontoons sit ON this waterline and follow it.");
    }
    if (ImGui::SliderFloat("Inertia", &settings.inertia, 0.25f, 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic))
    {
        changed = true;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Added mass. 1 = the calibrated hull. Higher = the SAME draft, but heave, pitch\n"
                          "and roll answer the waves sqrt(x) slower: a heavy boat wallows, a float bobs.");
    }
    if (ImGui::SliderFloat("Damping", &settings.damping, 0.0f, 1.0f, "%.2f"))
    {
        changed = true;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Damping ratio of the heave: 0 rings on forever, 1 settles without overshoot.");
    }

    // --- Where it floats ----------------------------------------------------------------------
    ImGui::SeparatorText("Pontoons");
    if (settings.pontoons.empty())
    {
        ImGui::TextDisabled("Automatic: %d on the hull's waterplane (re-placed with the draft).",
            static_cast<int>(layout.pontoons.size()));
    }
    else
    {
        ImGui::TextDisabled("Authored: %d.", static_cast<int>(settings.pontoons.size()));
    }
    if (ImGui::Button("Place automatically"))
    {
        buoyancy::Settings automatic = settings;
        automatic.pontoons.clear();
        settings.pontoons = buoyancy::Resolve(automatic, geometry).pontoons;
        changed = true;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Write the automatic layout into the mesh as pontoons you can edit.");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(settings.pontoons.empty());
    if (ImGui::Button("Use automatic"))
    {
        settings.pontoons.clear();
        changed = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("Drop the authored pontoons: the runtime places them from the hull itself.");
    }

    // Editing an automatic pontoon turns the whole set into authored ones -- the row you touched
    // cannot stay automatic while it holds your number.
    std::vector<buoyancy::Pontoon> rows = settings.pontoons.empty() ? layout.pontoons : settings.pontoons;
    int removeIndex = -1;
    bool rowsChanged = false;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        ImGui::PushID(static_cast<int>(2000 + i));
        float v[4] = { rows[i].center.x, rows[i].center.y, rows[i].center.z, rows[i].radius };
        ImGui::SetNextItemWidth(-ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x);
        if (ImGui::DragFloat4("##pontoon", v, 0.005f, 0.0f, 0.0f, "%.3f"))
        {
            rows[i].center = Math::float3(v[0], v[1], v[2]);
            rows[i].radius = std::max(v[3], 0.01f);
            rowsChanged = true;
        }
        if (ImGui::IsItemHovered())
        {
            hoveredPontoonThisFrame = static_cast<int>(i);
            ImGui::SetTooltip("Pontoon %d: centre x, y, z and radius, in the mesh's metres.", static_cast<int>(i));
        }
        ImGui::SameLine();
        if (ImGui::Button("x", ImVec2(ImGui::GetFrameHeight(), 0.0f))) { removeIndex = static_cast<int>(i); }
        if (ImGui::IsItemHovered()) { hoveredPontoonThisFrame = static_cast<int>(i); }
        ImGui::PopID();
    }
    if (removeIndex >= 0)
    {
        rows.erase(rows.begin() + removeIndex);
        rowsChanged = true;
    }
    if (ImGui::Button("Add pontoon"))
    {
        // At the middle of the set, the average size: a starting point to drag, not a guess.
        buoyancy::Pontoon added;
        added.center = Math::float3(0.0f, layout.waterline, 0.0f);
        added.radius = 0.25f;
        if (!rows.empty())
        {
            Math::float3 sum(0.0f);
            float radius = 0.0f;
            for (const buoyancy::Pontoon& p : rows) { sum += p.center; radius += p.radius; }
            added.center = sum / static_cast<float>(rows.size());
            added.radius = radius / static_cast<float>(rows.size());
        }
        rows.push_back(added);
        rowsChanged = true;
    }
    if (rowsChanged)
    {
        settings.pontoons = std::move(rows);
        changed = true;
    }

    if (changed)
    {
        const nlohmann::json block = buoyancy::WriteSettings(settings);
        if (block.empty()) { doc_.erase("buoyancy"); } // absent == automatic everything
        else { doc_["buoyancy"] = block; }
    }
    ImGui::TextDisabled("Applies to placed instances on Save.");
}

// mesh.json "vessel": is this asset a boat, and what kind (docs/play_mode_plan.md). Saved with the rest; a placed copy takes it at its next spawn, a running Play with --set vessel.*.
void MeshEditorPanel::DrawVesselSection()
{
    bool isVessel = doc_.contains("vessel") && doc_["vessel"].is_object();
    if (ImGui::Checkbox("This is a powered boat", &isVessel))
    {
        if (isVessel) { doc_["vessel"] = nlohmann::json::object(); }
        else { doc_.erase("vessel"); }
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("A copy floats and moves in Play, and E takes its helm: W S throttle, A D rudder."); }
    if (!isVessel) { return; }
    nlohmann::json& block = doc_["vessel"];
    physics::VesselSettings settings;
    physics::ReadVesselSettings(block, settings);
    const auto drawPoint = [&block](const char* label, const char* key, Math::float3 value)
    {
        if (ImGui::DragFloat3(label, &value.x, 0.01f)) { block[key] = physics::WriteVec3(value); }
    };
    drawPoint("Bow's way", "forward", settings.forward);
    drawPoint("Propeller (m)", "propeller", settings.propeller);
    drawPoint("Helmsman's eyes (m)", "helmEye", settings.helmEye);
    // The table's groups as headings; a placed copy may say the race's groups for itself (Inspector > Boat).
    bool first = true;
    physics::VesselGroup group = physics::VesselGroup::Engine;
    for (const physics::VesselKey& key : physics::VesselKeys())
    {
        if (first || key.group != group)
        {
            group = key.group;
            first = false;
            ImGui::SeparatorText(physics::VesselGroupName(group));
        }
        float value = settings.*(key.member);
        if (ImGui::DragFloat(key.label, &value, key.speed, key.lo, key.hi, "%.3f")) { block[key.key] = value; }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s\n\nmesh.json vessel.%s, every copy%s", key.hint, key.key,
                physics::VesselGroupPerCopy(key.group) ? "; one copy may say its own (Inspector > Boat)" : "");
        }
    }
}

// LOD switching: the report (rendering/meshes/LodSwitchReport.h, the importer's too) as a table and its warnings with what
// to do about each.
void MeshEditorPanel::DrawLodSwitchSection(const lodreport::Report& report)
{
    if (report.rows.empty())
    {
        ImGui::TextDisabled("No LODs: the mesh is under 128 triangles, or not baked yet (Save bakes it).");
        return;
    }
    ImGui::TextWrapped("%s", report.method.c_str());
    ImGui::TextDisabled("%s", report.context.c_str());
    ImGui::PushTextWrapPos(-1.0f);
    if (ImGui::BeginTable("##lodSwitch", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("LOD");
        ImGui::TableSetupColumn("Tris");
        ImGui::TableSetupColumn("Dev, m");
        ImGui::TableSetupColumn("Screen");
        ImGui::TableSetupColumn("From");
        ImGui::TableSetupColumn("Mesh px");
        ImGui::TableSetupColumn("Dev px");
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < report.rows.size(); ++i)
        {
            const lodreport::Row& row = report.rows[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("%zu", i);
            ImGui::TableNextColumn(); ImGui::Text("%u", row.tris);
            if (i > 0 && report.rows[0].tris > 0 && ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%.0f %% of LOD0, %.0f %% of LOD%zu", 100.0 * row.tris / report.rows[0].tris,
                                  report.rows[i - 1].tris ? 100.0 * row.tris / report.rows[i - 1].tris : 0.0, i - 1);
            }
            ImGui::TableNextColumn();
            if (i == 0) { ImGui::TextDisabled("-"); } else { ImGui::Text("%.4f", static_cast<double>(row.deviation)); }
            ImGui::TableNextColumn();
            if (i == 0 || row.screenSize <= 0.0f) { ImGui::TextDisabled("-"); }
            else { ImGui::Text("%.4f", static_cast<double>(row.screenSize)); }
            ImGui::TableNextColumn();
            if (i == 0 || !report.switches) { ImGui::TextDisabled(i == 0 ? "0" : "per chunk"); }
            else if (row.skipped)
            {
                ImGui::TextDisabled("skipped");
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("LOD%zu comes in at %s together with LOD%zu, so it is never drawn: both deviate alike (a part\n"
                                      "both lose decides it, or they are the same triangles). Harmless -- it costs its index\n"
                                      "buffer only.", i, lodreport::Metres(row.distance).c_str(), i + 1);
                }
            }
            else { ImGui::TextUnformatted(lodreport::Metres(row.distance).c_str()); }
            ImGui::TableNextColumn();
            if (i == 0 || !report.switches || row.meshPx <= 0.0f) { ImGui::TextDisabled("-"); }
            else { ImGui::Text("%.1f", static_cast<double>(row.meshPx)); }
            ImGui::TableNextColumn();
            if (i == 0 || !report.switches || row.meshPx <= 0.0f) { ImGui::TextDisabled("-"); }
            else { ImGui::Text("%.2f", static_cast<double>(row.popPx)); }
        }
        ImGui::EndTable();
    }
    ImGui::PopTextWrapPos();
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("One copy at scale 1 (a larger copy switches proportionally farther), on UE's reference view\n"
                          "(1920 x 1080, 90 degrees). Dev = how far this LOD's surface lies from LOD0's at worst (measured\n"
                          "at the bake). Screen = UE's screen size. From = the camera's distance to the copy's centre where\n"
                          "this LOD is first drawn (UE's temporal dither fades it in over lod.temporalLag). Mesh px = the\n"
                          "bounding sphere's diameter there, 1080p pixels; Dev px = the deviation there -- the pop.");
    }
    if (report.warnings.empty())
    {
        ImGui::TextDisabled("No warnings.");
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.62f, 0.16f, 1.0f));
    for (const lodreport::Warning& w : report.warnings)
    {
        ImGui::Bullet();
        ImGui::SameLine();
        ImGui::TextUnformatted(w.text.c_str());
        if (!w.fix.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::Indent();
            ImGui::TextUnformatted(("Fix: " + w.fix).c_str());
            ImGui::Unindent();
            ImGui::PopStyleColor();
        }
    }
    ImGui::PopStyleColor();
}

// Tessy (docs/tessy_plan.md): every bake stores each LOD cut into clusters (<= 128 triangles) and, from v5 on, the cluster
// DAG over LOD0; a load cuts the clusters into meshlets (<= 64 vertices) for the mesh shaders. None of it has a switch of
// its own per asset: the DAG takes the LOD section's weights, the process's prune and fold, and the frame's tessy.* knobs
// decide who draws it. This section shows what the bin holds.
void MeshEditorPanel::DrawTessySection()
{
    if (binInfo_.lods.empty())
    {
        ImGui::TextDisabled("No .mesh.bin to read yet (Save bakes it).");
        return;
    }
    const MeshManager::BinaryInfo& info = binInfo_;
    const MeshManager::BinaryDagInfo& dag = info.dag;
    const double lod0Tris = static_cast<double>(std::max<std::uint32_t>(info.lods[0].totalTris, 1u));
    ImGui::TextDisabled(".mesh.bin v%u, %u vertices. Every bake stores these; there is no per-asset switch.", info.version,
                        info.vertexCount);

    // The discrete LODs: what the classic paths draw, and what the cluster paths (VSM pages, the lamps' atlases, the SDSM
    // partitions, the camera's G-buffer) draw while tessy.lod is off.
    ImGui::PushTextWrapPos(-1.0f); // a cell does not wrap: its column fits its widest value
    if (ImGui::BeginTable("##tessyLods", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("LOD");
        ImGui::TableSetupColumn("Triangles");
        ImGui::TableSetupColumn("Clusters");
        ImGui::TableSetupColumn("Tris/cluster");
        ImGui::TableSetupColumn("Meshlets");
        ImGui::TableSetupColumn("Deviation (m)");
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < info.lods.size(); ++i)
        {
            const MeshManager::BinaryLodInfo& lod = info.lods[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("%zu", i);
            ImGui::TableNextColumn(); ImGui::Text("%u", lod.totalTris);
            ImGui::TableNextColumn();
            if (lod.clusters > 0) { ImGui::Text("%u", lod.clusters); } else { ImGui::TextDisabled("none"); }
            ImGui::TableNextColumn();
            if (lod.clusters > 0) { ImGui::Text("%.1f", static_cast<double>(lod.totalTris) / lod.clusters); }
            ImGui::TableNextColumn();
            if (lod.meshlets > 0) { ImGui::Text("%u", lod.meshlets); }
            ImGui::TableNextColumn();
            if (i == 0) { ImGui::TextDisabled("-"); } else { ImGui::Text("%.4f", static_cast<double>(lod.error)); }
        }
        ImGui::EndTable();
    }
    ImGui::PopTextWrapPos();
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("A cluster is a run of <= 128 triangles / 256 vertices of one LOD inside one material slot; a load\n"
                          "cuts each into meshlets of <= 64 vertices (one mesh shader group each). Deviation = the LOD's\n"
                          "worst distance from LOD0, object space.");
    }

    ImGui::Spacing();
    if (dag.clusters == 0)
    {
        ImGui::TextDisabled(info.version < 5 ? "No cluster DAG in this file (v%u): a load builds one only under\n"
                                               "--tessy-lod-build or mesh.json \"tessyLod\": true; --tessy-upgrade adds it."
                                             : "No cluster DAG in this file (v%u): the bake built none (see its log line).",
                            info.version);
    }
    else
    {
        const MeshManager::BinaryDagLevel& leaves = dag.levels.empty() ? MeshManager::BinaryDagLevel{} : dag.levels[0];
        ImGui::Text("Cluster DAG: %u clusters in %zu levels over %u slot(s), %u meshlets", dag.clusters, dag.levels.size(),
                    dag.submeshes, dag.meshlets);
        ImGui::Text("Triangles over all levels %llu (x%.2f of LOD0); roots %u clusters, %llu tris (%.1f %% of LOD0) at %.4f m",
                    static_cast<unsigned long long>(dag.triangles), static_cast<double>(dag.triangles) / lod0Tris,
                    dag.rootClusters, static_cast<unsigned long long>(dag.rootTriangles),
                    100.0 * static_cast<double>(dag.rootTriangles) / lod0Tris, static_cast<double>(dag.rootError));
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("The roots are the coarsest the DAG goes: under tessy.lod a far copy draws no fewer triangles\n"
                              "than this. Leaf cards (foliage slots) leave whole once the error passes their size (prune);\n"
                              "a surface simplifies until its borders lock it.");
        }
        if (leaves.triangles != static_cast<std::uint64_t>(info.lods[0].totalTris))
        {
            ImGui::TextDisabled("(the DAG's level 0 holds %llu triangles, LOD0 %u)",
                                static_cast<unsigned long long>(leaves.triangles), info.lods[0].totalTris);
        }
        ImGui::PushTextWrapPos(-1.0f);
        if (ImGui::BeginTable("##tessyDag", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
        {
            ImGui::TableSetupColumn("Level");
            ImGui::TableSetupColumn("Clusters");
            ImGui::TableSetupColumn("Triangles");
            ImGui::TableSetupColumn("% of LOD0");
            ImGui::TableSetupColumn("Error (m)");
            ImGui::TableHeadersRow();
            for (size_t l = 0; l < dag.levels.size(); ++l)
            {
                const MeshManager::BinaryDagLevel& lv = dag.levels[l];
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%zu", l);
                ImGui::TableNextColumn(); ImGui::Text("%u", lv.clusters);
                ImGui::TableNextColumn(); ImGui::Text("%llu", static_cast<unsigned long long>(lv.triangles));
                ImGui::TableNextColumn(); ImGui::Text("%.1f", 100.0 * static_cast<double>(lv.triangles) / lod0Tris);
                ImGui::TableNextColumn();
                if (lv.maxError <= 0.0f) { ImGui::TextDisabled("0"); }
                else if (lv.minError < lv.maxError * 0.999f)
                {
                    ImGui::Text("%.4f .. %.4f", static_cast<double>(lv.minError), static_cast<double>(lv.maxError));
                }
                else { ImGui::Text("%.4f", static_cast<double>(lv.maxError)); }
            }
            ImGui::EndTable();
        }
        ImGui::PopTextWrapPos();
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Level 0 = LOD0's clusters; each level simplifies groups of ~16 clusters to half. A slot's own\n"
                              "levels are counted in the row of their depth, so a slot that stops early leaves later rows\n"
                              "thinner. Error = the deviation each cluster of the level carries (object space): the cut takes\n"
                              "a cluster where that error spans tessy.lodPixelError pixels.");
        }
    }

    // What shaped it and who uses it. The weights are the LOD section's own keys (below), so a change there rebakes the
    // DAG with the LODs on Save; prune and fold are the process's (--tessy-lod-prune / --tessy-lod-fold).
    ImGui::Spacing();
    size_t foliageSlots = 0;
    for (size_t s = 0; s < slots_.size(); ++s) { foliageSlots += WindFoliageForSlot(s) > 0.0f ? 1u : 0u; }
    ImGui::TextDisabled("Shaped by: normal weight %.2f, leaf UV weight %.2f (%zu foliage slot(s)) -- LOD generation below;",
                        static_cast<double>(jsonfield::Value(doc_, "lodNormalWeight", 0.0f)),
                        static_cast<double>(jsonfield::Value(doc_, "foliageUvWeight", 0.0f)), foliageSlots);
    ImGui::TextDisabled("leaf prune %s, double-sided fold %s (this process: --tessy-lod-prune / --tessy-lod-fold).",
                        tessy::g_lodPrune_game ? "on" : "off", tessy::g_lodFold_game ? "on" : "off");
    ImGui::TextDisabled("Drawn: tessy.lod %s, DAG pixel error %.2f px x this asset's scale %.2f (LOD generation below).",
                        tessy::g_lod_game ? "ON" : "off", static_cast<double>(tessy::g_lodPixelError_game),
                        static_cast<double>(jsonfield::Value(doc_, "lodPixelErrorScale", 1.0f)));
}

void MeshEditorPanel::DrawRestPoseSection()
{
    const std::string geometry = jsonfield::Value(doc_, "geometry", std::string());
    const std::optional<Math::float3> rest = restpose::Read(doc_);
    bool pivotAtBase = jsonfield::Value(doc_, "pivot", std::string()) == "base";
    if (ImGui::Checkbox("Pivot at the base (re-bakes on Save)", &pivotAtBase))
    {
        if (pivotAtBase) { doc_["pivot"] = "base"; }
        else { doc_.erase("pivot"); }
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Moves the model origin to where the mesh meets the ground: the lowest point,\n"
                          "centred on its footing. A part split out of a bigger file keeps that file's layout\n"
                          "otherwise -- a pivot a metre beside the plant, so wind and yaw swing it round.\n"
                          "Copies already placed move with the geometry by the same offset.");
    }
    ImGui::TextWrapped("How a NEW copy lies when it is spawned, placed or dropped into the viewport "
        "(the drag ghost shows it). Copies already in a level keep their own rotation.");
    const auto write = [this](const Math::float3& r)
    {
        const auto round2 = [](float v) { return std::round(v * 100.0f) / 100.0f; };
        doc_["restRotationDeg"] = nlohmann::json::array({ round2(r.x), round2(r.y), round2(r.z) });
    };
    if (rest)
    {
        float v[3] = { rest->x, rest->y, rest->z };
        if (ImGui::DragFloat3("Rotation (deg)", v, 0.5f, -180.0f, 180.0f, "%.1f"))
        {
            write(Math::float3(v[0], v[1], v[2]));
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("pitch, yaw, roll -- the level's rotationDeg order. Spawn turns it further\n"
                              "by its random yaw about the vertical; place by the item's yawDeg.");
        }
        ImGui::Text("Pivot raised %.3f m so the lowest point rests on the ground", restpose::Lift(geometry, *rest));
    }
    else
    {
        ImGui::TextDisabled("Upright, as authored.");
    }
    if (ImGui::Button("Lay flat (auto)"))
    {
        if (const std::optional<Math::float3> automatic = restpose::Auto(geometry)) { write(*automatic); }
        else { restPoseStatus_ = "Could not read the geometry: " + geometry; }
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Onto its broadest side: the axis its surface is thinnest along points up,\n"
                          "a cupped shape rim-down (how a wave leaves a shell), a long one along its length.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Upright") && rest)
    {
        doc_.erase("restRotationDeg");
    }
    if (!restPoseStatus_.empty()) { ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.45f, 1.0f), "%s", restPoseStatus_.c_str()); }
    ImGui::TextDisabled("Applies to new copies on Save.");
}

void MeshEditorPanel::SetWindFoliageForSlot(size_t slot, float value)
{
    // Keep the array exactly slot-count long so entry i always addresses submesh i; a short array
    // would silently shift every weight past the gap onto the wrong submesh.
    std::vector<float> weights(slots_.size(), 0.0f);
    for (size_t i = 0; i < weights.size(); ++i) { weights[i] = WindFoliageForSlot(i); }
    if (slot < weights.size()) { weights[slot] = value; }

    bool allZero = true;
    for (float w : weights) { if (w > 0.0f) { allZero = false; break; } }
    // All-zero means "no foliage authored" — drop the key so the runtime's alpha-mask default
    // applies again instead of pinning every slot to woody.
    if (allZero) { doc_.erase("windFoliage"); }
    else { doc_["windFoliage"] = weights; }
}

#endif // WITH_EDITOR
