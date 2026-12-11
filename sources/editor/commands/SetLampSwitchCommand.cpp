#include "editor/commands/SetLampSwitchCommand.h"
#if WITH_EDITOR

#include <utility>

#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "rendering/renderables/GBufferRenderable.h"
#include "rendering/renderables/RenderableObjectBase.h"

SetLampSwitchCommand::SetLampSwitchCommand(EditorObjectId id, LampSwitch lampSwitch)
    : id_(id)
    , lampSwitch_(lampSwitch)
{
}

void SetLampSwitchCommand::Apply(EditorContext& ctx, EditorObjectId id, LampSwitch lampSwitch)
{
    if (EditorObject* obj = ctx.document.Find(id))
    {
        if (lampSwitch != LampSwitch::Always) { obj->properties["onAt"] = LampSwitchName(lampSwitch); }
        else { obj->properties.erase("onAt"); }
    }
    if (RenderableObjectBase* base = ctx.scene.FindEditorObject(id.value))
    {
        if (GBufferRenderable* object = base->As<GBufferRenderable>())
        {
            object->SetLampSwitch(lampSwitch);
        }
    }
    ctx.document.SetDirty(true);
}

bool SetLampSwitchCommand::Execute(EditorContext& ctx)
{
    const EditorObject* obj = ctx.document.Find(id_);
    if (!obj) { return false; }
    const auto it = obj->properties.find("onAt");
    before_ = it != obj->properties.end() && it->is_string() ? LampSwitchFromName(it->get<std::string>()) : LampSwitch::Always;
    Apply(ctx, id_, lampSwitch_);
    return true;
}

void SetLampSwitchCommand::Undo(EditorContext& ctx)
{
    Apply(ctx, id_, before_);
}

SetLampUnlockCommand::SetLampUnlockCommand(EditorObjectId id, std::string label)
    : id_(id)
    , label_(std::move(label))
{
}

void SetLampUnlockCommand::Apply(EditorContext& ctx, EditorObjectId id, const std::string& label)
{
    if (EditorObject* obj = ctx.document.Find(id))
    {
        if (!label.empty()) { obj->properties["unlock"] = label; }
        else { obj->properties.erase("unlock"); }
    }
    if (RenderableObjectBase* base = ctx.scene.FindEditorObject(id.value))
    {
        if (GBufferRenderable* object = base->As<GBufferRenderable>()) { object->SetLampLabel(LampLabelOf(label)); }
    }
    ctx.document.SetDirty(true);
}

bool SetLampUnlockCommand::Execute(EditorContext& ctx)
{
    const EditorObject* obj = ctx.document.Find(id_);
    if (!obj) { return false; }
    const auto it = obj->properties.find("unlock");
    before_ = it != obj->properties.end() && it->is_string() ? it->get<std::string>() : std::string();
    Apply(ctx, id_, label_);
    return true;
}

void SetLampUnlockCommand::Undo(EditorContext& ctx)
{
    Apply(ctx, id_, before_);
}

#endif // WITH_EDITOR
