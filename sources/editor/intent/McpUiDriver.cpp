#include "editor/intent/McpUiDriver.h"
#if WITH_EDITOR

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/JsonField.h"
#include "core/logging/Log.h"
#include "ui/ImGuiItemHooks.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace mcpui
{
namespace
{
    using json = nlohmann::json;

    // A call that has not finished in this many frames is answered with an error (a window that never draws its item,
    // a hover held too long): the socket thread gives up after 30 s anyway, this frees the driver for the next call.
    constexpr int kMaxFrames = 900;

    struct Item
    {
        ImGuiID id = 0;
        ImRect rect;             // as registered (its nav rect)
        ImRect clipped;          // the part inside its window's clip rect: where the mouse goes
        std::string window;      // the ImGui window it was drawn in ("Content Browser/##assetView_1A2B3C4D" for a child)
        std::string rootWindow;  // that window's root
        std::string label;       // as the widget was given it ("Delete##asset"); empty = no label reported
        bool visible = false;    // inside its window's clip rect
        bool popup = false;      // drawn in a popup, a menu or a tooltip
        bool openable = false;   // a tree node or a header: its arrow toggles it
        bool checkable = false;  // a checkbox, a check-marked menu item, a selectable: `checked` says its state
        bool checked = false;
        bool vertical = true;    // laid out in a column (not a menu bar)
        float labelX = 0.0f;     // past the arrow an openable row starts with at its indent: where its label is
        ImGuiID seed = 0;        // the ID stack's top when it was added: what its label was hashed under (FindTargets)
    };

    struct Job
    {
        json arguments;
        std::promise<editormcp::ToolResult> done;
        std::atomic<bool> abandoned{ false };
    };

    enum class Phase { Find, Move, Press, Drag, Release, Settle, Hold, Wheel, KeyDown, KeyUp, Type, Report };

    struct Active
    {
        std::shared_ptr<Job> job;
        std::string action;      // items | click | hover | scroll | key | type | drag | drawlists | viewport
        Phase phase = Phase::Find;
        int frames = 0;
        Item target;
        ImVec2 at{};
        // R25.g: the viewport's click (`click` at a point) and `drag`: a point where no window is, not an item.
        bool viewport = false;
        ImVec2 from{};
        ImVec2 to{};
        int steps = 10;          // drag: frames the mouse takes from `from` to `to`, the button held
        int step = 0;
        ImGuiMouseButton button = ImGuiMouseButton_Left;
        int clicksLeft = 1;
        int moveTries = 0;
        int holdFrames = 0;
        float holdSeconds = 0.5f; // hover: a time as well as a count of frames (Hold)
        float heldSeconds = 0.0f;
        float wheel = -5.0f;     // scroll: the mouse wheel's notches, ImGui's sign (> 0 = up)
        bool park = true;
        bool focus = true;
        ImGuiKey key = ImGuiKey_None;
        ImGuiKeyChord mods = 0;
        std::string chord;
        std::string text;
    };

    std::mutex g_queueMutex;
    std::deque<std::shared_ptr<Job>> g_queue;
    std::atomic<bool> g_installed{ false };

    // Frame thread from here on.
    std::vector<Item> g_frameItems;   // what this frame registered, while it is read
    bool g_collecting = false;
    bool g_parkMouse = false;
    std::unique_ptr<Active> g_active;

    void OnItemAdd(ImGuiID id, const ImRect& bb)
    {
        if (!g_collecting || id == 0 || !GImGui)
        {
            return;
        }
        // ButtonBehavior registers an item ItemAdd already did: the same id twice in a row keeps one entry.
        if (!g_frameItems.empty() && g_frameItems.back().id == id)
        {
            g_frameItems.back().rect = bb;
            return;
        }
        Item item;
        item.id = id;
        item.rect = bb;
        item.clipped = bb;
        if (const ImGuiWindow* window = GImGui->CurrentWindow)
        {
            item.window = window->Name;
            const ImGuiWindow* root = window->RootWindow ? window->RootWindow : window;
            item.rootWindow = root->Name;
            item.visible = bb.Overlaps(window->ClipRect);
            item.clipped.ClipWith(window->ClipRect);
            item.popup = (root->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_ChildMenu)) != 0;
            item.vertical = window->DC.LayoutType == ImGuiLayoutType_Vertical;
            item.seed = window->IDStack.empty() ? window->ID : window->IDStack.back();
            // ItemAdd follows ItemSize: the cursor is back at the line's indent, where a tree node's arrow starts.
            const ImGuiStyle& style = GImGui->Style;
            item.labelX = window->DC.CursorPos.x + GImGui->FontSize + style.FramePadding.x * 3.0f + style.TouchExtraPadding.x + 2.0f;
        }
        g_frameItems.push_back(std::move(item));
    }

    void OnItemInfo(ImGuiID id, const char* label, int flags)
    {
        if (!g_collecting || !label)
        {
            return;
        }
        int looked = 0;
        for (auto it = g_frameItems.rbegin(); it != g_frameItems.rend() && looked < 8; ++it, ++looked)
        {
            if (it->id == id)
            {
                it->label = label;
                it->openable = (flags & ImGuiItemStatusFlags_Openable) != 0;
                it->checkable = (flags & ImGuiItemStatusFlags_Checkable) != 0;
                it->checked = (flags & ImGuiItemStatusFlags_Checked) != 0;
                return;
            }
        }
    }

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    // "Delete##asset" and "Delete Empty Folder###ContentBrowserDeleteFolder" read "Delete", "Delete Empty Folder".
    std::string VisiblePart(const std::string& label)
    {
        const size_t hashes = label.find("##");
        return hashes == std::string::npos ? label : label.substr(0, hashes);
    }

    // A window is named as a person reads it: "Level Editor" for "Level Editor *###LevelEditor" (its title, an unsaved
    // edit's " *" aside), or its ### id ("LevelEditor"), or the full name `items` reports.
    bool NameMatches(const std::string& name, const std::string& window)
    {
        if (name == window)
        {
            return true;
        }
        const size_t id = name.find("###");
        if (id != std::string::npos && name.compare(id + 3, std::string::npos, window) == 0)
        {
            return true;
        }
        std::string title = VisiblePart(name);
        if (title.size() >= 2 && title.compare(title.size() - 2, 2, " *") == 0)
        {
            title.resize(title.size() - 2);
        }
        return !title.empty() && title == window;
    }

    bool WindowMatches(const Item& item, const std::string& window)
    {
        if (window.empty())
        {
            return true;
        }
        if (window == "popup")
        {
            return item.popup;
        }
        if (NameMatches(item.window, window) || NameMatches(item.rootWindow, window))
        {
            return true;
        }
        // A child window ("Content Browser/##assetView_1A2B3C4D") under the one named by its full name.
        return item.window.rfind(window + "/", 0) == 0;
    }

    // Where a person clicks an item: its middle -- but an openable row on its label, past the arrow that toggles it. A
    // tree node's row spans its window, and in a narrow one (the Content Browser's Sources) the middle of a nested
    // folder's row is its arrow: the click opened the node instead of the folder.
    ImVec2 AimPoint(const Item& item)
    {
        ImVec2 at = item.clipped.GetCenter();
        if (item.openable && item.vertical && !item.popup && at.x < item.labelX)
        {
            at.x = std::min(item.labelX, item.clipped.Max.x - 1.0f);
        }
        return at;
    }

    json ItemJson(const Item& item)
    {
        json j = { { "label", item.label }, { "window", item.window },
            { "rect", { std::lround(item.rect.Min.x), std::lround(item.rect.Min.y), std::lround(item.rect.Max.x),
                        std::lround(item.rect.Max.y) } } };
        if (!item.visible)
        {
            j["visible"] = false;
        }
        if (item.checkable)
        {
            j["checked"] = item.checked; // a checkbox's state as drawn this frame (the RT debug view's, a menu's tick)
        }
        return j;
    }

    std::string LabelOf(ImGuiID id, const std::vector<Item>& items)
    {
        if (id == 0)
        {
            return "";
        }
        for (const Item& item : items)
        {
            if (item.id == id && !item.label.empty())
            {
                return item.label;
            }
        }
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "#%08X", id);
        return buffer;
    }

    // What the frame left open and under the mouse: the focused window, the window and item under the mouse, the item
    // being edited or held, the open popups.
    json FrameState(const std::vector<Item>& items)
    {
        const ImGuiContext& g = *GImGui;
        json popups = json::array();
        for (const ImGuiPopupData& popup : g.OpenPopupStack)
        {
            if (popup.Window)
            {
                popups.push_back(popup.Window->Name);
            }
        }
        return { { "focused", g.NavWindow ? g.NavWindow->Name : "" },
                 { "hoveredWindow", g.HoveredWindow ? g.HoveredWindow->Name : "" },
                 { "hovered", LabelOf(g.HoveredId, items) },
                 { "active", LabelOf(g.ActiveId, items) },
                 { "popups", popups } };
    }

    json ItemsAnswer(const json& arguments, const std::vector<Item>& items)
    {
        const std::string window = jsonfield::Get(arguments, "window", "");
        const std::string match = Lower(jsonfield::Get(arguments, "match", ""));
        const bool all = jsonfield::Get(arguments, "all", false);
        const int limit = std::clamp(jsonfield::Get(arguments, "limit", 300), 1, 3000);
        json list = json::array();
        json windows = json::array();
        int count = 0;
        for (const Item& item : items)
        {
            if (!WindowMatches(item, window))
            {
                continue;
            }
            if (std::find(windows.begin(), windows.end(), item.window) == windows.end())
            {
                windows.push_back(item.window);
            }
            if (!all && (item.label.empty() || !item.visible))
            {
                continue;
            }
            if (!match.empty() && Lower(item.label).find(match) == std::string::npos)
            {
                continue;
            }
            ++count;
            if (static_cast<int>(list.size()) < limit)
            {
                list.push_back(ItemJson(item));
            }
        }
        return { { "count", count }, { "items", list }, { "windows", windows }, { "state", FrameState(items) } };
    }

    // R25.g: `at`, `from`, `to` -- [x, y] in display pixels (ImGui's, the renderer's: get_camera's `display`).
    bool ReadPoint(const json& arguments, const char* key, ImVec2& out)
    {
        if (!arguments.is_object())
        {
            return false;
        }
        const auto it = arguments.find(key);
        if (it == arguments.end() || !it->is_array() || it->size() != 2 || !(*it)[0].is_number() || !(*it)[1].is_number())
        {
            return false;
        }
        out = ImVec2((*it)[0].get<float>(), (*it)[1].get<float>());
        return std::isfinite(out.x) && std::isfinite(out.y);
    }

    // R25.g: `drawlists` -- what the frame drew outside every window: the main viewport's background list (the
    // viewport's icons, gizmo, race labels) and foreground list (a drop target's frame). Counts and a checksum of the
    // vertices (position to 1/8 px, uv to 1/4096, colour), the indices and each command's count and clip rect: two
    // frames that drew the same shapes in the same places match. A texture's id (a descriptor this run) is left out.
    json DrawListJson(const ImDrawList* list)
    {
        std::uint64_t hash = 1469598103934665603ull; // FNV-1a
        const auto mix = [&hash](std::int64_t value)
        {
            for (int b = 0; b < 8; ++b)
            {
                hash ^= static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (b * 8));
                hash *= 1099511628211ull;
            }
        };
        for (const ImDrawVert& v : list->VtxBuffer)
        {
            mix(std::llround(v.pos.x * 8.0f));
            mix(std::llround(v.pos.y * 8.0f));
            mix(std::llround(v.uv.x * 4096.0f));
            mix(std::llround(v.uv.y * 4096.0f));
            mix(static_cast<std::int64_t>(v.col));
        }
        for (const ImDrawIdx index : list->IdxBuffer)
        {
            mix(static_cast<std::int64_t>(index));
        }
        for (const ImDrawCmd& command : list->CmdBuffer)
        {
            mix(static_cast<std::int64_t>(command.ElemCount));
            mix(std::llround(command.ClipRect.x));
            mix(std::llround(command.ClipRect.y));
            mix(std::llround(command.ClipRect.z));
            mix(std::llround(command.ClipRect.w));
        }
        char checksum[24];
        std::snprintf(checksum, sizeof(checksum), "%016llx", static_cast<unsigned long long>(hash));
        return { { "commands", list->CmdBuffer.Size }, { "vertices", list->VtxBuffer.Size },
                 { "indices", list->IdxBuffer.Size }, { "checksum", checksum } };
    }

    json DrawListsAnswer(const std::vector<Item>& items)
    {
        return { { "background", DrawListJson(ImGui::GetBackgroundDrawList()) },
                 { "foreground", DrawListJson(ImGui::GetForegroundDrawList()) }, { "state", FrameState(items) } };
    }

    // R25.g: the window ImGui's own hit test finds at a point (a panel, a docked window, the dockspace's frame -- its
    // hole over the central node lets the view through); "" = the 3D view, where a press is the viewport's.
    std::string WindowAt(const ImVec2& point)
    {
        ImGuiWindow* window = nullptr;
        ImGui::FindHoveredWindowEx(point, true, &window, nullptr);
        return window != nullptr ? window->Name : "";
    }

    // R25.g: `viewport` -- where the 3D view takes a click. The display probed at the middle of each cell of a `step`-px
    // grid (8..64, 16), `free` = the largest rectangle of cells no window covers (each row a histogram of how many free
    // cells stand above it, its largest rectangle by a stack), `freeShare` its part of the display, `covers` the
    // windows met; for each of `points`, the window under it. A camera that puts its targets inside `free` can click them.
    json ViewportAnswer(const json& arguments, const std::vector<Item>& items)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const int step = std::clamp(jsonfield::Get(arguments, "step", 16), 8, 64);
        const int columns = std::max(1, static_cast<int>(display.x) / step);
        const int rows = std::max(1, static_cast<int>(display.y) / step);
        std::vector<int> above(static_cast<std::size_t>(columns), 0);
        std::vector<int> stack;
        int bestArea = 0;
        int best[4] = { 0, 0, 0, 0 }; // cells: x0, y0, x1, y1 (the last two past the end)
        json covers = json::array();
        for (int row = 0; row < rows; ++row)
        {
            for (int column = 0; column < columns; ++column)
            {
                const std::string window = WindowAt(ImVec2((column + 0.5f) * step, (row + 0.5f) * step));
                above[static_cast<std::size_t>(column)] = window.empty() ? above[static_cast<std::size_t>(column)] + 1 : 0;
                if (!window.empty() && std::find(covers.begin(), covers.end(), window) == covers.end())
                {
                    covers.push_back(window);
                }
            }
            stack.clear();
            for (int column = 0; column <= columns; ++column)
            {
                const int height = column < columns ? above[static_cast<std::size_t>(column)] : 0;
                while (!stack.empty() && above[static_cast<std::size_t>(stack.back())] >= height)
                {
                    const int top = above[static_cast<std::size_t>(stack.back())];
                    stack.pop_back();
                    const int left = stack.empty() ? 0 : stack.back() + 1;
                    if (top * (column - left) > bestArea)
                    {
                        bestArea = top * (column - left);
                        best[0] = left;
                        best[1] = row - top + 1;
                        best[2] = column;
                        best[3] = row + 1;
                    }
                }
                stack.push_back(column);
            }
        }
        json answer = { { "display", { std::lround(display.x), std::lround(display.y) } }, { "step", step },
                        { "free", bestArea > 0 ? json { best[0] * step, best[1] * step, best[2] * step, best[3] * step }
                                               : json(nullptr) },
                        { "freeShare", static_cast<double>(bestArea) / (static_cast<double>(columns) * rows) },
                        { "covers", covers } };
        if (arguments.is_object() && arguments.contains("points") && arguments["points"].is_array())
        {
            json under = json::array();
            for (const json& point : arguments["points"])
            {
                ImVec2 at;
                if (ReadPoint({ { "at", point } }, "at", at))
                {
                    under.push_back({ { "at", point }, { "window", WindowAt(at) } });
                }
            }
            answer["points"] = under;
        }
        answer["state"] = FrameState(items);
        return answer;
    }

    std::vector<const Item*> FindTargets(const std::vector<Item>& items, const json& arguments)
    {
        const std::string label = jsonfield::Get(arguments, "label", "");
        const std::string window = jsonfield::Get(arguments, "window", "");
        std::vector<const Item*> found;
        for (const Item& item : items)
        {
            if (!WindowMatches(item, window))
            {
                continue;
            }
            const bool named = !item.label.empty() && (item.label == label || VisiblePart(item.label) == label);
            // ImGui's BeginCombo reports no label (it calls no IMGUI_TEST_ENGINE_ITEM_INFO): an unlabelled item is found
            // by the id its label makes where it was drawn -- GetID(label) under the ID stack's top then.
            const bool hashed = item.label.empty() && item.seed != 0 && ImHashStr(label.c_str(), 0, item.seed) == item.id;
            if (named || hashed)
            {
                found.push_back(&item);
            }
        }
        return found;
    }

    // "ctrl+shift+s", "escape", "f2", "delete": ImGui's key and modifiers; ImGuiKey_None = not a key this knows.
    ImGuiKey KeyByName(const std::string& name)
    {
        if (name.size() == 1 && name[0] >= 'a' && name[0] <= 'z')
        {
            return static_cast<ImGuiKey>(ImGuiKey_A + (name[0] - 'a'));
        }
        if (name.size() == 1 && name[0] >= '0' && name[0] <= '9')
        {
            return static_cast<ImGuiKey>(ImGuiKey_0 + (name[0] - '0'));
        }
        if (name.size() >= 2 && name[0] == 'f' && std::all_of(name.begin() + 1, name.end(), [](char c) { return c >= '0' && c <= '9'; }))
        {
            const int n = std::atoi(name.c_str() + 1);
            if (n >= 1 && n <= 12)
            {
                return static_cast<ImGuiKey>(ImGuiKey_F1 + (n - 1));
            }
        }
        static const std::pair<const char*, ImGuiKey> kNamed[] = {
            { "escape", ImGuiKey_Escape }, { "esc", ImGuiKey_Escape }, { "enter", ImGuiKey_Enter }, { "return", ImGuiKey_Enter },
            { "tab", ImGuiKey_Tab }, { "space", ImGuiKey_Space }, { "delete", ImGuiKey_Delete }, { "del", ImGuiKey_Delete },
            { "backspace", ImGuiKey_Backspace }, { "insert", ImGuiKey_Insert }, { "up", ImGuiKey_UpArrow },
            { "down", ImGuiKey_DownArrow }, { "left", ImGuiKey_LeftArrow }, { "right", ImGuiKey_RightArrow },
            { "home", ImGuiKey_Home }, { "end", ImGuiKey_End }, { "pageup", ImGuiKey_PageUp }, { "pagedown", ImGuiKey_PageDown },
        };
        for (const auto& [keyName, key] : kNamed)
        {
            if (name == keyName)
            {
                return key;
            }
        }
        return ImGuiKey_None;
    }

    bool ParseChord(const std::string& chord, ImGuiKey& key, ImGuiKeyChord& mods)
    {
        key = ImGuiKey_None;
        mods = 0;
        std::string rest = Lower(chord);
        while (!rest.empty())
        {
            const size_t plus = rest.find('+', 1);
            const std::string part = rest.substr(0, plus);
            rest = plus == std::string::npos ? "" : rest.substr(plus + 1);
            if (part == "ctrl" || part == "control") { mods |= ImGuiMod_Ctrl; }
            else if (part == "shift") { mods |= ImGuiMod_Shift; }
            else if (part == "alt") { mods |= ImGuiMod_Alt; }
            else if (part == "super" || part == "win") { mods |= ImGuiMod_Super; }
            else if (key == ImGuiKey_None) { key = KeyByName(part); if (key == ImGuiKey_None) { return false; } }
            else { return false; }
        }
        return key != ImGuiKey_None;
    }

    // A click's held modifiers: "ctrl", "shift", "alt", "super" joined by + ("ctrl+shift"); "" = none.
    bool ParseMods(const std::string& text, ImGuiKeyChord& mods)
    {
        mods = 0;
        std::string rest = Lower(text);
        while (!rest.empty())
        {
            const size_t plus = rest.find('+');
            const std::string part = rest.substr(0, plus);
            rest = plus == std::string::npos ? "" : rest.substr(plus + 1);
            if (part == "ctrl" || part == "control") { mods |= ImGuiMod_Ctrl; }
            else if (part == "shift") { mods |= ImGuiMod_Shift; }
            else if (part == "alt") { mods |= ImGuiMod_Alt; }
            else if (part == "super" || part == "win") { mods |= ImGuiMod_Super; }
            else { return false; }
        }
        return true;
    }

    void AddMods(ImGuiIO& io, ImGuiKeyChord mods, bool down)
    {
        for (const ImGuiKey mod : { ImGuiMod_Ctrl, ImGuiMod_Shift, ImGuiMod_Alt, ImGuiMod_Super })
        {
            if (mods & mod)
            {
                io.AddKeyEvent(mod, down);
            }
        }
    }

    void Finish(json answer, bool isError)
    {
        if (!g_active)
        {
            return;
        }
        editormcp::ToolResult result;
        result.text = answer.dump();
        result.isError = isError;
        g_parkMouse = g_active->park || isError;
        LOG_INFO(logging::LogCategory::Editor, "MCP ui {}: {}{}", g_active->action, isError ? "refused -- " : "",
            result.text.substr(0, 300));
        g_active->job->done.set_value(std::move(result));
        g_active.reset();
    }

    void Start(std::shared_ptr<Job> job)
    {
        g_active = std::make_unique<Active>();
        Active& a = *g_active;
        a.job = std::move(job);
        const json& arguments = a.job->arguments;
        a.action = jsonfield::Get(arguments, "action", "");
        a.park = jsonfield::Get(arguments, "park", true);
        a.focus = jsonfield::Get(arguments, "focus", true);
        if (a.action == "drawlists" || a.action == "viewport")
        {
            a.phase = Phase::Find;
            return;
        }
        // R25.g: the viewport's click -- `click` at a point, not an item -- and `drag`: the 3D view is no ImGui item, and
        // what a person does there (a pick, an icon, a gizmo's handle) had no road but a person's mouse.
        if ((a.action == "click" && arguments.is_object() && arguments.contains("at")) || a.action == "drag")
        {
            const bool drag = a.action == "drag";
            if (!jsonfield::Get(arguments, "label", "").empty())
            {
                Finish({ { "error", drag ? "drag takes `from` and `to`, points of the viewport, not a `label`"
                                         : "click takes `label` (an item) or `at` (a point of the viewport), not both" } },
                    true);
                return;
            }
            if (drag ? !ReadPoint(arguments, "from", a.from) || !ReadPoint(arguments, "to", a.to)
                     : !ReadPoint(arguments, "at", a.from))
            {
                Finish({ { "error", drag ? "drag needs `from` and `to`, each [x, y] in display pixels"
                                         : "`at` is [x, y] in display pixels" } }, true);
                return;
            }
            a.viewport = true;
            a.at = a.from;
            const std::string button = jsonfield::Get(arguments, "button", "left");
            a.button = button == "right" ? ImGuiMouseButton_Right : button == "middle" ? ImGuiMouseButton_Middle : ImGuiMouseButton_Left;
            a.clicksLeft = !drag && jsonfield::Get(arguments, "double", false) ? 2 : 1;
            a.steps = std::clamp(jsonfield::Get(arguments, "steps", 10), 1, 300);
            a.chord = jsonfield::Get(arguments, "mods", "");
            if (!ParseMods(a.chord, a.mods))
            {
                Finish({ { "error", "`mods` is not a set of modifiers this knows: \"" + a.chord +
                                    "\" (ctrl, shift, alt, super, joined by +)" } }, true);
                return;
            }
            a.phase = Phase::Move;
            return;
        }
        if (a.action == "items" || a.action == "click" || a.action == "hover" || a.action == "scroll")
        {
            if (a.action != "items" && jsonfield::Get(arguments, "label", "").empty())
            {
                Finish({ { "error", a.action + " needs `label`: the item's text (the part before ## is enough)" } }, true);
                return;
            }
            const std::string button = jsonfield::Get(arguments, "button", "left");
            a.button = button == "right" ? ImGuiMouseButton_Right : button == "middle" ? ImGuiMouseButton_Middle : ImGuiMouseButton_Left;
            a.clicksLeft = jsonfield::Get(arguments, "double", false) ? 2 : 1;
            a.holdFrames = std::clamp(jsonfield::Get(arguments, "frames", 40), 1, kMaxFrames - 60);
            a.holdSeconds = std::clamp(static_cast<float>(jsonfield::Get(arguments, "seconds", 0.5)), 0.0f, 10.0f);
            a.wheel = std::clamp(static_cast<float>(jsonfield::Get(arguments, "wheel", -5.0)), -200.0f, 200.0f);
            a.chord = jsonfield::Get(arguments, "mods", "");
            if (!a.chord.empty() && a.action != "click")
            {
                Finish({ { "error", "`mods` is held through a click only (ctrl+click a slider to type into it)" } }, true);
                return;
            }
            if (!ParseMods(a.chord, a.mods))
            {
                Finish({ { "error", "`mods` is not a set of modifiers this knows: \"" + a.chord +
                                    "\" (ctrl, shift, alt, super, joined by +)" } }, true);
                return;
            }
            a.phase = Phase::Find;
        }
        else if (a.action == "key")
        {
            a.chord = jsonfield::Get(arguments, "keys", "");
            if (!ParseChord(a.chord, a.key, a.mods))
            {
                Finish({ { "error", "`keys` is not a chord this knows: \"" + a.chord + "\" (ctrl/shift/alt + a letter, a digit, "
                                    "f1-f12, escape, enter, tab, space, delete, backspace, insert, arrows, home, end, pageup, pagedown)" } },
                    true);
                return;
            }
            a.phase = Phase::KeyDown;
        }
        else if (a.action == "type")
        {
            a.text = jsonfield::Get(arguments, "text", "");
            if (a.text.empty())
            {
                Finish({ { "error", "type needs `text`" } }, true);
                return;
            }
            a.phase = Phase::Type;
        }
        else
        {
            Finish({ { "error", "unknown action \"" + a.action + "\": items, click, hover, scroll, key, type, drag, "
                                "drawlists or viewport" } }, true);
        }
    }
} // namespace

void Install()
{
    if (g_installed.exchange(true))
    {
        return;
    }
    imguihooks::Driver driver;
    driver.beforeNewFrame = &BeforeNewFrame;
    driver.beforeRender = &BeforeRender;
    driver.itemAdd = &OnItemAdd;
    driver.itemInfo = &OnItemInfo;
    imguihooks::SetDriver(driver);
}

bool Installed()
{
    return g_installed.load();
}

std::future<editormcp::ToolResult> Submit(const nlohmann::json& arguments)
{
    auto job = std::make_shared<Job>();
    job->arguments = arguments;
    std::future<editormcp::ToolResult> future = job->done.get_future();
    std::lock_guard<std::mutex> lock(g_queueMutex);
    g_queue.push_back(std::move(job));
    return future;
}

editormcp::ToolResult Run(const nlohmann::json& arguments)
{
    if (!Installed())
    {
        return { "ui drives the editor's ImGui frames, and this editor has not hooked them (the Level Editor never drew)", "", true };
    }
    auto job = std::make_shared<Job>();
    job->arguments = arguments;
    std::future<editormcp::ToolResult> future = job->done.get_future();
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_queue.push_back(job);
    }
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
    {
        job->abandoned = true;
        return { "ui: the editor drew no frame for this call within 30 s -- it was withdrawn, unless it had started", "", true };
    }
    return future.get();
}

void BeforeNewFrame()
{
    if (!GImGui)
    {
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (g_parkMouse)
    {
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        g_parkMouse = false;
    }
    while (!g_active)
    {
        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lock(g_queueMutex);
            if (g_queue.empty())
            {
                break;
            }
            job = std::move(g_queue.front());
            g_queue.pop_front();
        }
        if (!job->abandoned)
        {
            Start(std::move(job)); // a refusal finishes at once: the next call may start this frame
        }
    }
    g_frameItems.clear();
    g_collecting = false;
    if (g_active)
    {
        Active& a = *g_active;
        ++a.frames;
        switch (a.phase)
        {
        case Phase::Find:
        case Phase::Report:
            g_collecting = true;
            break;
        case Phase::Move:
        case Phase::Settle:
        case Phase::Hold:
            io.AddMousePosEvent(a.at.x, a.at.y);
            g_collecting = true;
            break;
        case Phase::Press:
            // A click's modifiers go down after the move and before the button, all in this frame (ImGui's queue holds
            // a move behind a key change, not a button behind one): a slider reads io.KeyCtrl on the press. They come up
            // after the last release, which the queue lets go the frame after (Settle).
            io.AddMousePosEvent(a.at.x, a.at.y);
            AddMods(io, a.mods, true);
            io.AddMouseButtonEvent(a.button, true);
            break;
        case Phase::Drag: // R25.g: a straight line from `from` to `to`, a step a frame, the button held
        {
            const float t = static_cast<float>(a.step + 1) / static_cast<float>(a.steps);
            io.AddMousePosEvent(a.from.x + (a.to.x - a.from.x) * t, a.from.y + (a.to.y - a.from.y) * t);
            break;
        }
        case Phase::Release:
            io.AddMousePosEvent(a.at.x, a.at.y);
            io.AddMouseButtonEvent(a.button, false);
            if (a.clicksLeft <= 1)
            {
                AddMods(io, a.mods, false);
            }
            break;
        case Phase::Wheel: // ImGui may hold a wheel behind a move in the same frame: Settle gives it the next one
            io.AddMousePosEvent(a.at.x, a.at.y);
            io.AddMouseWheelEvent(0.0f, a.wheel);
            break;
        case Phase::KeyDown:
            AddMods(io, a.mods, true);
            io.AddKeyEvent(a.key, true);
            break;
        case Phase::KeyUp:
            io.AddKeyEvent(a.key, false);
            AddMods(io, a.mods, false);
            break;
        case Phase::Type:
            io.AddInputCharactersUTF8(a.text.c_str());
            break;
        }
    }
    GImGui->TestEngineHookItems = g_collecting;
}

void BeforeRender()
{
    if (!GImGui)
    {
        return;
    }
    GImGui->TestEngineHookItems = false;
    g_collecting = false;
    if (!g_active)
    {
        return;
    }
    Active& a = *g_active;
    if (a.frames > kMaxFrames)
    {
        Finish({ { "error", "the call ran " + std::to_string(a.frames) + " frames without finishing" } }, true);
        return;
    }
    const json& arguments = a.job->arguments;
    switch (a.phase)
    {
    case Phase::Find:
    {
        if (a.action == "items")
        {
            Finish(ItemsAnswer(arguments, g_frameItems), false);
            return;
        }
        if (a.action == "drawlists")
        {
            Finish(DrawListsAnswer(g_frameItems), false);
            return;
        }
        if (a.action == "viewport")
        {
            Finish(ViewportAnswer(arguments, g_frameItems), false);
            return;
        }
        const std::vector<const Item*> found = FindTargets(g_frameItems, arguments);
        const int index = jsonfield::Get(arguments, "index", -1);
        if (found.empty())
        {
            json answer = ItemsAnswer(arguments, g_frameItems);
            answer["error"] = "no item labelled \"" + jsonfield::Get(arguments, "label", "") +
                "\" was drawn in that window this frame (a docked window behind another tab draws nothing: click its tab "
                "first); `items` lists what was";
            Finish(std::move(answer), true);
            return;
        }
        if (found.size() > 1 && (index < 0 || index >= static_cast<int>(found.size())))
        {
            json matches = json::array();
            for (const Item* item : found)
            {
                matches.push_back(ItemJson(*item));
            }
            Finish({ { "error", std::to_string(found.size()) + " items carry that label: name the window, or pass `index`" },
                     { "matches", matches } }, true);
            return;
        }
        a.target = *found[found.size() > 1 ? static_cast<size_t>(index) : 0];
        if (a.target.label.empty())
        {
            a.target.label = jsonfield::Get(arguments, "label", ""); // found by its label's id: the answer names it so
        }
        if (!a.target.visible)
        {
            Finish({ { "error", "the item is outside its window's visible area (scrolled away or clipped)" },
                     { "target", ItemJson(a.target) } }, true);
            return;
        }
        a.at = AimPoint(a.target);
        if (a.focus && !a.target.popup)
        {
            if (ImGuiWindow* window = ImGui::FindWindowByName(a.target.window.c_str()))
            {
                ImGui::FocusWindow(window);
            }
        }
        a.phase = Phase::Move;
        return;
    }
    case Phase::Move:
    {
        if (a.viewport)
        {
            // R25.g: a point of the viewport is one no window covers -- a window there would take the press.
            if (GImGui->HoveredWindow != nullptr)
            {
                Finish({ { "error", std::string("an ImGui window is under that point, not the viewport -- it would take the "
                                                "press; nothing was pressed (`viewport` answers where the view is free): ") +
                                    GImGui->HoveredWindow->Name },
                         { "at", { std::lround(a.at.x), std::lround(a.at.y) } }, { "underMouse", FrameState(g_frameItems) } },
                    true);
                return;
            }
            a.phase = Phase::Press;
            return;
        }
        // The item where it is now: a focused window can come to the front, a layout can move by a frame.
        for (const Item& item : g_frameItems)
        {
            if (item.id == a.target.id)
            {
                a.target.rect = item.rect;
                a.target.clipped = item.clipped;
                a.target.visible = item.visible;
                a.target.labelX = item.labelX;
            }
        }
        const ImVec2 aim = AimPoint(a.target);
        if ((std::fabs(aim.x - a.at.x) > 0.5f || std::fabs(aim.y - a.at.y) > 0.5f) && a.moveTries < 4)
        {
            a.at = aim;
            ++a.moveTries;
            return;
        }
        if (GImGui->HoveredId != a.target.id)
        {
            Finish({ { "error", "the item is not what is under the mouse -- something covers it, or it does not take the "
                                "mouse; nothing was pressed" },
                     { "target", ItemJson(a.target) }, { "at", { std::lround(a.at.x), std::lround(a.at.y) } },
                     { "underMouse", FrameState(g_frameItems) } }, true);
            return;
        }
        a.phase = a.action == "hover" ? Phase::Hold : a.action == "scroll" ? Phase::Wheel : Phase::Press;
        return;
    }
    case Phase::Press:
        a.phase = a.action == "drag" ? Phase::Drag : Phase::Release;
        return;
    case Phase::Drag:
        if (++a.step >= a.steps)
        {
            a.at = a.to; // the release is where the line ends
            a.phase = Phase::Release;
        }
        return;
    case Phase::Release:
        a.phase = --a.clicksLeft > 0 ? Phase::Press : Phase::Settle;
        return;
    case Phase::Settle: // the frame after the release: what the click opened is drawn now
        a.phase = Phase::Report;
        return;
    case Phase::Hold:
    {
        // A person rests the mouse for a time, not for a count of frames: ImGui opens a sibling's submenu on hover after
        // 0.30 s of stillness and shows a delayed tooltip after 0.40 s -- 40 frames are less above 133 fps (in the editor
        // Create > Zone never opened while Camera's was open, 12-03). Both bounds hold; a call near kMaxFrames ends with
        // what it held.
        a.heldSeconds += GImGui->IO.DeltaTime;
        const bool cut = a.frames >= kMaxFrames - 30;
        if ((--a.holdFrames > 0 || a.heldSeconds < a.holdSeconds) && !cut)
        {
            return;
        }
        json answer = { { "hovered", a.target.label }, { "window", a.target.window },
                        { "at", { std::lround(a.at.x), std::lround(a.at.y) } }, { "state", FrameState(g_frameItems) } };
        if (a.heldSeconds < a.holdSeconds)
        {
            char held[160];
            std::snprintf(held, sizeof(held), "held %.2f s of the %.2f s asked: a call ends within %d frames",
                a.heldSeconds, a.holdSeconds, kMaxFrames);
            answer["heldShort"] = held;
        }
        Finish(std::move(answer), false);
        return;
    }
    case Phase::Wheel:
        a.phase = Phase::Settle;
        return;
    case Phase::KeyDown:
        a.phase = Phase::KeyUp;
        return;
    case Phase::KeyUp:
    case Phase::Type:
        a.phase = Phase::Report;
        return;
    case Phase::Report:
    {
        json answer = { { "state", FrameState(g_frameItems) } };
        if (a.viewport)
        {
            // R25.g: what the press reached is the viewport's to tell -- a pick lands a frame or two later (query).
            if (a.action == "drag")
            {
                answer["dragged"] = { { "from", { std::lround(a.from.x), std::lround(a.from.y) } },
                                      { "to", { std::lround(a.to.x), std::lround(a.to.y) } }, { "steps", a.steps } };
            }
            else
            {
                answer["clickedAt"] = { std::lround(a.from.x), std::lround(a.from.y) };
            }
            if (!a.chord.empty())
            {
                answer["mods"] = a.chord;
            }
        }
        else if (a.action == "click")
        {
            answer["clicked"] = a.target.label;
            if (!a.chord.empty())
            {
                answer["mods"] = a.chord;
            }
            answer["window"] = a.target.window;
            answer["at"] = { std::lround(a.at.x), std::lround(a.at.y) };
            json popupItems = json::array();
            for (const Item& item : g_frameItems)
            {
                if (item.popup && item.visible && !item.label.empty() && popupItems.size() < 80)
                {
                    popupItems.push_back(item.label);
                }
            }
            answer["popupItems"] = popupItems;
        }
        else if (a.action == "scroll")
        {
            // What the scrolled window shows now: the labelled items in its visible part, in drawing order.
            json visibleItems = json::array();
            for (const Item& item : g_frameItems)
            {
                if (item.window == a.target.window && item.visible && !item.label.empty() && visibleItems.size() < 80)
                {
                    visibleItems.push_back(item.label);
                }
            }
            answer["scrolled"] = a.target.label;
            answer["window"] = a.target.window;
            answer["wheel"] = a.wheel;
            answer["visibleItems"] = visibleItems;
        }
        else if (a.action == "key")
        {
            answer["pressed"] = a.chord;
        }
        else
        {
            answer["typed"] = a.text;
        }
        Finish(std::move(answer), false);
        return;
    }
    }
}
} // namespace mcpui

#endif // WITH_EDITOR
