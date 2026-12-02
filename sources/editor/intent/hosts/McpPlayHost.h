#pragma once
#if WITH_EDITOR

#include <functional>
#include <utility>

#include "editor/intent/EditorMcpServer.h" // editormcp::PlayHost

// play / stop: the session's own host for MCP. Registered next to the import host every frame.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- whether Play runs, and
// the editor's play request it fills -- comes through the constructor.
class McpPlayHost final : public editormcp::PlayHost
{
public:
    using RequestPlay = std::function<void(bool play, bool fromCamera)>;
    McpPlayHost(const bool& playing, RequestPlay requestPlay) : playing_(playing), requestPlay_(std::move(requestPlay)) {}
    ~McpPlayHost() override;
    bool Playing() const override;
    void Request(bool play, bool fromCamera) override;

private:
    const bool& playing_;
    RequestPlay requestPlay_;
};

#endif // WITH_EDITOR
