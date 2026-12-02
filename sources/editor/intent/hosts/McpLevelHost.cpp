#include "editor/intent/hosts/McpLevelHost.h"
#if WITH_EDITOR

#include "core/logging/Log.h"
#include "editor/EditorLevelPath.h"
#include "editor/serialization/LevelDocumentSerializer.h"

using editorlevel::LevelFileExists;
using editorlevel::NormalizeLevelPath;

// Architecture plan R21.2: the bodies are EditorController::McpLevelHost's, verbatim but for owner_.x_ -> x_ and the two
// calls into the editor (RequestOpenLevelPath, pendingLevelAction_), which are the constructor's callbacks.
McpLevelHost::~McpLevelHost() { editormcp::SetLevelHost(nullptr); }

bool McpLevelHost::Save(std::string& outText)
{
    EditorSceneDocument& document = document_;
    const std::string path = NormalizeLevelPath(document.LevelPath());
    if (path.empty())
    {
        outText = "the level has no file yet; Save As is the person's (File > Save As)";
        return false;
    }
    if (!LevelDocumentSerializer::SaveToFile(document, path))
    {
        levelStatus_ = "Save failed";
        outText = "writing " + path + " failed; the level is unchanged on disk";
        return false;
    }
    document.SetDirty(false);
    levelStatus_ = "Saved " + path + " (MCP)";
    LOG_INFO(logging::LogCategory::Editor, "MCP: saved {} ({} objects)", path, document.Objects().size());
    outText = "Saved " + path + " (" + std::to_string(document.Objects().size()) + " objects, " +
        std::to_string(document.Environment().size()) + " environment entries)";
    return true;
}

bool McpLevelHost::Open(const std::string& path, bool discardChanges, std::string& outText)
{
    if (!levelManager)
    {
        outText = "the editor has not drawn a frame yet; try again";
        return false;
    }
    const std::string normalized = NormalizeLevelPath(path);
    if (normalized.empty() || !LevelFileExists(normalized))
    {
        outText = "no level file at " + path;
        return false;
    }
    if (document_.IsDirty() && !discardChanges)
    {
        outText = "the open level (" + document_.LevelPath() + ") has unsaved edits -- the person's: save_level "
                  "if they asked, or open_level with discardChanges: true if they agreed to lose them";
        return false;
    }
    if (!requestOpen_(*levelManager, normalized))
    {
        outText = levelStatus_.empty() ? "opening " + normalized + " failed" : levelStatus_;
        return false;
    }
    LOG_INFO(logging::LogCategory::Editor, "MCP: opening {}", normalized);
    outText = "Opening " + normalized + " -- the load runs at the next frame; get_camera answers from it once it is in.";
    return true;
}

editormcp::LevelHost::Status McpLevelHost::Describe()
{
    Status status;
    status.path = NormalizeLevelPath(document_.LevelPath());
    status.loading = loading_(); // cleared when the request completes
    status.dirty = document_.IsDirty();
    return status;
}

#endif // WITH_EDITOR
