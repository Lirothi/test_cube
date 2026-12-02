#include "editor/intent/hosts/McpModelHost.h"
#if WITH_EDITOR

#include "editor/intent/LlmIntentSource.h"
#include "editor/ui/CommandBarPanel.h"

// Architecture plan R21.2: the bodies are EditorController::McpModelHost's, verbatim but for owner_.x_ -> x_.
McpModelHost::~McpModelHost() { editormcp::SetModelHost(nullptr); }

editormcp::ModelHost::Status McpModelHost::Describe() const
{
    Status s;
    LlmIntentSource& model = commandBar_.Model();
    s.configured = commandBar_.ModelSettings().Configured();
    s.warmed = modelWarmed_;
    s.busy = model.Busy() || model.BusyInBackground();
    s.serverUp = model.ServerIsUp();
    s.ownsServer = model.OwnsRunningServer();
    s.previewAwaitsRun = commandBar_.PreviewAwaitsRun();
    s.askPending = !pendingPhrase.empty();
    s.serverLine = model.StatusLine();
    s.boxStatus = commandBar_.StatusText();
    s.lastAnswer = model.LastRawAnswer();
    return s;
}

bool McpModelHost::RunPreview(std::string& outStatus)
{
    if (!commandBar_.PreviewAwaitsRun()) { return false; }
    pendingRun = true; // pressed at the frame's harness step, through the button's own call
    outStatus = "from this frame's end; model {action: status} shows the box's outcome";
    return true;
}

bool McpModelHost::StopServer(std::string& outStatus)
{
    return commandBar_.Model().StopServer(outStatus); // what "Stop server" calls
}

#endif // WITH_EDITOR
