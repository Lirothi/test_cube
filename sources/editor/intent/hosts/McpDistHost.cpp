#include "editor/intent/hosts/McpDistHost.h"
#if WITH_EDITOR

#include "editor/dist/DistBuildJob.h"

// Architecture plan R21.2: the bodies are EditorController::McpDistHost's, verbatim but for owner_.x_ -> x_.
McpDistHost::~McpDistHost() { editormcp::SetDistHost(nullptr); }

bool McpDistHost::Start(const dist::BuildRequest& request, std::string& outText)
{
    if (!dist::TheBuildJob().Start(request, outText)) { return false; }
    showBuildDistPanel_ = true;
    const dist::BuildStatus status = dist::TheBuildJob().Status();
    outText = nlohmann::json{ { "id", status.id }, { "mode", request.mode }, { "profile", request.profile }, { "started", true } }
                  .dump(); // a profile given as a path has backslashes
    return true;
}

std::string McpDistHost::Status(int id) { return dist::TheBuildJob().StatusJson(id); }

bool McpDistHost::Cancel(std::string& outText)
{
    if (!dist::TheBuildJob().Running())
    {
        outText = "no build is running";
        return false;
    }
    dist::TheBuildJob().Cancel();
    outText = "cancelled build #" + std::to_string(dist::TheBuildJob().Status().id);
    return true;
}

#endif // WITH_EDITOR
