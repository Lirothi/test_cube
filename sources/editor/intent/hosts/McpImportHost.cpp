#include "editor/intent/hosts/McpImportHost.h"
#if WITH_EDITOR

#include "editor/ui/ImportPanel.h"

// Architecture plan R21.2: the bodies are EditorController::McpImportHost's, verbatim but for owner_.x_ -> x_.
McpImportHost::~McpImportHost() { editormcp::SetImportHost(nullptr); }

std::string McpImportHost::Staging() { return importPanel_.StagingJson(); }

bool McpImportHost::Start(const std::string& name, float targetSizeM, bool split,
    const std::map<std::string, std::string>& surfaces, std::string& outText)
{
    // Opened for the import's sake only -> closed again once it has finished (Tick), so a
    // scripted batch does not leave the window over the viewport the next screenshot needs.
    openedWindow_ = openedWindow_ || !showImportPanel_;
    showImportPanel_ = true;
    return importPanel_.StartMeshImport(name, targetSizeM, split, surfaces, outText);
}

std::string McpImportHost::Status() { return importPanel_.StatusJson(); }

void McpImportHost::Tick()
{
    if (openedWindow_ && !importPanel_.Busy())
    {
        showImportPanel_ = false;
        openedWindow_ = false;
    }
}

#endif // WITH_EDITOR
