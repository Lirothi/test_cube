#include "editor/commands/CompositeCommand.h"
#if WITH_EDITOR

#include <utility>

#include "editor/EditorContext.h"

CompositeCommand::CompositeCommand(std::string historyLabel)
    : historyLabel_(std::move(historyLabel))
{
}

void CompositeCommand::Add(std::unique_ptr<EditorCommand> command)
{
    if (command)
    {
        commands_.push_back(std::move(command));
    }
}

bool CompositeCommand::Execute(EditorContext& ctx)
{
    if (commands_.empty())
    {
        return false;
    }

    const bool dirtyBefore = ctx.document.IsDirty();
    const auto takeBack = [&](std::size_t executed)
    {
        while (executed > 0)
        {
            --executed;
            commands_[executed]->Undo(ctx);
        }
        ctx.document.SetDirty(dirtyBefore);
    };
    for (std::size_t executed = 0; executed < commands_.size(); ++executed)
    {
        bool done = false;
        try
        {
            done = commands_[executed]->Execute(ctx);
        }
        catch (...)
        {
            // A child that throws (a field of another type) is caught by the caller since R9.6d / R10.2 (RunEditorAction,
            // DrawPanelGuarded): what the children before it did goes back first, or half the edit would stay with no
            // undo entry for it.
            takeBack(executed);
            throw;
        }
        if (!done)
        {
            takeBack(executed);
            return false;
        }
    }
    return true;
}

void CompositeCommand::Undo(EditorContext& ctx)
{
    for (auto it = commands_.rbegin(); it != commands_.rend(); ++it)
    {
        (*it)->Undo(ctx);
    }
}

#endif // WITH_EDITOR
