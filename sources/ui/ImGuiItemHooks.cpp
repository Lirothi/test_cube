#include "ui/ImGuiItemHooks.h"

#include "imgui_internal.h"

namespace
{
    imguihooks::Driver g_driver;
}

void imguihooks::SetDriver(const Driver& driver)
{
    g_driver = driver;
}

const imguihooks::Driver& imguihooks::GetDriver()
{
    return g_driver;
}

// The four functions imgui_internal.h declares under IMGUI_ENABLE_TEST_ENGINE; every binary that links ImGui links these.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID id, const ImRect& bb, const ImGuiLastItemData*)
{
    if (g_driver.itemAdd)
    {
        g_driver.itemAdd(id, bb);
    }
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags flags)
{
    if (g_driver.itemInfo)
    {
        g_driver.itemInfo(id, label, static_cast<int>(flags));
    }
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...)
{
}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID)
{
    return nullptr;
}
