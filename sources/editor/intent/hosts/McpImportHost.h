#pragma once
#if WITH_EDITOR

#include <map>
#include <string>

#include "editor/intent/EditorMcpServer.h" // editormcp::ImportHost

class ImportPanel;

// The MCP door's view of the Import window (list_staging / import_asset / import_status).
// Registered every frame right before the MCP calls are serviced; withdrawn when the editor
// goes away. Starting an import OPENS the window, because the import only finishes while the
// window is drawn -- PollImport runs from its Draw, as it does for a click.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- the Import window and
// the flag that shows it -- comes through the constructor.
class McpImportHost final : public editormcp::ImportHost
{
public:
    McpImportHost(ImportPanel& importPanel, bool& showImportPanel)
        : importPanel_(importPanel), showImportPanel_(showImportPanel) {}
    ~McpImportHost() override;
    std::string Staging() override;
    bool Start(const std::string& name, float targetSizeM, bool split,
        const std::map<std::string, std::string>& surfaces, std::string& outText) override;
    std::string Status() override;
    // Once a frame, after the window has drawn (its Draw is what finishes an import).
    void Tick();

private:
    ImportPanel& importPanel_;
    bool& showImportPanel_;
    bool openedWindow_ = false;
};

#endif // WITH_EDITOR
