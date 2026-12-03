#pragma once
#if WITH_EDITOR

#include <optional>
#include <vector>

#include "core/math/Math.h"
#include "editor/scene/EditorSceneDocument.h" // EditorTransform
#include "materials/Texture2D.h"

struct EditorContext;
class EditorCommandStack;
class AssetRegistry;
class EditorExtensionRegistry;

// Viewport interaction: click-to-select picking (CPU ray vs object bounds) and an
// on-screen translate/rotate/scale gizmo (ImGuizmo) for the selected object. One
// gizmo drag = one TransformObjectCommand (undoable).
class ViewportGizmo
{
public:
    enum class Op { Select, Translate, Rotate, Scale };
    enum class TransformSpace { Local, World };

    // Shutdown, the GPU idle: the icon atlas goes before the device does (the gizmo itself outlives it).
    void ReleaseGpuResources() { iconAtlas_.reset(); iconAtlasTried_ = false; iconAtlasReady_ = false; }

    struct PersistentState
    {
        bool snapEnabled = false;
        float translationIncrement = 0.1f;
        float rotationIncrement = 15.0f;
        float scaleIncrement = 0.1f;
        TransformSpace transformSpace = TransformSpace::World;
    };

    // Draw the Select/Translate/Rotate/Scale mode buttons (call from the editor toolbar).
    void DrawModeButtons(const char* hotkeyHintText);

    // Per-frame: draw + handle the gizmo for the selection, then click-to-pick.
    void Update(EditorContext& ctx,
        EditorCommandStack& commandStack,
        const AssetRegistry& registry,
        const EditorExtensionRegistry& extensions);

    void SetMode(Op op) { op_ = op; }
    Op GetMode() const { return op_; }
    void SetTemporarySnapInvert(bool held) { temporarySnapInvertHeld_ = held; }
    PersistentState GetPersistentState() const;
    void SetPersistentState(const PersistentState& state);
    void CycleTransformMode();
    const char* ModeLabel() const;
    static const char* ModeLabel(Op op);

private:
    // R25.g: Update's parts.
    struct IconHit;     // an icon's box on the screen (ViewportGizmo.cpp)
    class Manipulation; // the gizmo: a race gate's or the primary's, the drag, its undo entry (ViewportGizmo.cpp)
    void DrawWorldIcons(EditorContext& ctx, std::vector<IconHit>& iconHits, float width, float height,
        const Math::mat4& iconViewProjection);
    void DrawSelectedShapes(EditorContext& ctx) const;
    void DrawZonesAndRaceCourses(EditorContext& ctx, const Math::mat4& iconViewProjection, float width,
        float height) const;

    struct DragSnapshot
    {
        EditorObjectId id{};
        bool environment = false;
        bool hasPosition = false;
        bool hasDirection = false;
        EditorTransform transform{};
        nlohmann::json properties;
        Math::mat4 model;
    };

    Op op_ = Op::Translate;
    TransformSpace transformSpace_ = TransformSpace::World;
    bool snapEnabled_ = false;
    bool temporarySnapInvertHeld_ = false;
    float translationIncrement_ = 0.5f;
    float rotationIncrement_ = 15.0f;
    float scaleIncrement_ = 0.1f;
    bool wasUsing_ = false;
    EditorObjectId dragPrimary_{};
    Math::mat4 primaryMatrixBeforeDrag_;
    // The zone's properties as they were when a point drag began, so the whole drag lands
    // on the undo stack as one entry rather than one per frame.
    nlohmann::json splinePropertiesBeforeDrag_;
    std::vector<DragSnapshot> dragSnapshots_;
    bool pendingPickToggle_ = false;
    bool pendingPickSingle_ = false; // Alt held at the click: a race mark alone, not its gate
    // A race GATE selected (its two marks, EditorRaceTracks.h) takes one gizmo of its own: its middle, its line's turn
    // (Rotate, about the vertical) and its width (Scale, along the line). The marks as they were when the drag began.
    bool gateDragging_ = false;
    EditorObjectId gateDragA_{};
    EditorObjectId gateDragB_{};
    EditorTransform gateBeforeA_{};
    EditorTransform gateBeforeB_{};

    // Editor icon billboards for world-positioned editor entities: screen-space,
    // always-on-top ImGui overlay images drawn from the icon atlas, clickable to
    // select the entity. Loaded lazily on first use.
    std::optional<Texture2D> iconAtlas_; // made on first use, reset by ReleaseGpuResources
    bool iconAtlasTried_ = false;
    bool iconAtlasReady_ = false;
};

#endif // WITH_EDITOR
