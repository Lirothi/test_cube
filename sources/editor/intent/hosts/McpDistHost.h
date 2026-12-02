#pragma once
#if WITH_EDITOR

#include <string>

#include "editor/intent/EditorMcpServer.h" // editormcp::DistHost

// build_dist / build_dist_status: the Build Distribution window's job; a start opens the window, where it shows.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- the flag that shows
// the window -- comes through the constructor.
class McpDistHost final : public editormcp::DistHost
{
public:
    explicit McpDistHost(bool& showBuildDistPanel) : showBuildDistPanel_(showBuildDistPanel) {}
    ~McpDistHost() override;
    bool Start(const dist::BuildRequest& request, std::string& outText) override;
    std::string Status(int id) override;
    bool Cancel(std::string& outText) override;

private:
    bool& showBuildDistPanel_;
};

#endif // WITH_EDITOR
