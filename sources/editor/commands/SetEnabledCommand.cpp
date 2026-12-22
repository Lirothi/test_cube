#include "editor/commands/SetEnabledCommand.h"
#if WITH_EDITOR

#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "rendering/renderables/RenderableObjectBase.h"

SetEnabledCommand::SetEnabledCommand(EditorObjectId id, bool enabled)
    : id_(id)
    , enabled_(enabled)
{
}

void SetEnabledCommand::Apply(EditorContext& ctx, bool enabled)
{
    if (EditorObject* obj = ctx.document.Find(id_))
    {
        obj->enabled = enabled;
    }

    // Runtime visibility (skipped during bucketization when hidden): the queues are stale. The indirect/VSM
    // caster table is not rebuilt: the object keeps its place there (GpuScene::UpdateForFrame).
    if (RenderableObjectBase* base = ctx.scene.FindEditorObject(id_.value))
    {
        const bool visibilityChanged = base->IsVisibleGame() != enabled;
        base->SetVisible(enabled);
        if (visibilityChanged && base->CastsShadowGame())
        {
            ctx.scene.NotifyEditorObjectShownChanged();
        }
    }

    ctx.document.SetDirty(true);
}

bool SetEnabledCommand::Execute(EditorContext& ctx)
{
    // Undo used to apply !enabled_, which is the state before only if Execute really flipped
    // it: "show" on an object that was already shown, then Ctrl+Z, hid it. Captured once, so
    // a Redo cannot move the point Undo returns to.
    if (!captured_)
    {
        if (const EditorObject* obj = ctx.document.Find(id_))
        {
            oldEnabled_ = obj->enabled;
        }
        else if (const RenderableObjectBase* base = ctx.scene.FindEditorObject(id_.value))
        {
            oldEnabled_ = base->IsVisibleGame();
        }
        else
        {
            oldEnabled_ = !enabled_;
        }
        captured_ = true;
    }
    Apply(ctx, enabled_);
    return true;
}

void SetEnabledCommand::Undo(EditorContext& ctx)
{
    Apply(ctx, oldEnabled_);
}

#endif // WITH_EDITOR
