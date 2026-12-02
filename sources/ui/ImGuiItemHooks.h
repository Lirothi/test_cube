#pragma once

#include "imgui.h"

struct ImRect;

// ImGui's test-engine hooks (IMGUI_ENABLE_TEST_ENGINE, third_party/imgui/imconfig.h), handed to whoever drives ImGui
// from outside: the editor MCP's `ui` tool (editor/intent/McpUiDriver.h). ImGui calls the item hooks only while its
// context's TestEngineHookItems is set -- the driver sets it for the frames it reads, so a frame nobody reads pays one
// branch per item; a build without the editor never sets it. Frame thread only.
namespace imguihooks
{
    struct Driver
    {
        // ImGuiLayer::BeginFrame, after the platform's input and before ImGui::NewFrame: input events queued here are
        // this frame's, and come after the real mouse's.
        void (*beforeNewFrame)() = nullptr;
        // ImGuiLayer::EndFrame, after everything drew and before ImGui::Render.
        void (*beforeRender)() = nullptr;
        // An item registered (its id and rectangle), and its label and status flags.
        void (*itemAdd)(ImGuiID id, const ImRect& bb) = nullptr;
        void (*itemInfo)(ImGuiID id, const char* label, int statusFlags) = nullptr;
    };

    void SetDriver(const Driver& driver);
    const Driver& GetDriver();
}
