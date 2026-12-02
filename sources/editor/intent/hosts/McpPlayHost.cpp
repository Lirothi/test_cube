#include "editor/intent/hosts/McpPlayHost.h"
#if WITH_EDITOR

// Architecture plan R21.2: EditorController::McpPlayHost's bodies; the request itself is the editor's (its callback).
McpPlayHost::~McpPlayHost() { editormcp::SetPlayHost(nullptr); }

bool McpPlayHost::Playing() const { return playing_; }

void McpPlayHost::Request(bool play, bool fromCamera)
{
    requestPlay_(play, fromCamera);
}

#endif // WITH_EDITOR
