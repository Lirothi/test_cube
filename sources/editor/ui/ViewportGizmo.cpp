#include "editor/ui/ViewportGizmo.h"
#include "ui/ImGuiRenderer.h" // R4.3: renderer.ImGui()
#include "core/JsonField.h" // R9.6: jsonfield::Value -- value()'s conversions, no throw outside the loader
#if WITH_EDITOR

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <cmath>

#include <DirectXMath.h>

#include "rendering/view/Camera.h"
#include "app/game/RaceCourseJson.h"
#include "app/game/RaceTrack.h"
#include "app/scene/Scene.h"
#include "core/math/Math.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "editor/EditorContext.h"
#include "editor/EditorExtensionRegistry.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "editor/commands/CompositeCommand.h"
#include "editor/commands/EditEnvironmentCommand.h"
#include "editor/commands/EditObjectPropertiesCommand.h"
#include "editor/commands/EditorCommandStack.h"
#include "editor/commands/SetMaterialCommand.h"
#include "editor/commands/SpawnMeshCommand.h"
#include "app/scene/SceneObjectFactory.h"
#include "rendering/core/UploadBatch.h"
#include "editor/commands/TransformObjectCommand.h"
#include "editor/ui/EditorDragDrop.h"
#include "ocean/OceanRenderable.h"
#include "rendering/core/Renderer.h"
#include "rendering/core/UploadBatch.h"
#include "editor/scene/EditorZone.h"
#include "editor/scene/EditorPlayerStart.h"
#include "editor/scene/EditorJob.h" // J3: a job's beacon, its course, the jobs it requires
#include "editor/scene/EditorRaceTracks.h"
#include "rendering/debug/DebugDraw.h"
#include "rendering/renderables/RenderableObject.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "ImGuizmo/ImGuizmo.h"
#include "materials/MaterialDataManager.h"

namespace
{
    // Store a mat4 as a column-of-16 floats for ImGuizmo (it accepts the engine's
    // row-major bytes; for the same transform they match GL column-major layout).
    void ToFloat16(const Math::mat4& m, float out[16])
    {
        DirectX::XMFLOAT4X4 f;
        DirectX::XMStoreFloat4x4(&f, m.xm());
        std::memcpy(out, &f.m[0][0], sizeof(float) * 16);
    }

    Math::mat4 FromFloat16(const float values[16])
    {
        DirectX::XMFLOAT4X4 matrix;
        std::memcpy(&matrix, values, sizeof(matrix));
        return Math::mat4(matrix);
    }

    // The inverse of TransformFromMatrix, for document objects that have a transform but no
    // renderable to ask for a model matrix -- zones, and freeCameraStart, which had no
    // gizmo at all for the same reason.
    Math::mat4 MatrixFromTransform(const EditorTransform& transform)
    {
        const float translation[3] = { transform.position.x, transform.position.y,
            transform.position.z };
        const float rotation[3] = { transform.rotationDeg.x, transform.rotationDeg.y,
            transform.rotationDeg.z };
        const float scale[3] = { transform.scale.x, transform.scale.y, transform.scale.z };
        float values[16];
        ImGuizmo::RecomposeMatrixFromComponents(translation, rotation, scale, values);
        return FromFloat16(values);
    }

    EditorTransform TransformFromMatrix(const Math::mat4& matrix)
    {
        float values[16];
        ToFloat16(matrix, values);
        float translation[3];
        float rotation[3];
        float scale[3];
        ImGuizmo::DecomposeMatrixToComponents(values, translation, rotation, scale);

        EditorTransform transform;
        transform.position = Math::float3(translation[0], translation[1], translation[2]);
        transform.rotationDeg = Math::float3(rotation[0], rotation[1], rotation[2]);
        transform.scale = Math::float3(scale[0], scale[1], scale[2]);
        return transform;
    }

    bool TransformMatches(const EditorTransform& lhs, const EditorTransform& rhs)
    {
        constexpr float epsilon = 1.0e-4f;
        const auto close = [epsilon](float a, float b)
        {
            return std::fabs(a - b) <= epsilon;
        };
        return close(lhs.position.x, rhs.position.x) &&
            close(lhs.position.y, rhs.position.y) &&
            close(lhs.position.z, rhs.position.z) &&
            close(lhs.rotationDeg.x, rhs.rotationDeg.x) &&
            close(lhs.rotationDeg.y, rhs.rotationDeg.y) &&
            close(lhs.rotationDeg.z, rhs.rotationDeg.z) &&
            close(lhs.scale.x, rhs.scale.x) &&
            close(lhs.scale.y, rhs.scale.y) &&
            close(lhs.scale.z, rhs.scale.z);
    }

    bool BuildViewportCursorRay(const Camera& camera,
        const ImVec2& mousePosition,
        const ImVec2& viewportOrigin,
        float width,
        float height,
        Math::float3& outOrigin,
        Math::float3& outDirection)
    {
        if (width <= 0.0f || height <= 0.0f)
        {
            return false;
        }

        const float localX = mousePosition.x - viewportOrigin.x;
        const float localY = mousePosition.y - viewportOrigin.y;
        const float ndcX = 2.0f * (localX / width) - 1.0f;
        const float ndcY = 1.0f - 2.0f * (localY / height);
        const Math::float3 viewPoint =
            camera.GetInvProjMatrixNoJitter().TransformPoint(Math::float3(ndcX, ndcY, 1.0f));
        const Math::float3 worldPoint = camera.GetInvViewMatrix().TransformPoint(viewPoint);

        outOrigin = camera.GetPosition();
        outDirection = (worldPoint - outOrigin).Normalized();
        return outDirection.Length() > Math::EPS;
    }

    ImGuizmo::OPERATION ToImGuizmo(ViewportGizmo::Op op)
    {
        switch (op)
        {
        case ViewportGizmo::Op::Select:
        case ViewportGizmo::Op::Translate: return ImGuizmo::TRANSLATE;
        case ViewportGizmo::Op::Rotate: return ImGuizmo::ROTATE;
        case ViewportGizmo::Op::Scale:  return ImGuizmo::SCALE;
        default:                        return ImGuizmo::TRANSLATE;
        }
    }

    Math::float3 ReadFloat3(const nlohmann::json& p, const char* key, const Math::float3& def)
    {
        const auto it = p.find(key);
        if (it != p.end() && it->is_array() && it->size() >= 3u)
        {
            return Math::float3(jsonfield::As((*it)[0], def.x), jsonfield::As((*it)[1], def.y), jsonfield::As((*it)[2], def.z));
        }
        return def;
    }

    // Build a row-major model matrix for a light: translation = pos, row2 (Z) =
    // the light direction (so ROTATE edits direction, extracted back from row2).
    void BuildLightMatrix(const Math::float3& pos, const Math::float3& dir, float out[16])
    {
        using namespace DirectX;
        XMVECTOR fwd = XMVector3Normalize(XMVectorSet(dir.x, dir.y, dir.z, 0.0f));
        if (XMVector3Equal(fwd, XMVectorZero())) { fwd = XMVectorSet(0.0f, -1.0f, 0.0f, 0.0f); }
        const XMVECTOR up0 = (std::fabs(XMVectorGetY(fwd)) > 0.99f)
            ? XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f)
            : XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
        const XMVECTOR right = XMVector3Normalize(XMVector3Cross(up0, fwd));
        const XMVECTOR up = XMVector3Cross(fwd, right);
        XMFLOAT3 r, u, f;
        XMStoreFloat3(&r, right);
        XMStoreFloat3(&u, up);
        XMStoreFloat3(&f, fwd);
        out[0] = r.x;  out[1] = r.y;  out[2] = r.z;  out[3] = 0.0f;
        out[4] = u.x;  out[5] = u.y;  out[6] = u.z;  out[7] = 0.0f;
        out[8] = f.x;  out[9] = f.y;  out[10] = f.z; out[11] = 0.0f;
        out[12] = pos.x; out[13] = pos.y; out[14] = pos.z; out[15] = 1.0f;
    }

    const IEditorObjectFactory* FindDefaultMeshFactory(const EditorExtensionRegistry& extensions,
        const EditorAssetRecord* record)
    {
        for (const std::unique_ptr<IEditorObjectFactory>& factory : extensions.ObjectFactories())
        {
            if (factory && factory->CanBuildFromAsset(record))
            {
                return factory.get();
            }
        }
        return nullptr;
    }

    // ---- drag-to-spawn preview -------------------------------------------------------------
    //
    // The real mesh, spawned into the SCENE (not the document) while the drag is over the
    // viewport, so what you see under the cursor is what lands. Scene-only means the outliner and
    // the save path never see it, and the command stack stays clean: the actual spawn on drop is
    // still the ordinary SpawnMeshCommand, so undo behaves exactly as before.
    //
    // The id sits far above anything the document allocates. It has to be excluded from the
    // placement raycast as well -- otherwise the preview is the surface under the cursor and it
    // climbs its own back, which is what Scene::RaycastEditorObject's `ignoredObjectId` is for.
    constexpr Scene::SceneObjectId kSpawnPreviewId = 0xFFFF'FFFF'0000'0001ull;

    struct SpawnPreviewState
    {
        bool alive = false;
        std::string assetKey; // rebuild only when the dragged asset actually changes
        float lift = 0.0f;    // an asset's rest pose raises the pivot off the surface under the cursor
    };
    SpawnPreviewState g_spawnPreview;

    // Leave the preview exactly where it was. NOT hidden, and certainly not destroyed.
    //
    // The cursor crosses off a surface constantly during a drag -- sky, water, the gaps between palm
    // fronds -- so whatever happens here happens many times a second. Destroying was the first cut
    // (a mesh create plus an UploadBatch::SubmitAndWait, a full GPU round trip, each way). Hiding
    // looked free but was not: it changed the size of the CASTER SET, and `UpdateForFrame` answered with a
    // full Rebuild. With the ray alternating hit/miss the rebuild ran EVERY FRAME -- traced as ten consecutive
    // frames at ~250 ms, all of it Pass_VsmPageRender, while dragging the same mesh already spawned was smooth.
    // Since 2026-12-22 a hidden object keeps its place there and nothing is rebuilt, but every flip still
    // redraws the whole VSM page pool.
    //
    // So: change nothing. The ghost stays at its last valid position and the tooltip says to point at
    // a surface. Doing nothing is the only option here that does not touch the caster set.
    void HideSpawnPreview(EditorContext& ctx)
    {
        (void)ctx;
    }

    // The real teardown: only when the drag is over, or the dragged asset changed under us.
    void DestroySpawnPreview(EditorContext& ctx)
    {
        if (!g_spawnPreview.alive)
        {
            return;
        }
        ctx.scene.RemoveEditorObject(kSpawnPreviewId);
        g_spawnPreview = SpawnPreviewState{};
        // Same reason as on the add below: the caster set changed, so the mega VB/IB has to be
        // rebuilt or VSM stays on its per-page fallback.
        ctx.scene.RefreshGpuSceneForEditor(ctx.renderer);
    }

    // Places the preview at `position`, building it first if this is a new asset. Returns false
    // when the mesh could not be created -- the caller then just shows the tooltip, as before.
    bool UpdateSpawnPreview(EditorContext& ctx,
                            const IEditorObjectFactory& factory,
                            const EditorAssetRecord& record,
                            const AssetRegistry& registry,
                            const Math::float3& position)
    {
        if (g_spawnPreview.alive && g_spawnPreview.assetKey == record.id.key)
        {
            RenderableObjectBase* runtime = ctx.scene.FindEditorObject(kSpawnPreviewId);
            if (RenderableObject* ro = runtime ? runtime->As<RenderableObject>() : nullptr)
            {
                // The cheap path: every frame of the drag lands here. Position only -- visibility is
                // never touched during a drag, see HideSpawnPreview.
                ro->SetPosition(Math::float3(position.x, position.y + g_spawnPreview.lift, position.z));
                return true;
            }
            DestroySpawnPreview(ctx); // it went away underneath us; fall through and rebuild
        }

        DestroySpawnPreview(ctx); // a DIFFERENT asset: the old mesh really has to go
        const nlohmann::json objectJson =
            factory.BuildDefaultJson(&record, ctx, registry, &position);
        const nlohmann::json& built = objectJson["position"];
        const float lift = built.is_array() && built.size() == 3 ? built[1].get<float>() - position.y : 0.0f;
        std::unique_ptr<RenderableObjectBase> runtime =
            SceneObjectFactory::CreateStaticMeshFromJson(objectJson);
        if (!runtime)
        {
            return false;
        }
        // Only something to look at: under Simulate a body would push what it floats through and stand in the walk's way.
        if (RenderableObject* ghost = runtime->As<RenderableObject>()) { physics::SetMotion(*ghost, physics::Motion::None); }
        // The preview casts a shadow like any other object again. It was taken OUT of the caster set
        // as a workaround while one moving caster still forced the whole VSM page pool to re-render;
        // Step 4 of docs/vsm_page_caching_plan.md removed that, so a mover now dirties only its own
        // pages and the ghost can be honest about where it will land.
        UploadBatch uploads;
        if (!uploads.Begin(&ctx.renderer))
        {
            return false;
        }
        const bool added = ctx.scene.AddInitializedEditorObject(
            ctx.renderer, uploads, kSpawnPreviewId, std::move(runtime), true);
        uploads.SubmitAndWait(&ctx.renderer);
        if (!added)
        {
            return false;
        }
        // THE PREVIEW IS CREATED OUTSIDE THE COMMAND STACK, so it misses the choke point every
        // editor COMMAND passes through (EditorCommandStack, which calls this after each command).
        // Without it `GpuScene::Rebuild` drops `megaReady_` and nothing ever puts it back, so
        // VirtualShadowMap::RecordPageRender fell back to per-group binding -- 1024 pool pages x
        // mesh groups x (bind VB/IB + ExecuteIndirect) -- for the whole drag (that fallback is gone:
        // a level without the mega buffer runs SDSM, review of wave 4, item 4).
        //
        // That is the difference the user spotted between dragging the GHOST and dragging an
        // already-spawned object: the spawn went through a command, the ghost did not. Traced at
        // ~240 ms per frame against 0.82 ms for a genuinely busy VSM frame, with the engine's own
        // "[VSM] single-draw page render OFF: mega buffer unavailable" line explaining it to a log
        // nobody was reading.
        ctx.scene.RefreshGpuSceneForEditor(ctx.renderer);
        g_spawnPreview.alive = true;
        g_spawnPreview.lift = lift;
        g_spawnPreview.assetKey = record.id.key;
        return true;
    }

    void DrawViewportDropTarget(EditorContext& ctx,
        EditorCommandStack& commandStack,
        const AssetRegistry& registry,
        const EditorExtensionRegistry& extensions,
        float width,
        float height)
    {
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow |
                ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
        {
            return;
        }

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        if (!viewport)
        {
            return;
        }

        // The drag can end anywhere -- Esc, a drop over a panel, a release outside the window --
        // and none of those reach the delivery branch below. Tying teardown to "is a drag in
        // flight at all" is what stops a cancelled drag leaving a ghost mesh in the level.
        if (!ImGui::IsDragDropActive())
        {
            DestroySpawnPreview(ctx);
        }

        const ImRect targetRect(
            viewport->Pos,
            ImVec2(viewport->Pos.x + width, viewport->Pos.y + height));
        if (!ImGui::BeginDragDropTargetViewport(viewport, &targetRect))
        {
            HideSpawnPreview(ctx); // still dragging, may come straight back -- do not rebuild
            return;
        }

        constexpr ImGuiDragDropFlags flags =
            ImGuiDragDropFlags_AcceptBeforeDelivery |
            ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
        if (const ImGuiPayload* payload =
                ImGui::AcceptDragDropPayload(EditorDragDrop::kAssetPayloadType, flags))
        {
            EditorAssetId assetId;
            const EditorAssetRecord* record = nullptr;
            if (EditorDragDrop::DecodeAssetPayload(payload, assetId))
            {
                record = registry.FindById(assetId);
            }

            const IEditorObjectFactory* factory = nullptr;
            EditorObject* selectedObject = nullptr;
            const char* reason = nullptr;
            if (!record)
            {
                reason = "Dragged asset is no longer in the registry.";
            }
            else if (record->id.type == EditorAssetType::Mesh)
            {
                factory = FindDefaultMeshFactory(extensions, record);
                if (!factory)
                {
                    reason = "No object factory can spawn this mesh.";
                }
            }
            else if (record->id.type == EditorAssetType::MaterialPreset)
            {
                selectedObject = ctx.document.Find(ctx.selection.Primary());
                if (!selectedObject)
                {
                    reason = "Select a static mesh before dropping a material.";
                }
                else if (selectedObject->type != "staticMesh")
                {
                    reason = "Selected object does not support material assignment.";
                }
            }
            else
            {
                reason = "Only mesh and material assets can be dropped in the viewport.";
            }

            if (reason)
            {
                ImGui::SetTooltip("%s", reason);
            }
            else
            {
                ImGui::GetForegroundDrawList()->AddRect(targetRect.Min,
                    targetRect.Max,
                    ImGui::GetColorU32(ImGuiCol_DragDropTarget),
                    0.0f,
                    0,
                    2.0f);
                if (record->id.type == EditorAssetType::Mesh)
                {
                    // The placement point, recomputed every frame of the drag. It was already
                    // computed here on delivery; hoisting it out of that branch is what lets the
                    // preview stand exactly where the spawn will land, by construction rather
                    // than by two copies of the same arithmetic agreeing.
                    Math::float3 positionHint;
                    const Math::float3* positionHintPtr = nullptr;
                    Math::float3 rayOrigin;
                    Math::float3 rayDirection;
                    if (BuildViewportCursorRay(ctx.scene.CameraRef(),
                            ImGui::GetIO().MousePos,
                            viewport->Pos,
                            width,
                            height,
                            rayOrigin,
                            rayDirection))
                    {
                        float hitDistance = 0.0f;
                        // Ignore the preview itself: it is a scene object like any other, so
                        // without this it becomes the surface under the cursor and climbs itself.
                        if (ctx.scene.RaycastEditorObject(rayOrigin, rayDirection, &hitDistance,
                                kSpawnPreviewId) != 0 &&
                            std::isfinite(hitDistance))
                        {
                            positionHint = rayOrigin + rayDirection * hitDistance;
                            positionHintPtr = &positionHint;
                        }
                    }

                    if (payload->IsDelivery())
                    {
                        // Remove the preview BEFORE the real spawn, so the two never coexist.
                        DestroySpawnPreview(ctx);
                        nlohmann::json objectJson =
                            factory->BuildDefaultJson(record, ctx, registry, positionHintPtr);
                        commandStack.Execute(ctx,
                            std::make_unique<SpawnMeshCommand>(std::move(objectJson)));
                    }
                    else if (positionHintPtr)
                    {
                        ImGui::SetTooltip("Spawn %s", record->displayName.c_str());
                        UpdateSpawnPreview(ctx, *factory, *record, registry, positionHint);
                    }
                    else
                    {
                        // Nothing under the cursor to place on. HIDE, do not destroy: this fires
                        // every time the cursor crosses onto sky or water, and destroying here is
                        // what made the return trip cost a mesh rebuild plus a GPU round trip.
                        HideSpawnPreview(ctx);
                        ImGui::SetTooltip("Spawn %s  (point at a surface)",
                            record->displayName.c_str());
                    }
                }
                else
                {
                    ImGui::SetTooltip("Assign %s to %s",
                        record->displayName.c_str(),
                        selectedObject->name.c_str());
                    if (payload->IsDelivery())
                    {
                        commandStack.Execute(ctx,
                            std::make_unique<SetMaterialCommand>(
                                selectedObject->id,
                                record->id.key));
                    }
                }
            }
        }

        if (ImGui::AcceptDragDropPayload(EditorDragDrop::kFolderPayloadType, flags))
        {
            ImGui::SetTooltip("Folder drops do not move files or spawn objects.");
        }

        ImGui::EndDragDropTarget();
    }
}

const char* ViewportGizmo::ModeLabel(Op op)
{
    switch (op)
    {
    case Op::Select:    return "Select";
    case Op::Translate: return "Translate";
    case Op::Rotate:    return "Rotate";
    case Op::Scale:     return "Scale";
    default:            return "Unknown";
    }
}

const char* ViewportGizmo::ModeLabel() const
{
    return ModeLabel(op_);
}

ViewportGizmo::PersistentState ViewportGizmo::GetPersistentState() const
{
    return PersistentState{
        snapEnabled_,
        translationIncrement_,
        rotationIncrement_,
        scaleIncrement_,
        transformSpace_
    };
}

void ViewportGizmo::SetPersistentState(const PersistentState& state)
{
    snapEnabled_ = state.snapEnabled;
    translationIncrement_ = std::isfinite(state.translationIncrement) ?
        std::clamp(state.translationIncrement, 0.001f, 10000.0f) : 0.5f;
    rotationIncrement_ = std::isfinite(state.rotationIncrement) ?
        std::clamp(state.rotationIncrement, 0.1f, 180.0f) : 15.0f;
    scaleIncrement_ = std::isfinite(state.scaleIncrement) ?
        std::clamp(state.scaleIncrement, 0.001f, 10.0f) : 0.1f;
    transformSpace_ = state.transformSpace == TransformSpace::Local ?
        TransformSpace::Local :
        TransformSpace::World;
}

void ViewportGizmo::CycleTransformMode()
{
    switch (op_)
    {
    case Op::Translate: op_ = Op::Rotate; break;
    case Op::Rotate:    op_ = Op::Scale; break;
    case Op::Scale:     op_ = Op::Translate; break;
    case Op::Select:
    default:            op_ = Op::Translate; break;
    }
}

void ViewportGizmo::DrawModeButtons(const char* hotkeyHintText)
{
    int mode = static_cast<int>(op_);
    ImGui::Text("Transform mode: %s", ModeLabel());
    if (hotkeyHintText && hotkeyHintText[0] != '\0')
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", hotkeyHintText);
        ImGui::PopStyleColor();
    }
    ImGui::TextUnformatted("Gizmo:");
    ImGui::SameLine();
    ImGui::RadioButton("Select", &mode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Translate", &mode, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Rotate", &mode, 2);
    ImGui::SameLine();
    ImGui::RadioButton("Scale", &mode, 3);
    if (mode >= static_cast<int>(Op::Select) && mode <= static_cast<int>(Op::Scale))
    {
        op_ = static_cast<Op>(mode);
    }

    ImGui::TextUnformatted("Space:");
    ImGui::SameLine();
    const char* spaceLabel = transformSpace_ == TransformSpace::Local ? "LOCAL" : "WORLD";
    if (ImGui::Button(spaceLabel, ImVec2(62.0f, 0.0f)))
    {
        transformSpace_ = transformSpace_ == TransformSpace::Local ?
            TransformSpace::World :
            TransformSpace::Local;
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Object gizmo transform space. Environment lights always use WORLD.");
    }
    ImGui::SameLine();
    ImGui::Checkbox("Snap", &snapEnabled_);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Hold Ctrl during a gizmo drag to temporarily invert snapping.");
    }

    ImGui::SetNextItemWidth(54.0f);
    ImGui::DragFloat("Move##translationSnap", &translationIncrement_, 0.05f,
        0.001f, 10000.0f, "%.3f");
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Translation snap increment in scene units.");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(54.0f);
    ImGui::DragFloat("Rotate##rotationSnap", &rotationIncrement_, 0.5f,
        0.1f, 180.0f, "%.1f deg");
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Rotation snap increment in degrees.");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(54.0f);
    ImGui::DragFloat("Scale##scaleSnap", &scaleIncrement_, 0.01f,
        0.001f, 10.0f, "%.3f");
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Scale snap increment.");
    }
    translationIncrement_ = std::isfinite(translationIncrement_) ?
        std::clamp(translationIncrement_, 0.001f, 10000.0f) : 0.5f;
    rotationIncrement_ = std::isfinite(rotationIncrement_) ?
        std::clamp(rotationIncrement_, 0.1f, 180.0f) : 15.0f;
    scaleIncrement_ = std::isfinite(scaleIncrement_) ?
        std::clamp(scaleIncrement_, 0.001f, 10.0f) : 0.1f;
}

// R25.g: Update's local `struct IconHit`: an icon's box on the screen, which a click inside selects its entity.
struct ViewportGizmo::IconHit { ImVec2 mn; ImVec2 mx; EditorObjectId id; };

// R25.g: Update's icons, verbatim: the atlas (made on first use), each world-positioned entity's icon drawn and its
// box kept in iconHits for the click.
void ViewportGizmo::DrawWorldIcons(EditorContext& ctx, std::vector<IconHit>& iconHits, float width, float height,
    const Math::mat4& iconViewProjection)
{
    ImDrawList* iconDrawList = ImGui::GetBackgroundDrawList();
    constexpr float kIconHalf = 15.0f;
    const auto beginWorldIcon = [&](const Math::float3& pos, EditorObjectId id,
                                    ImVec2& mn, ImVec2& mx)
    {
        const DirectX::XMVECTOR clip = DirectX::XMVector4Transform(
            DirectX::XMVectorSet(pos.x, pos.y, pos.z, 1.0f), iconViewProjection.xm());
        const float w = DirectX::XMVectorGetW(clip);
        if (w <= 1e-3f) { return false; }
        const float ndcX = DirectX::XMVectorGetX(clip) / w;
        const float ndcY = DirectX::XMVectorGetY(clip) / w;
        if (ndcX < -1.5f || ndcX > 1.5f || ndcY < -1.5f || ndcY > 1.5f) { return false; }
        const float sx = (ndcX * 0.5f + 0.5f) * width;
        const float sy = (1.0f - (ndcY * 0.5f + 0.5f)) * height;
        mn = ImVec2(sx - kIconHalf, sy - kIconHalf);
        mx = ImVec2(sx + kIconHalf, sy + kIconHalf);
        if (ctx.selection.Contains(id))
        {
            iconDrawList->AddRect(ImVec2(mn.x - 2.0f, mn.y - 2.0f),
                ImVec2(mx.x + 2.0f, mx.y + 2.0f), IM_COL32(255, 200, 40, 255), 3.0f, 0, 2.0f);
        }
        iconHits.push_back({ mn, mx, id });
        return true;
    };

    // --- Editor icon billboards for world-positioned editor entities ---
    // Screen-space, always-on-top ImGui overlay images from the icon atlas;
    // clickable to select the entity. Directional/camera have no world position,
    // so they get no billboard here.
    if (!iconAtlasTried_)
    {
        iconAtlasTried_ = true;
        ctx.renderer.WaitForPreviousFrame();
        UploadBatch up;
        if (up.Begin(&ctx.renderer))
        {
            Texture2D::CreateDesc desc;
            desc.path = L"textures/editor/editor_icons.png";
            desc.usage = Texture2D::Usage::LinearData;
            iconAtlas_.emplace();
            iconAtlas_->SetMemTag(MemTag::Editor);
            iconAtlasReady_ = iconAtlas_->CreateFromFile(&ctx.renderer, up.CommandList(), desc, up.KeepAlive());
            up.SubmitAndWait(&ctx.renderer);
        }
    }

    if (iconAtlasReady_ && iconAtlas_)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = iconAtlas_->GetSrvFormat();
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = 1;
        ctx.renderer.ImGui().MarkTextureShaderReadable(iconAtlas_->GetResource());
        const ImTextureID iconTex = ctx.renderer.ImGui().CreateTextureId(iconAtlas_->GetResource(), srvDesc);
        if (iconTex != ImTextureID_Invalid)
        {
            ImDrawList* dl = ImGui::GetBackgroundDrawList();

            auto drawWorldIcon = [&](const Math::float3& pos,
                EditorObjectId id,
                int column,
                int row,
                ImU32 tint)
            {
                ImVec2 mn, mx;
                if (!beginWorldIcon(pos, id, mn, mx)) { return; }
                // 2 columns x 4 rows, 256 px per cell. Keep in sync with build_editor_icons.py.
                const ImVec2 uv0(float(column) / 2.0f, float(row) / 4.0f);
                const ImVec2 uv1(float(column + 1) / 2.0f, float(row + 1) / 4.0f);
                dl->AddImage(iconTex, mn, mx, uv0, uv1, tint);
            };

            for (EditorObject& env : ctx.document.Environment())
            {
                // Atlas rows: [dirlight | point], [spot | camera], [zone | empty].
                int column, row;
                if (env.type == "pointLight")     { column = 1; row = 0; }
                else if (env.type == "spotLight") { column = 0; row = 1; }
                else                              { continue; }

                const auto posIt = env.properties.find("position");
                if (posIt == env.properties.end() || !posIt->is_array() || posIt->size() < 3u) { continue; }
                const float px = jsonfield::As((*posIt)[0], 0.0f);
                const float py = jsonfield::As((*posIt)[1], 0.0f);
                const float pz = jsonfield::As((*posIt)[2], 0.0f);

                // Tint by the light color (icons are white; RGB carries the tint).
                ImU32 tint = IM_COL32(255, 255, 255, 255);
                const auto colIt = env.properties.find("color");
                if (colIt != env.properties.end() && colIt->is_array() && colIt->size() >= 3u)
                {
                    auto ch = [&](int i)
                    {
                        float v = jsonfield::As((*colIt)[i], 1.0f);
                        v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                        return static_cast<int>(v * 255.0f + 0.5f);
                    };
                    tint = IM_COL32(ch(0), ch(1), ch(2), 255);
                }

                drawWorldIcon(Math::float3(px, py, pz), env.id, column, row, tint);
            }

            for (EditorObject& obj : ctx.document.Objects())
            {
                if (obj.type == editorzone::kTypeName)
                {
                    const auto& pos = obj.transform.position;
                    const ImU32 tint = !obj.enabled ? IM_COL32(150, 150, 150, 170)
                        : ctx.selection.Contains(obj.id) ? IM_COL32(255, 200, 40, 255)
                                                       : IM_COL32(64, 217, 255, 255);
                    // The icon sits at the top of the zone's existing centre mast.
                    drawWorldIcon(Math::float3(pos.x, pos.y + 6.0f, pos.z), obj.id, 0, 2, tint);
                    continue;
                }
                if (obj.type == game::kPlayerStartType)
                {
                    const auto& feet = obj.transform.position;
                    const ImU32 tint = !obj.enabled ? IM_COL32(150, 150, 150, 170)
                        : ctx.selection.Contains(obj.id) ? IM_COL32(255, 200, 40, 255)
                                                       : IM_COL32(90, 255, 115, 255);
                    drawWorldIcon(Math::float3(feet.x, feet.y + 1.0f, feet.z), obj.id, 1, 2, tint); // inside the capsule the debug draw puts round it
                    continue;
                }
                if (obj.type == game::kJobType)
                {
                    const auto& foot = obj.transform.position;
                    const ImU32 tint = !obj.enabled ? IM_COL32(150, 150, 150, 170)
                        : ctx.selection.Contains(obj.id) ? IM_COL32(255, 200, 40, 255)
                                                       : IM_COL32(255, 140, 64, 255);
                    drawWorldIcon(Math::float3(foot.x, foot.y + editorjob::kMastHeight + 1.0f, foot.z), obj.id, 0, 3, tint); // on its mast's top
                    continue;
                }
                if (obj.type != "freeCameraStart")
                {
                    continue;
                }

                const ImU32 tint = obj.enabled
                    ? IM_COL32(255, 255, 255, 255)
                    : IM_COL32(180, 180, 180, 160);
                drawWorldIcon(
                    obj.transform.position,
                    obj.id,
                    1,
                    1,
                    tint);
            }
        }
    }
}

// R25.g: Update's debug draw of the selection, verbatim: the selected light's shape, the Time of Day's sun and moon,
// the selected floating objects' pontoons.
void ViewportGizmo::DrawSelectedShapes(EditorContext& ctx) const
{
    // Wireframe shape for the SELECTED light (point = sphere at radius, spot =
    // cone at range/outer-angle), via the debug-draw system. Independent of the
    // icon atlas and of on-screen culling; the debug-draw pass clips it in 3D.
    // WHERE THE SUN IS AIMED, drawn against the sky so the authored direction can be matched to the
    // sun the HDRI actually contains. The two are independent -- one is a vector in the level, the
    // other is painted into the texture -- and when they disagree the shadows come from a sun that
    // is not the one on screen. Measured in wind_test: the light pointed at uv (0.638, 0.633) while
    // the sun sat at (0.341, 0.501), and nothing in the editor said so.
    // T3: the Time of Day's bodies, where the clock puts them (TimeOfDay::SunToward / MoonToward).
    const auto DrawSkyBodyMarker = [](EditorContext& c, const Math::float3& toward,
                                      const Math::float4& col, DebugDrawSystem& dd)
    {
        const Math::float3 toSun = toward.Normalized();

        // A body in the sky has no position, so the marker rides with the camera: that keeps it at a
        // fixed place on screen for a given direction, which is what makes it comparable to the sky
        // behind it. Well inside the 10000 far plane.
        const Math::float3 eye = c.scene.CameraRef().GetPosition();
        const float kDistance = 3000.0f;
        // THE SUN'S REAL ANGULAR DIAMETER, 0.53 degrees (the moon's is the same to a few percent).
        // Sizing the ring to it turns "close enough?" into a yes/no: the ring covers the disc or not.
        const float kSunHalfAngle = 0.00462f;
        const Math::float3 centre = eye + toSun * kDistance;
        dd.AddSphere(centre, kDistance * kSunHalfAngle, col, /*wireframe=*/true);
        // A wider guide ring, so there is something to steer by while the small one is still off
        // screen or lost in the glare.
        dd.AddSphere(centre, kDistance * kSunHalfAngle * 10.0f,
                     Math::float4(col.x, col.y, col.z, 0.35f), /*wireframe=*/true);
    };

    if (DebugDrawSystem* dd = ctx.renderer.GetDebugDrawSystem())
    {
        for (EditorObject& env : ctx.document.Environment())
        {
            if (ctx.selection.Primary().value != env.id.value) { continue; }

            Math::float4 col(1.0f, 0.85f, 0.25f, 1.0f);
            const auto colIt = env.properties.find("color");
            if (colIt != env.properties.end() && colIt->is_array() && colIt->size() >= 3u)
            {
                col = Math::float4(jsonfield::As((*colIt)[0], col.x), jsonfield::As((*colIt)[1], col.y), jsonfield::As((*colIt)[2], col.z), 1.0f);
            }

            // BEFORE the position lookup, because the Time of Day HAS no position, and the guard
            // below breaks out of the loop when `position` is missing. Putting the branch after it
            // made it unreachable for the only object it was written for.
            if (env.type == "timeOfDay")
            {
                const TimeOfDay& tod = ctx.scene.GetTimeOfDay();
                if (tod.Present())
                {
                    DrawSkyBodyMarker(ctx, tod.SunToward(), Math::float4(1.0f, 0.85f, 0.25f, 1.0f), *dd);
                    if (tod.Settings().moonEnabled)
                    {
                        DrawSkyBodyMarker(ctx, tod.MoonToward(), Math::float4(0.7f, 0.8f, 1.0f, 1.0f), *dd);
                    }
                }
                break;
            }

            const auto posIt = env.properties.find("position");
            if (posIt == env.properties.end() || !posIt->is_array() || posIt->size() < 3u) { break; }
            const Math::float3 pos(jsonfield::As((*posIt)[0], 0.0f), jsonfield::As((*posIt)[1], 0.0f), jsonfield::As((*posIt)[2], 0.0f));

            if (env.type == "pointLight")
            {
                const float radius = jsonfield::Value(env.properties, "radius", 1.0f);
                dd->AddSphere(pos, radius, col, /*wireframe=*/true);
            }
            else if (env.type == "spotLight")
            {
                Math::float3 dir(0.0f, -1.0f, 0.0f);
                const auto dirIt = env.properties.find("direction");
                if (dirIt != env.properties.end() && dirIt->is_array() && dirIt->size() >= 3u)
                {
                    dir = Math::float3(jsonfield::As((*dirIt)[0], dir.x), jsonfield::As((*dirIt)[1], dir.y), jsonfield::As((*dirIt)[2], dir.z));
                }
                dir = dir.Normalized();
                const float range = jsonfield::Value(env.properties, "range", 10.0f);
                const float outerDeg = jsonfield::Value(env.properties, "outerAngleDeg", 25.0f);
                const float coneR = range * std::tan(outerDeg * 0.01745329252f); // deg->rad
                dd->AddCone(pos, dir, range, coneR, col, /*wireframe=*/true);
            }
            break;
        }

        // Pontoons of the selected objects that float: where the ocean pushes, as it pushes this
        // frame (the spheres ride the wave with the hull).
        std::vector<Math::float4> pontoons;
        for (const EditorObjectId id : ctx.selection.Ordered())
        {
            RenderableObjectBase* base = ctx.scene.FindEditorObject(id.value);
            RenderableObject* object = base ? base->As<RenderableObject>() : nullptr;
            if (!object || !ctx.scene.Buoyancy().GetWorldPontoons(object, pontoons)) { continue; }
            for (const Math::float4& p : pontoons)
            {
                dd->AddSphere(p.xyz(), p.w, Math::float4(0.25f, 0.85f, 1.0f, 0.6f), /*wireframe=*/true);
            }
        }
    }
}

// R25.g: Update's zones, player start and race course, verbatim (the course's labels projected as the icons are).
void ViewportGizmo::DrawZonesAndRaceCourses(EditorContext& ctx, const Math::mat4& iconViewProjection, float width,
    float height) const
{
    // ZONES. Drawn always, not only when selected: a zone is invisible otherwise -- it has
    // no mesh and no billboard -- and a region you cannot see is a region you cannot aim a
    // command at. Through the debug-draw system rather than an ImGui overlay so the outline
    // is clipped in 3D and sits behind the terrain it is drawn on, like the light proxies.
    if (DebugDrawSystem* dd = ctx.renderer.GetDebugDrawSystem())
    {
        for (const EditorObject& object : ctx.document.Objects())
        {
            // The type first: a Zone holds a string and two vectors, and in Debug (_ITERATOR_DEBUG_LEVEL 2) every one of
            // them allocates its iterator proxy even empty -- built for each of wind_test's 1564 objects every frame, this
            // loop was 3.76 of ViewportGizmo::Update's 4.25 ms on a level without a single zone (2026-11-03).
            if (object.type == game::kPlayerStartType)
            {
                editorplayerstart::Draw(*dd, object, ctx.selection.Contains(object.id));
                continue;
            }
            if (object.type == game::kJobType)
            {
                const bool selected = ctx.selection.Contains(object.id);
                editorjob::Draw(*dd, object, selected);
                // A selected job's chain: a line down to each job it requires, from mast top to mast top.
                if (!selected) { continue; }
                const auto required = object.properties.find("requires");
                if (required == object.properties.end()) { continue; }
                std::vector<std::string> names;
                if (required->is_string()) { names.push_back(required->get<std::string>()); }
                else if (required->is_array())
                {
                    for (const nlohmann::json& one : *required)
                    {
                        if (one.is_string()) { names.push_back(one.get<std::string>()); }
                    }
                }
                const Math::float3 up(0.0f, editorjob::kMastHeight, 0.0f);
                for (const std::string& name : names)
                {
                    if (const EditorObject* before = editorjob::FindByName(ctx.document, name))
                    {
                        dd->AddLine(object.transform.position + up, before->transform.position + up, Math::float4(1.0f, 0.55f, 0.25f, 0.6f));
                    }
                }
                continue;
            }
            if (object.type != editorzone::kTypeName)
            {
                continue;
            }
            editorzone::Zone zone;
            if (!editorzone::FromObject(object, zone))
            {
                continue;
            }
            const bool selected = ctx.selection.Contains(object.id);
            const Math::float4 colour = !object.enabled
                ? Math::float4(0.45f, 0.45f, 0.45f, 0.5f)
                : selected ? Math::float4(1.0f, 0.78f, 0.2f, 1.0f)
                           : Math::float4(0.25f, 0.85f, 1.0f, 0.65f);

            for (const std::vector<Math::float3>& outline : editorzone::OutlineLoops(zone))
            {
                for (std::size_t index = 0; index < outline.size(); ++index)
                {
                    const Math::float3& a = outline[index];
                    const Math::float3& b = outline[(index + 1) % outline.size()];
                    dd->AddLine(a, b, colour);
                }
            }
            // A short mast at the centre, because a flat ring on flat ground is easy to
            // lose and this is what you grab with the translate gizmo.
            dd->AddLine(zone.centre, Math::float3(zone.centre.x, zone.centre.y + 6.0f,
                zone.centre.z), colour);

            // A selected spline shows its points, and the active one wears a taller mast.
            // Without a handle per point the shape can only be moved as a whole, which for
            // a coastline is the one thing that is no use.
            if (selected && zone.shape == editorzone::Shape::Spline)
            {
                // Spheres, at a radius the zone carries. A sphere is what a grabbable point
                // looks like, and -- less obviously -- it is also what makes PICKING honest:
                // the click test is a ray against these same spheres, so what is hit is
                // exactly what is drawn, at the size it is drawn.
                const float radius = editorzone::PointRadius(object);
                for (std::size_t index = 0; index < zone.points.size(); ++index)
                {
                    const bool active = static_cast<int>(index) == ctx.selection.ActivePoint();
                    const Math::float4 handleColour = active
                        ? Math::float4(1.0f, 0.4f, 0.1f, 1.0f) : colour;
                    const Math::float3& p = zone.points[index];
                    dd->AddSphere(p, active ? radius * 1.35f : radius, handleColour,
                        /*wireframe=*/true);
                }
            }
        }

        // THE RACE COURSE (app/game/RaceCourse.h), while one of its marks or a bot's boat is selected: every gate's two
        // marks joined (port end red, starboard end green), and the gates' middles in the order they are run, a mast
        // on the start. A mark's number alone shows neither which buoy it pairs with nor where the course goes next.
        // Only then: the keys are looked up in every object's properties.
        // A level may hold several courses: a mark shows its own, a bot's boat all of them.
        bool raceSelected = false;
        bool everyCourse = false;
        std::vector<std::string> shownTracks;
        std::vector<std::pair<Math::float3, std::string>> jobStarts; // J3: a selected race job's beacon and its course
        for (const EditorObjectId id : ctx.selection.Ordered())
        {
            const EditorObject* selected = ctx.document.Find(id);
            if (!selected) { continue; }
            if (selected->properties.contains(game::kRaceGateKey))
            {
                raceSelected = true;
                const auto it = selected->properties.find(game::kRaceTrackKey);
                const std::string name = it != selected->properties.end() && it->is_string() ? it->get<std::string>() : std::string();
                if (std::find(shownTracks.begin(), shownTracks.end(), name) == shownTracks.end()) { shownTracks.push_back(name); }
            }
            if (selected->properties.contains(game::kRaceBotKey)) { raceSelected = everyCourse = true; }
            if (editorjob::IsJob(*selected))
            {
                const game::Job job = editorjob::Read(*selected);
                if (job.kind == game::JobKind::Race || job.kind == game::JobKind::TimeTrial)
                {
                    raceSelected = true;
                    if (std::find(shownTracks.begin(), shownTracks.end(), job.track) == shownTracks.end()) { shownTracks.push_back(job.track); }
                    jobStarts.emplace_back(selected->transform.position, job.track);
                }
            }
        }
        if (raceSelected)
        {
            game::RaceCourse course;
            for (const EditorObject& object : ctx.document.Objects())
            {
                if (object.enabled) { game::ReadRaceKeys(object.properties, object.transform.position, course); }
            }
            if (everyCourse) { shownTracks = course.TrackNames(); }
            for (const std::string& shownTrack : shownTracks)
            {
                game::RaceTrack track;
                std::string report;
                if (track.Build(course, shownTrack, report))
                {
                    const OceanRenderable* ocean = ctx.scene.FindOceanRenderable();
                    const float y = (ocean ? ocean->GetWaterLevel() : 0.0f) + 1.5f;
                    const std::vector<game::RaceGate>& gates = track.Gates();
                    // Each gate's number over its middle, and the selected gate drawn bold with the way through it: which
                    // buoy pairs with which and which gate is which cannot be read off the lines alone.
                    std::string selectedTrack;
                    int selectedGate = 0;
                    editorrace::SelectedGate(ctx, &selectedTrack, &selectedGate, nullptr, nullptr);
                    ImDrawList* labels = ImGui::GetBackgroundDrawList();
                    const auto toScreen = [&](const Math::float3& p, ImVec2& s)
                    {
                        const DirectX::XMVECTOR clip = DirectX::XMVector4Transform(DirectX::XMVectorSet(p.x, p.y, p.z, 1.0f), iconViewProjection.xm());
                        const float w = DirectX::XMVectorGetW(clip);
                        if (w <= 1e-3f) { return false; }
                        s = ImVec2((DirectX::XMVectorGetX(clip) / w * 0.5f + 0.5f) * width, (0.5f - DirectX::XMVectorGetY(clip) / w * 0.5f) * height);
                        return s.x > -50.0f && s.x < width + 50.0f && s.y > -50.0f && s.y < height + 50.0f;
                    };
                    for (std::size_t i = 0; i < gates.size(); ++i)
                    {
                        const game::RaceGate& gate = gates[i];
                        const game::RaceGate& next = gates[(i + 1) % gates.size()];
                        const Math::float3 centre(gate.center.x, y, gate.center.y);
                        dd->AddLine(Math::float3(gate.a.x, y, gate.a.y), centre, Math::float4(1.0f, 0.2f, 0.15f, 1.0f));
                        dd->AddLine(centre, Math::float3(gate.b.x, y, gate.b.y), Math::float4(0.15f, 1.0f, 0.25f, 1.0f));
                        dd->AddLine(centre, Math::float3(next.center.x, y, next.center.y), Math::float4(1.0f, 0.9f, 0.3f, 0.85f));
                        if (i == 0) { dd->AddLine(centre, Math::float3(centre.x, y + 8.0f, centre.z), Math::float4(1.0f, 0.9f, 0.3f, 1.0f)); }
                        const bool chosen = selectedGate == gate.number && selectedTrack == shownTrack;
                        ImVec2 s;
                        if (toScreen(Math::float3(centre.x, y + 3.0f, centre.z), s))
                        {
                            char text[16];
                            std::snprintf(text, sizeof(text), "%d", gate.number);
                            const ImVec2 size = ImGui::CalcTextSize(text);
                            const ImVec2 at(s.x - size.x * 0.5f, s.y - size.y * 0.5f);
                            labels->AddRectFilled(ImVec2(at.x - 4.0f, at.y - 2.0f), ImVec2(at.x + size.x + 4.0f, at.y + size.y + 2.0f),
                                chosen ? IM_COL32(255, 200, 40, 230) : IM_COL32(0, 0, 0, 160), 3.0f);
                            labels->AddText(at, chosen ? IM_COL32(0, 0, 0, 255) : IM_COL32(255, 235, 120, 255), text);
                        }
                        ImVec2 sa;
                        ImVec2 sb;
                        if (chosen && toScreen(Math::float3(gate.a.x, y, gate.a.y), sa) && toScreen(Math::float3(gate.b.x, y, gate.b.y), sb))
                        {
                            labels->AddLine(sa, sb, IM_COL32(255, 200, 40, 255), 3.0f);
                            // The way through it: a boat crosses toward the next gate.
                            ImVec2 tip;
                            const Math::float2 ahead = gate.center + gate.along * std::max(6.0f, gate.halfWidth);
                            if (toScreen(Math::float3(ahead.x, y, ahead.y), tip) && toScreen(centre, s))
                            {
                                labels->AddLine(s, tip, IM_COL32(255, 200, 40, 255), 3.0f);
                                labels->AddCircleFilled(tip, 5.0f, IM_COL32(255, 200, 40, 255));
                            }
                        }
                    }
                    // Where a race starts: the zone a boat drives into before gate 1, and the grid's four places in it.
                    const game::RaceStart start = game::StartOf(track);
                    const auto corner = [&](float along, float across) {
                        const Math::float2 p = start.center + start.along * along + start.starboard * across;
                        return Math::float3(p.x, y, p.y);
                    };
                    const Math::float4 zone(0.15f, 1.0f, 0.45f, 1.0f);
                    dd->AddLine(corner(start.halfLength, -start.halfWidth), corner(start.halfLength, start.halfWidth), zone);
                    dd->AddLine(corner(start.halfLength, start.halfWidth), corner(-start.halfLength, start.halfWidth), zone);
                    dd->AddLine(corner(-start.halfLength, start.halfWidth), corner(-start.halfLength, -start.halfWidth), zone);
                    dd->AddLine(corner(-start.halfLength, -start.halfWidth), corner(start.halfLength, -start.halfWidth), zone);
                    for (const Math::float2& slot : start.slots)
                    {
                        const Math::float2 bow = slot + start.along * 5.0f;
                        const Math::float2 stern = slot - start.along * 5.0f;
                        dd->AddLine(Math::float3(bow.x, y, bow.y), Math::float3(stern.x, y, stern.y), Math::float4(1.0f, 1.0f, 1.0f, 1.0f));
                    }
                    // A selected job on this course: its beacon to the start zone's middle.
                    for (const auto& [beacon, jobTrack] : jobStarts)
                    {
                        if (jobTrack != shownTrack) { continue; }
                        dd->AddLine(Math::float3(beacon.x, beacon.y + editorjob::kMastHeight, beacon.z), Math::float3(start.center.x, y, start.center.y),
                                    Math::float4(1.0f, 0.55f, 0.25f, 1.0f));
                    }
                }
            }
        }
    }
}

// R25.g: Update's gizmo half -- a race gate's gizmo, else the primary selection's, the drag and its undo entry. What
// it reaches of Update (its locals) and of the gizmo (its members) are references under the same names; Update's
// lambdas are its methods under their names, so their bodies and call sites are as they were.
class ViewportGizmo::Manipulation
{
public:
    Manipulation(ViewportGizmo& gizmo, EditorContext& ctxIn, EditorCommandStack& commandStackIn, const Camera& cameraIn,
        float (&viewIn)[16], float (&projIn)[16], bool gizmoVisibleIn, bool& gizmoBusyIn, bool& gizmoHandledIn,
        EditorObjectId primaryIn, RenderableObject* primaryRenderableIn, EditorObject* primaryEnvironmentIn,
        EditorObject* primaryTransformOnlyIn)
        : ctx(ctxIn), commandStack(commandStackIn), camera(cameraIn), view(viewIn), proj(projIn),
          gizmoVisible(gizmoVisibleIn), gizmoBusy(gizmoBusyIn), gizmoHandled(gizmoHandledIn), primary(primaryIn),
          primaryRenderable(primaryRenderableIn), primaryEnvironment(primaryEnvironmentIn),
          primaryTransformOnly(primaryTransformOnlyIn), op_(gizmo.op_), transformSpace_(gizmo.transformSpace_),
          snapEnabled_(gizmo.snapEnabled_), temporarySnapInvertHeld_(gizmo.temporarySnapInvertHeld_),
          translationIncrement_(gizmo.translationIncrement_), rotationIncrement_(gizmo.rotationIncrement_),
          scaleIncrement_(gizmo.scaleIncrement_), wasUsing_(gizmo.wasUsing_), dragPrimary_(gizmo.dragPrimary_),
          primaryMatrixBeforeDrag_(gizmo.primaryMatrixBeforeDrag_),
          splinePropertiesBeforeDrag_(gizmo.splinePropertiesBeforeDrag_), dragSnapshots_(gizmo.dragSnapshots_),
          gateDragging_(gizmo.gateDragging_), gateDragA_(gizmo.gateDragA_), gateDragB_(gizmo.gateDragB_),
          gateBeforeA_(gizmo.gateBeforeA_), gateBeforeB_(gizmo.gateBeforeB_)
    {
    }

    void GateGizmo()
    {
        EditorObjectId gateA{};
        EditorObjectId gateB{};
        const bool gateSelected = gizmoVisible && editorrace::SelectedGate(ctx, nullptr, nullptr, &gateA, &gateB);
        const EditorObject* markA = gateSelected ? ctx.document.Find(gateA) : nullptr;
        const EditorObject* markB = gateSelected ? ctx.document.Find(gateB) : nullptr;
        if (markA && markB)
        {
            if (wasUsing_)
            {
                commitDrag();
                wasUsing_ = false;
            }
            const editorrace::Frame live = editorrace::FrameOf(markA->transform, markB->transform);
            if ((live.center - camera.GetPosition()).Dot(camera.GetDirection()) > 0.0f)
            {
                // Row-major, rows = the axes (X along the line, Y up, Z = X x Y), then the middle.
                float model[16] = {
                    live.across.x, 0.0f, live.across.y, 0.0f,
                    0.0f, 1.0f, 0.0f, 0.0f,
                    -live.across.y, 0.0f, live.across.x, 0.0f,
                    live.center.x, live.center.y, live.center.z, 1.0f };
                const ImGuizmo::OPERATION operation =
                    op_ == Op::Rotate ? ImGuizmo::ROTATE_Y : op_ == Op::Scale ? ImGuizmo::SCALE_X : ImGuizmo::TRANSLATE;
                float snapValues[3];
                ImGuizmo::Manipulate(view, proj, operation, ImGuizmo::LOCAL, model, nullptr,
                    snapForOperation(op_ == Op::Rotate ? ImGuizmo::ROTATE : op_ == Op::Scale ? ImGuizmo::SCALE : ImGuizmo::TRANSLATE, snapValues));
                const bool usingNow = ImGuizmo::IsUsing();
                if (usingNow && !gateDragging_)
                {
                    gateDragging_ = true;
                    gateDragA_ = gateA;
                    gateDragB_ = gateB;
                    gateBeforeA_ = markA->transform;
                    gateBeforeB_ = markB->transform;
                }
                if (usingNow && gateDragging_)
                {
                    const editorrace::Frame before = editorrace::FrameOf(gateBeforeA_, gateBeforeB_);
                    editorrace::Frame after = before;
                    after.center = Math::float3(model[12], model[13], model[14]);
                    if (op_ == Op::Scale)
                    {
                        // ImGuizmo scales the matrix it had when the drag began (unit axes): X's length is the factor.
                        const float factor = std::sqrt(model[0] * model[0] + model[1] * model[1] + model[2] * model[2]);
                        after.width = std::max(2.0f, before.width * factor);
                    }
                    else if (op_ == Op::Rotate)
                    {
                        after = editorrace::FrameWith(after, std::atan2(model[0], model[2]) * 57.2957795f);
                    }
                    EditorTransform newA = gateBeforeA_;
                    EditorTransform newB = gateBeforeB_;
                    editorrace::Place(before, after, newA, newB);
                    TransformObjectCommand::ApplyTransform(ctx, gateDragA_, newA);
                    TransformObjectCommand::ApplyTransform(ctx, gateDragB_, newB);
                }
                if (!usingNow && gateDragging_) { commitGateDrag(); }
                gizmoBusy = usingNow || ImGuizmo::IsOver();
                gizmoHandled = true;
            }
        }
        if (!gizmoHandled && gateDragging_) { commitGateDrag(); }
    }

    void PrimaryGizmo()
    {
        if (!gizmoHandled && gizmoVisible && (primaryRenderable || primaryEnvironment || primaryTransformOnly))
        {
            bool primaryHasPosition = false;
            bool primaryHasDirection = false;
            Math::float3 primaryPosition;
            Math::mat4 primaryModel;
            if (primaryRenderable)
            {
                primaryPosition = primaryRenderable->GetPosition();
                primaryModel = primaryRenderable->GetAuthoredModelMatrix(); // see captureDragSnapshots
            }
            else if (primaryTransformOnly)
            {
                primaryPosition = primaryTransformOnly->transform.position;
                primaryModel = MatrixFromTransform(primaryTransformOnly->transform);
                // A picked spline point takes the gizmo instead of the zone. Handled here
                // rather than as a separate manipulator so the point gets snapping, the same
                // drag-commit path and the same undo entry as everything else.
                editorzone::Zone activeZone;
                if (ctx.selection.ActivePoint() >= 0 &&
                    editorzone::FromObject(*primaryTransformOnly, activeZone) &&
                    ctx.selection.ActivePoint() < static_cast<int>(activeZone.points.size()))
                {
                    primaryPosition = activeZone.points[static_cast<std::size_t>(ctx.selection.ActivePoint())];
                    EditorTransform pointTransform;
                    pointTransform.position = primaryPosition;
                    pointTransform.rotationDeg = Math::float3(0.0f, 0.0f, 0.0f);
                    pointTransform.scale = Math::float3(1.0f, 1.0f, 1.0f);
                    primaryModel = MatrixFromTransform(pointTransform);
                }
            }
            else
            {
                primaryHasPosition = true;
                primaryHasDirection = primaryEnvironment->type != "pointLight";
                primaryPosition = primaryHasPosition ?
                    ReadFloat3(primaryEnvironment->properties, "position", Math::float3(0.0f, 0.0f, 0.0f)) :
                    camera.GetPosition() + camera.GetDirection() * 8.0f;
                const Math::float3 direction = primaryHasDirection ?
                    ReadFloat3(primaryEnvironment->properties, "direction", Math::float3(0.0f, -1.0f, 0.0f)) :
                    Math::float3(0.0f, -1.0f, 0.0f);
                float lightMatrix[16];
                BuildLightMatrix(primaryPosition, direction, lightMatrix);
                primaryModel = FromFloat16(lightMatrix);
            }

            const Math::float3 toPrimary = primaryPosition - camera.GetPosition();
            const Math::float3 cameraForward = camera.GetDirection();
            const bool inFront =
                (toPrimary.x * cameraForward.x + toPrimary.y * cameraForward.y + toPrimary.z * cameraForward.z) > 0.0f;
            if (inFront)
            {
                float model[16];
                ToFloat16(primaryModel, model);
                ImGuizmo::OPERATION operation = ToImGuizmo(op_);
                if (primaryEnvironment)
                {
                    if (operation == ImGuizmo::SCALE) { operation = ImGuizmo::TRANSLATE; }
                    if (!primaryHasDirection && operation == ImGuizmo::ROTATE) { operation = ImGuizmo::TRANSLATE; }
                    if (!primaryHasPosition && operation == ImGuizmo::TRANSLATE) { operation = ImGuizmo::ROTATE; }
                }

                const ImGuizmo::MODE mode = primaryEnvironment ||
                    transformSpace_ == TransformSpace::World ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
                float snapValues[3];
                ImGuizmo::Manipulate(view, proj, operation, mode, model, nullptr,
                    snapForOperation(operation, snapValues));
                const bool usingNow = ImGuizmo::IsUsing();
                // Dragging ONE POINT of a spline is its own small path. It cannot go through
                // the snapshot machinery, which moves whole objects by a matrix delta -- here
                // the object does not move at all, one number pair inside its properties does.
                const bool draggingSplinePoint = primaryTransformOnly && ctx.selection.ActivePoint() >= 0;
                if (draggingSplinePoint)
                {
                    if (usingNow && !wasUsing_)
                    {
                        splinePropertiesBeforeDrag_ = primaryTransformOnly->properties;
                    }
                    if (usingNow)
                    {
                        // World back to the object's own frame -- undoing scale and yaw -- so a
                        // rotated or stretched zone writes the point the user actually pointed
                        // at rather than one skewed by its own transform.
                        const Math::float3 world = TransformFromMatrix(FromFloat16(model)).position;
                        const EditorTransform& t = primaryTransformOnly->transform;
                        const float yaw = -t.rotationDeg.y * 0.017453293f;
                        const float c = std::cos(yaw);
                        const float s = std::sin(yaw);
                        const float dx = world.x - t.position.x;
                        const float dz = world.z - t.position.z;
                        const float sx = std::fabs(t.scale.x) > 1e-4f ? t.scale.x : 1.0f;
                        const float sz = std::fabs(t.scale.z) > 1e-4f ? t.scale.z : 1.0f;
                        std::vector<Math::float3> points =
                            editorzone::LocalPoints(*primaryTransformOnly);
                        if (ctx.selection.ActivePoint() < static_cast<int>(points.size()))
                        {
                            // Y comes back through the transform like the other two. Writing a
                            // literal 0 here is why a point could be dragged sideways and never
                            // up: the handle moved, the height was thrown away on the way to the
                            // document, and the sphere snapped back to the zone's plane.
                            const float sy = std::fabs(t.scale.y) > 1e-4f ? t.scale.y : 1.0f;
                            points[static_cast<std::size_t>(ctx.selection.ActivePoint())] = Math::float3(
                                (dx * c - dz * s) / sx, (world.y - t.position.y) / sy,
                                (dx * s + dz * c) / sz);
                            editorzone::StoreLocalPoints(*primaryTransformOnly, points);
                            ctx.document.SetDirty(true);
                        }
                    }
                    if (!usingNow && wasUsing_)
                    {
                        // One history entry for the whole drag, committed by replaying it: the
                        // live edits above were written straight to the document so the shape
                        // follows the mouse, and the command puts the BEFORE snapshot behind
                        // them so Ctrl+Z has something to go back to.
                        nlohmann::json after = primaryTransformOnly->properties;
                        primaryTransformOnly->properties = splinePropertiesBeforeDrag_;
                        commandStack.Execute(ctx, std::make_unique<EditObjectPropertiesCommand>(
                            primary, splinePropertiesBeforeDrag_, std::move(after),
                            "Move Spline Point"));
                    }
                }
                else
                {
                    if (usingNow && !wasUsing_)
                    {
                        captureDragSnapshots();
                        primaryMatrixBeforeDrag_ = primaryModel;
                        dragPrimary_ = primary;
                    }
                    if (usingNow && !dragSnapshots_.empty())
                    {
                        applyDragDelta(FromFloat16(model));
                    }
                    if (!usingNow && wasUsing_)
                    {
                        commitDrag();
                    }
                }
                wasUsing_ = usingNow;
                gizmoBusy = usingNow || ImGuizmo::IsOver();
                gizmoHandled = true;
            }
        }
        if (!gizmoHandled && wasUsing_)
        {
            commitDrag();
            wasUsing_ = false;
        }
    }

private:
    const float* snapForOperation(ImGuizmo::OPERATION operation, float values[3])
    {
        if (snapEnabled_ == temporarySnapInvertHeld_)
        {
            return nullptr;
        }

        const float increment = operation == ImGuizmo::ROTATE ? rotationIncrement_ :
            operation == ImGuizmo::SCALE ? scaleIncrement_ :
            translationIncrement_;
        values[0] = increment;
        values[1] = increment;
        values[2] = increment;
        return values;
    }

    void captureDragSnapshots()
    {
        dragSnapshots_.clear();
        dragSnapshots_.reserve(ctx.selection.Size());
        for (const EditorObjectId id : ctx.selection.Ordered())
        {
            if (EditorObject* object = ctx.document.Find(id))
            {
                RenderableObjectBase* runtime = ctx.scene.FindEditorObject(id.value);
                RenderableObject* renderable = runtime ? runtime->As<RenderableObject>() : nullptr;

                DragSnapshot snapshot;
                snapshot.id = id;
                snapshot.transform = object->transform;
                // A document object without a renderable is still a thing with a transform,
                // and skipping it here is why a zone could not be dragged at all. Its model
                // matrix comes from the document instead of from the scene -- the same
                // matrix, built from the same numbers, just not by way of a mesh.
                // AUTHORED, not GetModelMatrix(): a floating boat's model matrix carries this
                // frame's wave (its render offset), and a drag that started from it would write
                // the wave into the level.
                snapshot.model = renderable ? renderable->GetAuthoredModelMatrix()
                                            : MatrixFromTransform(object->transform);
                dragSnapshots_.push_back(std::move(snapshot));
                continue;
            }

            for (EditorObject& environment : ctx.document.Environment())
            {
                if (environment.id.value != id.value ||
                    (environment.type != "pointLight" && environment.type != "spotLight"))
                {
                    continue;
                }

                DragSnapshot snapshot;
                snapshot.id = id;
                snapshot.environment = true;
                snapshot.hasPosition = true;
                snapshot.hasDirection = environment.type != "pointLight";
                snapshot.properties = environment.properties;
                const Math::float3 pos = snapshot.hasPosition ?
                    ReadFloat3(snapshot.properties, "position", Math::float3(0.0f, 0.0f, 0.0f)) :
                    camera.GetPosition() + camera.GetDirection() * 8.0f;
                const Math::float3 dir = snapshot.hasDirection ?
                    ReadFloat3(snapshot.properties, "direction", Math::float3(0.0f, -1.0f, 0.0f)) :
                    Math::float3(0.0f, -1.0f, 0.0f);
                float lightMatrix[16];
                BuildLightMatrix(pos, dir, lightMatrix);
                snapshot.model = FromFloat16(lightMatrix);
                dragSnapshots_.push_back(std::move(snapshot));
                break;
            }
        }
    }

    void applyDragDelta(const Math::mat4& currentPrimaryMatrix)
    {
        const Math::mat4 delta = Math::mat4::Inverse(primaryMatrixBeforeDrag_) * currentPrimaryMatrix;
        for (const DragSnapshot& snapshot : dragSnapshots_)
        {
            if (!snapshot.environment)
            {
                TransformObjectCommand::ApplyTransform(
                    ctx,
                    snapshot.id,
                    TransformFromMatrix(snapshot.model * delta));
                continue;
            }

            for (EditorObject& environment : ctx.document.Environment())
            {
                if (environment.id.value != snapshot.id.value)
                {
                    continue;
                }

                nlohmann::json properties = snapshot.properties;
                if (snapshot.hasPosition)
                {
                    const Math::float3 position = delta.TransformPoint(
                        ReadFloat3(snapshot.properties, "position", Math::float3(0.0f, 0.0f, 0.0f)));
                    properties["position"] = { position.x, position.y, position.z };
                }
                if (snapshot.hasDirection)
                {
                    const Math::float3 direction = delta.TransformDirection(
                        ReadFloat3(snapshot.properties, "direction", Math::float3(0.0f, -1.0f, 0.0f))).Normalized();
                    properties["direction"] = { direction.x, direction.y, direction.z };
                }
                environment.properties = std::move(properties);
                EnvironmentRuntime::Apply(ctx, environment);
                ctx.document.SetDirty(true);
                break;
            }
        }
    }

    void commitDrag()
    {
        std::vector<std::unique_ptr<EditorCommand>> commands;
        commands.reserve(dragSnapshots_.size());
        for (const DragSnapshot& snapshot : dragSnapshots_)
        {
            if (!snapshot.environment)
            {
                const EditorObject* object = ctx.document.Find(snapshot.id);
                if (object && !TransformMatches(snapshot.transform, object->transform))
                {
                    commands.push_back(std::make_unique<TransformObjectCommand>(
                        snapshot.id, snapshot.transform, object->transform));
                }
                continue;
            }

            for (const EditorObject& environment : ctx.document.Environment())
            {
                if (environment.id.value == snapshot.id.value &&
                    environment.properties != snapshot.properties)
                {
                    commands.push_back(std::make_unique<EditEnvironmentCommand>(
                        snapshot.id,
                        snapshot.properties,
                        environment.properties,
                        "Transform Environment Light"));
                    break;
                }
            }
        }

        if (commands.size() == 1)
        {
            commandStack.Execute(ctx, std::move(commands.front()));
        }
        else if (!commands.empty())
        {
            auto composite = std::make_unique<CompositeCommand>(
                "Transform " + std::to_string(commands.size()) + " Objects");
            for (std::unique_ptr<EditorCommand>& command : commands)
            {
                composite->Add(std::move(command));
            }
            commandStack.Execute(ctx, std::move(composite));
        }
        dragSnapshots_.clear();
        dragPrimary_ = EditorObjectId{};
    }

    // A RACE GATE (its two marks selected, EditorRaceTracks.h) takes one gizmo of its own, at its middle with its X axis
    // along the line between the marks: Translate moves it, Rotate turns it about the vertical through its middle (each
    // mark's yaw turning with it), Scale (X) widens it -- the marks slide along the line, the middle stays. Live while
    // dragging; one undo entry when the drag ends.
    void commitGateDrag()
    {
        const EditorObject* markA = ctx.document.Find(gateDragA_);
        const EditorObject* markB = ctx.document.Find(gateDragB_);
        if (markA && markB && (!TransformMatches(gateBeforeA_, markA->transform) || !TransformMatches(gateBeforeB_, markB->transform)))
        {
            auto composite = std::make_unique<CompositeCommand>(
                op_ == Op::Rotate ? "Turn Race Gate" : op_ == Op::Scale ? "Widen Race Gate" : "Move Race Gate");
            composite->Add(std::make_unique<TransformObjectCommand>(gateDragA_, gateBeforeA_, markA->transform));
            composite->Add(std::make_unique<TransformObjectCommand>(gateDragB_, gateBeforeB_, markB->transform));
            commandStack.Execute(ctx, std::move(composite));
        }
        gateDragging_ = false;
    }

    // Update's locals.
    EditorContext& ctx;
    EditorCommandStack& commandStack;
    const Camera& camera;
    float (&view)[16];
    float (&proj)[16];
    const bool gizmoVisible;
    bool& gizmoBusy;
    bool& gizmoHandled;
    const EditorObjectId primary;
    RenderableObject* const primaryRenderable;
    EditorObject* const primaryEnvironment;
    EditorObject* const primaryTransformOnly;
    // The gizmo's members.
    const Op& op_;
    const TransformSpace& transformSpace_;
    const bool& snapEnabled_;
    const bool& temporarySnapInvertHeld_;
    const float& translationIncrement_;
    const float& rotationIncrement_;
    const float& scaleIncrement_;
    bool& wasUsing_;
    EditorObjectId& dragPrimary_;
    Math::mat4& primaryMatrixBeforeDrag_;
    nlohmann::json& splinePropertiesBeforeDrag_;
    std::vector<DragSnapshot>& dragSnapshots_;
    bool& gateDragging_;
    EditorObjectId& gateDragA_;
    EditorObjectId& gateDragB_;
    EditorTransform& gateBeforeA_;
    EditorTransform& gateBeforeB_;
};

void ViewportGizmo::Update(EditorContext& ctx,
    EditorCommandStack& commandStack,
    const AssetRegistry& registry,
    const EditorExtensionRegistry& extensions)
{
    CPU_SCOPE(ProfilerScopes::kViewportGizmoUpdate);
    ImGuiIO& io = ImGui::GetIO();

    const float width = static_cast<float>(ctx.renderer.GetWidth());
    const float height = static_cast<float>(ctx.renderer.GetHeight());
    if (width <= 0.0f || height <= 0.0f) { return; }

    DrawViewportDropTarget(ctx, commandStack, registry, extensions, width, height);

    std::vector<IconHit> iconHits;

    // A click on a race mark selects its GATE, both marks (Alt+click: the mark alone): a gate is what is edited, and the
    // gizmo then moves it as one.
    const auto selectPicked = [&](EditorObjectId id, bool toggle, bool single)
    {
        const std::vector<EditorObjectId> gate = single ? std::vector<EditorObjectId>{} : editorrace::GateMarksOf(ctx.document, id);
        if (gate.size() != 2)
        {
            if (toggle) { ctx.selection.Toggle(id); }
            else { ctx.selection.Replace(id); }
            return;
        }
        if (toggle)
        {
            const bool had = ctx.selection.Contains(id);
            for (const EditorObjectId mark : gate)
            {
                if (had) { ctx.selection.Remove(mark); }
                else { ctx.selection.Add(mark); }
            }
            return;
        }
        ctx.selection.SetOrdered(gate, id);
    };

    uint32_t pickedObjectId = 0;
    if (ctx.renderer.ConsumeObjectIdPick(pickedObjectId))
    {
        EditorObjectId id{ static_cast<std::uint64_t>(pickedObjectId) };
        if (pickedObjectId != 0 && ctx.document.Find(id) && ctx.scene.FindEditorObject(id.value))
        {
            selectPicked(id, pendingPickToggle_, pendingPickSingle_);
        }
        else if (!pendingPickToggle_)
        {
            ctx.selection.Clear();
        }
        pendingPickToggle_ = false;
        pendingPickSingle_ = false; // a pick nobody clicked (MCP pick) takes no Alt of an earlier click
    }

    // Right mouse = camera look (LookToggle). While flying, keep drawing active
    // gizmos but disable their mouse handling so they cannot grab the frozen
    // cursor and interrupt camera look.
    const bool flying = ImGui::IsMouseDown(ImGuiMouseButton_Right);
    const bool gizmoVisible = op_ != Op::Select;

    ImGuizmo::BeginFrame();
    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist(ImGui::GetBackgroundDrawList());
    ImGuizmo::SetRect(0.0f, 0.0f, width, height);
    ImGuizmo::Enable(!flying && gizmoVisible);

    const Camera& camera = ctx.scene.CameraRef();
    float view[16];
    float proj[16];
    ToFloat16(camera.GetViewMatrix(), view);
    ToFloat16(camera.GetProjMatrixNoJitter(), proj);

    // Shared projection and picking for editor atlas icons.
    const Math::mat4& iconViewProjection = camera.GetViewProjMatrixNoJitter();
    // R25.g: the icons (a click on one selects it), the selected light's shape and the pontoons, the zones and the
    // race course -- Update's parts, each taking the locals it reads under their names.
    DrawWorldIcons(ctx, iconHits, width, height, iconViewProjection);
    DrawSelectedShapes(ctx);
    DrawZonesAndRaceCourses(ctx, iconViewProjection, width, height);

    bool gizmoBusy = false;

    const EditorObjectId primary = ctx.selection.Primary();
    EditorObject* primaryObject = ctx.document.Find(primary);
    RenderableObjectBase* primaryRuntime = primaryObject ? ctx.scene.FindEditorObject(primary.value) : nullptr;
    RenderableObject* primaryRenderable = primaryRuntime ? primaryRuntime->As<RenderableObject>() : nullptr;
    EditorObject* primaryEnvironment = nullptr;
    if (!primaryObject)
    {
        for (EditorObject& environment : ctx.document.Environment())
        {
            if (environment.id.value == primary.value &&
                (environment.type == "pointLight" || environment.type == "spotLight"))
            {
                primaryEnvironment = &environment;
                break;
            }
        }
    }

    // A document object with a transform and no renderable gets the gizmo from its own
    // transform. Without this the condition below was "has a mesh in the scene", which
    // silently excluded every transform-carrying object that is not drawn -- zones, and
    // freeCameraStart before them.
    EditorObject* primaryTransformOnly =
        (primaryObject && !primaryRenderable) ? primaryObject : nullptr;

    bool gizmoHandled = false;

    // R25.g: the gizmo -- a race gate's, else the primary selection's -- is Manipulation's: Update's locals and the
    // gizmo's members it reaches are its references under the same names, the drag's lambdas its methods.
    Manipulation manipulation(*this, ctx, commandStack, camera, view, proj, gizmoVisible, gizmoBusy, gizmoHandled,
        primary, primaryRenderable, primaryEnvironment, primaryTransformOnly);
    manipulation.GateGizmo();
    manipulation.PrimaryGizmo();

    // Click-to-select: only over the 3D view, not on the gizmo, not while flying.
    if (flying || io.WantCaptureMouse || gizmoBusy) { return; }
    if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left)) { return; }

    // A spline point takes priority over everything: its handles sit on top of the zone it
    // belongs to, and the zone is already selected, so a click here means the point and
    // cannot sensibly mean anything else. Clicking the active one again lets go, which is
    // how the gizmo is handed back to the zone as a whole.
    if (EditorObject* selectedZoneObject = ctx.document.Find(ctx.selection.Primary()))
    {
        editorzone::Zone selectedZone;
        if (editorzone::FromObject(*selectedZoneObject, selectedZone) &&
            selectedZone.shape == editorzone::Shape::Spline)
        {
            // RAY AGAINST THE SPHERES, in 3D, nearest hit along the ray.
            //
            // The first version projected each point to the screen and took the first one
            // inside a 14-pixel box -- first in INDEX order, not nearest. Point the camera
            // along the curve so the handles overlap and it grabbed whichever happened to
            // come first in the array, which is the wrong one about half the time. The
            // handles are spheres with a real radius, so the honest test is the one the
            // shape already implies, and "nearest along the ray" is unambiguous even when
            // three of them stack up.
            Math::float3 rayOrigin;
            Math::float3 rayDirection;
            if (BuildViewportCursorRay(camera, io.MousePos, ImVec2(0.0f, 0.0f), width, height,
                    rayOrigin, rayDirection))
            {
                const float radius = editorzone::PointRadius(*selectedZoneObject);
                int nearest = -1;
                float nearestT = 0.0f;
                for (std::size_t index = 0; index < selectedZone.points.size(); ++index)
                {
                    const Math::float3 toCentre = selectedZone.points[index] - rayOrigin;
                    const float along = toCentre.x * rayDirection.x +
                        toCentre.y * rayDirection.y + toCentre.z * rayDirection.z;
                    if (along <= 0.0f)
                    {
                        continue;   // behind the camera
                    }
                    const float perpSq =
                        (toCentre.x * toCentre.x + toCentre.y * toCentre.y +
                         toCentre.z * toCentre.z) - along * along;
                    if (perpSq > radius * radius)
                    {
                        continue;
                    }
                    if (nearest < 0 || along < nearestT)
                    {
                        nearest = static_cast<int>(index);
                        nearestT = along;
                    }
                }
                if (nearest >= 0)
                {
                    // Clicking the active one again lets go, handing the gizmo back to the
                    // zone as a whole.
                    ctx.selection.SetActivePoint(
                        ctx.selection.ActivePoint() == nearest ? -1 : nearest);
                    return;
                }
            }
        }
    }

    // Editor icon billboards take click priority over mesh id-buffer picking.
    for (auto it = iconHits.rbegin(); it != iconHits.rend(); ++it)
    {
        if (io.MousePos.x >= it->mn.x && io.MousePos.x <= it->mx.x &&
            io.MousePos.y >= it->mn.y && io.MousePos.y <= it->mx.y)
        {
            // A zone's icon selects the whole object, not a previously active spline point.
            if (const EditorObject* object = ctx.document.Find(it->id);
                object && object->type == editorzone::kTypeName)
            {
                ctx.selection.SetActivePoint(-1);
            }
            if (io.KeyCtrl) { ctx.selection.Toggle(it->id); }
            else { ctx.selection.Replace(it->id); }
            return;
        }
    }

    if (ctx.renderer.RequestObjectIdPick(io.MousePos.x, io.MousePos.y))
    {
        pendingPickToggle_ = io.KeyCtrl;
        pendingPickSingle_ = io.KeyAlt;
        return;
    }

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    Math::float3 origin;
    Math::float3 dir;
    if (!viewport || !BuildViewportCursorRay(
            camera, io.MousePos, viewport->Pos, width, height, origin, dir))
    {
        return;
    }

    const Scene::SceneObjectId hit = ctx.scene.RaycastEditorObject(origin, dir);
    if (hit != 0)
    {
        selectPicked(EditorObjectId{ hit }, io.KeyCtrl, io.KeyAlt);
    }
    else if (!io.KeyCtrl)
    {
        ctx.selection.Clear();
    }
}

#endif // WITH_EDITOR
