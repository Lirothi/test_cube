#pragma once
#if WITH_EDITOR

#include <string>

#include "editor/intent/EditorMcpServer.h" // editormcp::ModelHost

class CommandBarPanel;

// model: the Command Bar's local model for a script (architecture plan R17.5). A phrase and a Run wait here for the
// frame's harness step, where the box gets this frame's action context -- the road --chat takes; Stop is the
// panel's button, at once.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- the Command Bar and
// whether the model's warmup went out -- comes through the constructor.
class McpModelHost final : public editormcp::ModelHost
{
public:
    McpModelHost(CommandBarPanel& commandBar, const bool& modelWarmed) : commandBar_(commandBar), modelWarmed_(modelWarmed) {}
    ~McpModelHost() override;
    Status Describe() const override;
    void Ask(const std::string& phrase) override { pendingPhrase = phrase; }
    bool RunPreview(std::string& outStatus) override;
    bool StopServer(std::string& outStatus) override;
    std::string pendingPhrase; // handed to the box once the model is warm and idle
    bool pendingRun = false;

private:
    CommandBarPanel& commandBar_;
    const bool& modelWarmed_;
};

#endif // WITH_EDITOR
