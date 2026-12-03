#include "editor/EditorControllerInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <memory>
#include <string>

#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "editor/scene/EditorRaceTracks.h"
#include "editor/commands/RenameObjectCommand.h"
#include "editor/commands/SetMaterialCommand.h"
#include "editor/commands/SpawnMeshCommand.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/EditorIntentResolver.h"

// R21.3: the editor's panels -- each registered once with its slot and order, then drawn with the popups.
// R21.3: the helpers live in namespace editorcontroller (EditorControllerInternal.h), split by responsibility over
// EditorController*.cpp; this using-directive gives them the lookup the anonymous namespace gave.
using namespace editorcontroller;

// R21.1: Draw's phase -- the editor's panels into the extension registry, once.
void EditorController::RegisterPanels()
{
    EditorExtensionRegistry::RegisterBuiltins(extensions_);

    RegisterAssetPanels();
    RegisterBuildAndErrorPanels();
    RegisterScenePanels();

    extensionsRegistered_ = true;
}

// R25: RegisterPanels' contentBrowser to materialEditor (the assets' panels), as they were there and in its order.
void EditorController::RegisterAssetPanels()
{
    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "contentBrowser",
        "Content Browser",
        &showContentBrowser_,
        true,
        [this](EditorContext& panelCtx)
        {
            UpdateThumbnailEnvironment(panelCtx.scene);

            const ContentBrowserAction action =
                contentBrowser_.Draw(assetRegistry_, selectedAsset_, extensions_,
                    document_, selection_.Primary(), panelCtx.renderer, thumbnailCache_,
                    &showContentBrowser_);
            if (!action.HasAction())
            {
                return;
            }

            // Opening the importer needs no asset — handle before the asset lookup.
            if (action.type == ContentBrowserAction::Type::OpenImportWindow)
            {
                showImportPanel_ = true;
                return;
            }

            const EditorAssetRecord* asset = assetRegistry_.FindById(action.asset);
            if (!asset)
            {
                return;
            }

            if (action.type == ContentBrowserAction::Type::ReimportAsset)
            {
                showImportPanel_ = true;
                importPanel_.BeginReimport(*asset, assetRegistry_);
            }
            else if (action.type == ContentBrowserAction::Type::EditMesh)
            {
                showMeshEditor_ = true;
                meshEditor_.Open(asset->path);
            }
            else if (action.type == ContentBrowserAction::Type::EditMaterial)
            {
                // I2: material id.key is the NAME (file stem); asset->path is the file.
                showMaterialEditor_ = true;
                materialEditor_.Open(asset->id.key, asset->path);
            }
            else if (action.type == ContentBrowserAction::Type::SpawnObject)
            {
                const IEditorObjectFactory* factory = extensions_.FindObjectFactory(action.objectFactoryType);
                if (!factory || !factory->CanBuildFromAsset(asset))
                {
                    return;
                }

                nlohmann::json objectJson = factory->BuildDefaultJson(asset, panelCtx, assetRegistry_);
                commandStack_.Execute(panelCtx, std::make_unique<SpawnMeshCommand>(std::move(objectJson)));
            }
            else if (action.type == ContentBrowserAction::Type::AssignMaterial)
            {
                const EditorObjectId primary = selection_.Primary();
                EditorObject* selected = document_.Find(primary);
                if (asset->id.type != EditorAssetType::MaterialPreset ||
                    !selected ||
                    selected->type != "staticMesh")
                {
                    levelStatus_ = "Select a static mesh before assigning a material";
                    return;
                }

                commandStack_.Execute(panelCtx,
                    std::make_unique<SetMaterialCommand>(primary, asset->id.key));
            }
            else if (action.type == ContentBrowserAction::Type::OpenLevel ||
                action.type == ContentBrowserAction::Type::OpenLevelPreservingCamera)
            {
                if (asset->id.type != EditorAssetType::Level)
                {
                    return;
                }
                const bool preserveCamera =
                    action.type == ContentBrowserAction::Type::OpenLevelPreservingCamera;
                RequestOpenLevelPath(panelCtx.levelManager, asset->path, preserveCamera);
            }
        }, 10)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "importAssets",
        "Import Assets",
        &showImportPanel_,
        true,
        [this](EditorContext& panelCtx)
        {
            // H3: importer window. It refreshes the AssetRegistry itself on completion; the
            // 2s poll picks up the new DDS/models entries too.
            if (importPanel_.Draw(assetRegistry_, &showImportPanel_))
            {
                // Everything a re-import invalidates in a session that is already running:
                // the path-keyed caches drop the entries whose file was rewritten, and the
                // objects standing on them get respawned. See ApplyImportInvalidation.
                ApplyImportInvalidation(panelCtx,
                    importPanel_.LastImportedName(),
                    importPanel_.LastImportedFiles());
                // The Mesh Editor edits an IN-MEMORY copy of its .mesh.json, loaded when the
                // asset was opened. The import just rewrote that file, and the panel's next
                // Save would dump the pre-import document back over it — erasing the LOD
                // settings the import persisted and re-baking the geometry to defaults
                // (user-hit 2026-08-21: coconut LOD3 339 -> 511 tris, 100% repro with both
                // windows open). Re-open so the panel edits what the import actually wrote;
                // covers split sidecars too via the models/<name> prefix.
                const std::string& imported = importPanel_.LastImportedName();
                if (!imported.empty() && !meshEditor_.CurrentPath().empty())
                {
                    // Copy, not a reference: Open() resets panel state including path_.
                    const std::string reopen = meshEditor_.CurrentPath();
                    const std::string current =
                        std::filesystem::path(reopen).generic_string();
                    if (current.rfind("models/" + imported, 0) == 0)
                    {
                        meshEditor_.Open(reopen);
                    }
                }
            }
        }, 60)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "meshEditor",
        "Mesh Editor",
        &showMeshEditor_,
        true,
        [this](EditorContext& panelCtx)
        {
            // J: edit a models/<name>/<name>.mesh.json's render defaults (materials/renderLayer/
            // spawnScale/texOffsScale). Opened by double-clicking the mesh asset in the browser.
            // Save live-applies to placed instances via panelCtx (scene/document/renderer).
            meshEditor_.Draw(panelCtx, assetRegistry_, &showMeshEditor_,
                [this](const std::string& materialName, const std::string& materialPath)
                {
                    materialEditor_.Open(materialName, materialPath);
                    showMaterialEditor_ = true;
                });
        }, 70)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "materialEditor",
        "Material Editor",
        &showMaterialEditor_,
        true,
        [this](EditorContext& panelCtx)
        {
            // I2: edit a data/materials/<name>.json (textures/params/flags/shader). Save
            // re-registers the preset, evicts its cache, and respawns referencing objects.
            materialEditor_.Draw(panelCtx, assetRegistry_, &showMaterialEditor_);
        }, 80)); // R10.1: its order
}

// R25: RegisterPanels' buildDistribution and levelErrors, as they were there and in its order.
void EditorController::RegisterBuildAndErrorPanels()
{
    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "buildDistribution",
        "Build Distribution",
        &showBuildDistPanel_,
        true,
        [this](EditorContext& /*panelCtx*/)
        {
            BuildDistributionPanel::Hooks hooks;
            hooks.levelDirty = [this] { return document_.IsDirty(); };
            hooks.saveLevel = [this](std::string& why)
            {
                if (!mcpLevelHost_.levelManager) { why = "the level manager is not up yet"; return false; }
                return mcpLevelHost_.Save(why);
            };
            hooks.playing = [this] { return playing_; };
            hooks.selectObject = [this](const std::string& level, const std::string& object, std::string& why)
            {
                // The cook names a content path; the document may hold an absolute one.
                std::string open = NormalizeLevelPath(document_.LevelPath());
                std::string named = NormalizeLevelPath(level);
                const auto lower = [](std::string& s) { for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); } };
                lower(open);
                lower(named);
                const bool same = open == named ||
                    (open.size() > named.size() && open.compare(open.size() - named.size(), named.size(), named) == 0 &&
                     open[open.size() - named.size() - 1u] == '/');
                if (!same)
                {
                    why = "'" + object + "' is in " + level + ": open that level first";
                    return false;
                }
                for (const EditorObject& obj : document_.Objects())
                {
                    if (obj.name != object) { continue; }
                    selection_.Replace(obj.id);
                    showInspector_ = true;
                    return true;
                }
                why = "the open level has no object named '" + object + "' (renamed or deleted since the check)";
                return false;
            };
            buildDistPanel_.Draw(&showBuildDistPanel_, hooks);
        }, 100)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "levelErrors",
        "Level Errors",
        &showLevelErrors_,
        true,
        [this](EditorContext& /*panelCtx*/)
        {
            // J: list every placed object with a missing asset (geometry / material / texture).
            // The objects still exist and are grouped under "Bad Assets" in the outliner; they
            // just render nothing. Clicking a row selects the object.
            if (!ImGui::Begin("Level Errors", &showLevelErrors_))
            {
                ImGui::End();
                return;
            }
            if (assetErrors_.empty())
            {
                ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1.0f), "No asset errors in this level.");
                ImGui::End();
                return;
            }
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "%zu object(s) with missing assets:",
                assetErrors_.size());
            ImGui::Separator();
            for (const EditorObject& obj : document_.Objects())
            {
                const auto it = assetErrors_.find(obj.id.value);
                if (it == assetErrors_.end()) { continue; }
                ImGui::PushID(static_cast<int>(obj.id.value));
                const std::string header = (obj.name.empty() ? obj.type : obj.name) +
                    "  (" + std::to_string(it->second.size()) + ")";
                if (ImGui::Selectable(header.c_str()))
                {
                    selection_.Clear();
                    selection_.Add(obj.id, false);
                }
                ImGui::Indent();
                for (const std::string& msg : it->second)
                {
                    ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.5f, 1.0f), "- %s", msg.c_str());
                }
                ImGui::Unindent();
                ImGui::PopID();
            }
            ImGui::End();
        }, 90)); // R10.1: its order
}

// R25: RegisterPanels' sceneOutliner to viewportGizmo (the scene's panels, the command bar), in its order.
void EditorController::RegisterScenePanels()
{
    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "sceneOutliner",
        "Scene Outliner",
        &showOutliner_,
        true,
        [this](EditorContext& panelCtx)
        {
            const OutlinerAction outlinerAction = outliner_.Draw(document_, selection_, assetErrors_, &showOutliner_);
            if (outlinerAction.type == OutlinerAction::Type::DeleteObject)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                DeleteSelection(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_, levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::DuplicateObject)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                DuplicateSelection(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_, levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::FrameSelection)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                if (!FrameSelection(panelCtx.renderer,
                        panelCtx.scene,
                        document_,
                        selection_))
                {
                    levelStatus_ = "Nothing to frame";
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::GroupSelection)
            {
                // Right-clicking a row outside the selection selects it first, as every
                // other entry in that menu does -- otherwise "Group" would act on
                // something other than what is highlighted, which is the one thing a
                // context menu must never do.
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                EditorIntent intent;
                intent.kind = EditorIntentKind::Command;
                intent.action = "group";
                intent.sourceLabel = "outliner";
                intent.target.scope = EditorIntentScope::Selected;
                intent.params["name"] = outlinerAction.nameValue;
                // THROUGH THE SAME ACTION THE MODEL USES, not a second implementation of
                // grouping: one undo entry, one set of rules about what a group name may
                // be, and a menu that cannot drift from the phrase that does the same.
                const EditorActionContext actionCtx{ panelCtx, assetRegistry_, extensions_ };
                const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
                if (!ExecuteIntent(actionCtx, commandStack_, preview, levelStatus_))
                {
                    levelStatus_ = preview.problem.empty() ? levelStatus_ : preview.problem;
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::RenameObject)
            {
                const EditorObject* object = document_.Find(outlinerAction.target);
                if (object)
                {
                    commandStack_.Execute(panelCtx, std::make_unique<RenameObjectCommand>(
                        outlinerAction.target,
                        object->name,
                        outlinerAction.nameValue));
                }
            }
            else if (outlinerAction.type == OutlinerAction::Type::SetEnabled ||
                outlinerAction.type == OutlinerAction::Type::SetEnvEnabled)
            {
                if (!selection_.Contains(outlinerAction.target))
                {
                    selection_.Replace(outlinerAction.target);
                }
                SetSelectionEnabled(EditorActionContext{ panelCtx, assetRegistry_, extensions_ },
                    commandStack_,
                    outlinerAction.enabledValue,
                    levelStatus_);
            }
            else if (outlinerAction.type == OutlinerAction::Type::SetGroupEnabled)
            {
                // The category's own box: its rows, not the selection -- switching a folder off is not a
                // request to select a hundred lamps. The rows' own action, so one undo entry and the same
                // rules (rows already in the asked-for state are left out of it).
                nlohmann::json params;
                params["enabled"] = outlinerAction.enabledValue;
                RunEditorAction(EditorActionContext{ panelCtx, assetRegistry_, extensions_ }, commandStack_,
                    MakeActionIntent("setEnabled", params), outlinerAction.targets, levelStatus_);
            }
        }, 20)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "inspector",
        "Inspector",
        &showInspector_,
        true,
        [this](EditorContext& panelCtx)
        {
            inspector_.Draw(panelCtx, commandStack_, assetRegistry_, extensions_, &showInspector_);
            // A course's "Race the bots" (EditorRaceTracks.h): the grid is set, the session starts at this frame's end.
            if (editorrace::TakeBotRacePlay()) { playRequest_ = PlayRequest{ PlayRequest::Kind::Play, false, true }; }
        }, 30)); // R10.1: its order

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "commandHistory",
        "Command History",
        &showCommandHistory_,
        true,
        [this](EditorContext& panelCtx)
        {
            commandHistory_.Draw(panelCtx, commandStack_, &showCommandHistory_);
        }, 40)); // R10.1: its order

    // E8: registered only when something can actually parse a phrase. With no source
    // available the panel is not hidden or greyed out -- it is not there at all, because
    // a text box that answers nothing is a control that lies about what the editor does.
    if (commandBar_.AnySourceAvailable())
    {
        extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
            "commandBar",
            "Command Bar",
            &showCommandBar_,
            true,
            [this](EditorContext& panelCtx)
            {
                commandBar_.Draw(panelCtx, commandStack_, assetRegistry_, extensions_,
                    buryDepthPercent_, &showCommandBar_);
            }, 50)); // R10.1: its order
    }

    // THE MODEL CHAT PANEL IS GONE, folded into the Command Bar. It was the same model
    // behind a second input box, and the person had to know which box a sentence
    // belonged in -- a distinction the thing that understands the sentence can make
    // better than the person writing it. The Command Bar now answers conversation too
    // (EditorIntentKind::Chat), in the same transcript, and offers a button when it
    // thinks the editor could carry something out.

    extensions_.RegisterPanel(std::make_unique<EditorLambdaPanel>(
        "viewportGizmo",
        "Viewport/Gizmo",
        nullptr,
        false,
        [this](EditorContext& panelCtx)
        {
            viewportGizmo_.Update(panelCtx, commandStack_, assetRegistry_, extensions_);
        }, 0, EditorPanelSlot::AfterWindows)); // R10.1: its order (drawn after the windows)
}

// R21.1: Draw's phase -- the registry's panels in their slots, and the unsaved-changes popup between them.
void EditorController::DrawPanelsAndPopups(DrawFrame& f)
{
    // Draw's locals this phase uses (DrawFrame).
    LevelManager& levelManager = f.levelManager;
    EditorContext& ctx = *f.ctx;
    // R10.1: the panels in the slot, each visible one in its order (the registry's). Until R10.1 this was a list of names
    // beside the registration, and registering a panel was not drawing it: a panel left out of the list existed, toggled
    // from the Window menu, persisted its visibility -- and never appeared (twice, until a screenshot showed the gap); a
    // panel that went (the model chat, folded into the Command Bar) stayed named in it.
    const auto drawPanels = [this, &ctx](EditorPanelSlot slot)
    {
        for (const std::unique_ptr<IEditorPanel>& panel : extensions_.Panels())
        {
            if (panel->Slot() == slot && panel->IsVisible())
            {
                DrawPanelGuarded(*panel, ctx); // R10.2 (В10): one that throws is closed, the editor goes on
            }
        }
    };
    drawPanels(EditorPanelSlot::Window);
    constexpr float kOpenDirtyConfirmContentWidth = 440.0f;
    if (confirmOpenLevelPopupRequested_)
    {
        ImGui::OpenPopup("Unsaved Changes###ContentBrowserOpenDirtyConfirm");
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImVec2 popupPos = ImGui::GetMousePos();
        popupPos.x += 12.0f;
        popupPos.y += 12.0f;
        if (viewport)
        {
            const float minX = viewport->WorkPos.x + 8.0f;
            const float minY = viewport->WorkPos.y + 8.0f;
            const float maxX = viewport->WorkPos.x + viewport->WorkSize.x -
                kOpenDirtyConfirmContentWidth - 40.0f;
            const float maxY = viewport->WorkPos.y + viewport->WorkSize.y - 170.0f;
            popupPos.x = std::clamp(popupPos.x, minX, std::max(minX, maxX));
            popupPos.y = std::clamp(popupPos.y, minY, std::max(minY, maxY));
        }
        ImGui::SetNextWindowPos(popupPos, ImGuiCond_Appearing);
        ImGui::SetNextWindowContentSize(ImVec2(kOpenDirtyConfirmContentWidth, 0.0f));
        confirmOpenLevelPopupRequested_ = false;
    }
    if (ImGui::BeginPopupModal("Unsaved Changes###ContentBrowserOpenDirtyConfirm",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextWrapped("The current level has unsaved changes.");
        ImGui::TextWrapped("Loading another level will discard those changes.");
        ImGui::Separator();
        ImGui::Text("Level: %s", confirmOpenLevelPath_.c_str());
        if (ImGui::Button("Load Anyway"))
        {
            const std::string path = confirmOpenLevelPath_;
            const bool preserveCamera = confirmOpenLevelPreserveCamera_;
            confirmOpenLevelPath_.clear();
            confirmOpenLevelPreserveCamera_ = false;
            RequestOpenLevelPath(levelManager, path, preserveCamera, true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            confirmOpenLevelPath_.clear();
            confirmOpenLevelPreserveCamera_ = false;
            levelStatus_ = "Open level canceled";
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    drawPanels(EditorPanelSlot::AfterWindows); // the viewport's gizmo: after the windows, so the mouse's capture is current
}

#endif // WITH_EDITOR
