#pragma once
#if WITH_EDITOR

#include <functional>
#include <string>
#include <utility>

#include "editor/intent/EditorMcpServer.h" // editormcp::LevelHost (and EditorSceneDocument)

class LevelManager;

// save_level: the open level written as Ctrl+S writes it, minus the per-level camera state
// (MCP moves the camera for screenshots). Registered next to the import host every frame.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- the document, the level
// status line, whether a level request is pending, the editor's road to open a level -- comes through the constructor.
class McpLevelHost final : public editormcp::LevelHost
{
public:
    using Loading = std::function<bool()>;
    using RequestOpen = std::function<bool(LevelManager& levelManager, const std::string& normalizedPath)>;
    McpLevelHost(EditorSceneDocument& document, std::string& levelStatus, Loading loading, RequestOpen requestOpen)
        : document_(document), levelStatus_(levelStatus), loading_(std::move(loading)), requestOpen_(std::move(requestOpen))
    {
    }
    ~McpLevelHost() override;
    bool Save(std::string& outText) override;
    bool Open(const std::string& path, bool discardChanges, std::string& outText) override;
    Status Describe() override;
    LevelManager* levelManager = nullptr; // Draw's, set every frame before the host is registered

private:
    EditorSceneDocument& document_;
    std::string& levelStatus_;
    Loading loading_;         // a level request is pending (cleared when the request completes)
    RequestOpen requestOpen_; // the editor's RequestOpenLevelPath: no camera kept, no unsaved-changes popup
};

#endif // WITH_EDITOR
