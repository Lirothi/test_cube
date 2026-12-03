#pragma once
#if WITH_EDITOR

#include <future>

#include "editor/intent/EditorMcpServer.h" // editormcp::ToolResult, nlohmann::json

// MCP's `ui` tool (architecture plan R21.3): the editor's ImGui driven as a person drives it -- by an item's label,
// with the mouse and the keyboard, one ImGui frame at a time. ImGui reads the real cursor and the MCP server presses no
// keys, so a menu, a context menu, a modal or a hotkey had no check but a person; this is that person.
//
// What it sees: ImGui's test-engine hooks (ui/ImGuiItemHooks.h) report every item a frame registers -- its id, its
// rectangle, the window it is in and, for items with text (buttons, menu items, selectables, tree nodes, tabs,
// checkboxes, inputs), its label. Plain text is not an item. It listens only for the frames a call reads.
//
// What it does: input events (io.AddMousePosEvent / AddMouseButtonEvent / AddKeyEvent / AddInputCharactersUTF8) queued
// after the platform's own and before ImGui::NewFrame, so for that frame they win over the real mouse. Before it presses
// a button it checks that the item it found is the one under the mouse -- a window over it is a refusal, never a click
// on whatever covers it. Afterwards the mouse leaves the window (unless asked to stay), so nothing stays hovered.
// R25.g: the 3D view, which is no item -- a click at a point and a drag from one point to another where no window is
// (a pick, an icon, a gizmo's handle) -- and `drawlists`, what the frame drew outside every window.
namespace mcpui
{
    // The editor, every frame it serves MCP (cheap after the first): ImGuiLayer's frame hooks and ImGui's item hooks.
    void Install();
    bool Installed();

    // The socket thread: queue a call and wait for it (30 s; a frame loop that stopped is an error, the call withdrawn).
    editormcp::ToolResult Run(const nlohmann::json& arguments);

    // A gate's road (inspector_regression): queue a call; the gate runs the frames itself, calling the two below around
    // its ImGui::NewFrame / ImGui::Render, until the future is ready.
    std::future<editormcp::ToolResult> Submit(const nlohmann::json& arguments);
    void BeforeNewFrame();
    void BeforeRender();
}

#endif // WITH_EDITOR
