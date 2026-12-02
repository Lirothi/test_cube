#pragma once
#if WITH_EDITOR

#include <string>

// Architecture plan R21.2: the level path's two helpers, out of EditorController.cpp's anonymous namespace (verbatim),
// so the MCP level host in its own file names a level as the editor does.
namespace editorlevel
{
    // Forward slashes: the form editor_state.json, the recent list and the level manager compare.
    std::string NormalizeLevelPath(std::string path);
    // A regular file on disk at that path (the editor's own file dialogs, the recent list, open_level).
    bool LevelFileExists(const std::string& path);
}

#endif // WITH_EDITOR
