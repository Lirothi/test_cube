#include "app/settings/SettingContext.h"
#include "core/settings/SettingsRegistry.h"
#include "rendering/lighting/LightGrid.h"
#include "rendering/lighting/LightGridSettings.h"
#include "rendering/lighting/WorldLightGrid.h"

#include <cstdint>

// --set / --sweep / MCP set_settings names lights.* -- the light grid (docs/light_grid_plan.md §3 "Ручки", step L1;
// rendering/lighting/LightGridSettings.h). Every row transient: an A/B and a debug view, not the player's graphics.
// `light.*` (no s) are the sky's (SkySettingRows.cpp).
namespace settings
{
namespace
{
const SettingDesc kLightRows[] = {
    // The screen grid is built (default 1; 0: no pass, its readers walk every lamp through the one-cell grid).
    TC_SETTING("lights.grid", Bool, SettingTransient,
               [](SettingContext&, float value) { lightgrid::g_enabled_game = value != 0.0f; return true; },
               [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_enabled_game); return true; }),
    // A cell's side in render pixels (UE r.Forward.LightGridPixelSize).
    TC_SETTING_RANGE("lights.gridPixels", Int, SettingTransient, static_cast<float>(LightGrid::kMinPixels),
                     static_cast<float>(LightGrid::kMaxPixels),
                     [](SettingContext&, float value) { lightgrid::g_pixels_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_pixels_game); return true; }),
    // The slices in depth (UE r.Forward.LightGridSizeZ).
    TC_SETTING_RANGE("lights.gridZ", Int, SettingTransient, static_cast<float>(LightGrid::kMinSlices),
                     static_cast<float>(LightGrid::kMaxSlices),
                     [](SettingContext&, float value) { lightgrid::g_slices_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_slices_game); return true; }),
    // The list's entries a cell on average (UE r.Forward.MaxCulledLightsPerCell); a cell past it walks every lamp.
    TC_SETTING_RANGE("lights.gridBudget", Int, SettingTransient, static_cast<float>(LightGrid::kMinBudget),
                     static_cast<float>(LightGrid::kMaxBudget),
                     [](SettingContext&, float value) { lightgrid::g_budget_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_budget_game); return true; }),
    // The heat map (UE r.Forward.LightGridDebug): 1 the pixel's cell at its depth, 2 its column's most crowded cell.
    TC_SETTING_RANGE("lights.gridDebug", Int, SettingTransient, 0.0f, 2.0f,
                     [](SettingContext&, float value) { lightgrid::g_debugView_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_debugView_game); return true; }),
    // The verify pass: every pixel's lamps at six depths looked up in its cell (get_readouts lightGrid.verifyMisses);
    // with the world grid (L8) also every ray hit's, by its consumer (rt, glass, gi).
    TC_SETTING("lights.gridVerify", Bool, SettingTransient,
               [](SettingContext&, float value) { lightgrid::g_verify_game = value != 0.0f; return true; },
               [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_verify_game); return true; }),
    // L8: the world grid for the ray hits (default 1; 0: not built, the hits walk every lamp).
    TC_SETTING("lights.worldGrid", Bool, SettingTransient,
               [](SettingContext&, float value) { lightgrid::g_worldEnabled_game = value != 0.0f; return true; },
               [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_worldEnabled_game); return true; }),
    // A world cell's side at least (m).
    TC_SETTING_RANGE("lights.worldGridMinCell", Float, SettingTransient, WorldLightGrid::kMinCellLow,
                     WorldLightGrid::kMinCellHigh,
                     [](SettingContext&, float value) { lightgrid::g_worldMinCell_game = value; return true; },
                     [](SettingContext&, float& out) { out = lightgrid::g_worldMinCell_game; return true; }),
    // World cells a side at most.
    TC_SETTING_RANGE("lights.worldGridRes", Int, SettingTransient, static_cast<float>(WorldLightGrid::kMinRes),
                     static_cast<float>(WorldLightGrid::kMaxRes),
                     [](SettingContext&, float value) { lightgrid::g_worldRes_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_worldRes_game); return true; }),
    // The world list's ceiling (entries): past it the cell doubles, a Warning.
    TC_SETTING_RANGE("lights.worldGridMaxEntries", Int, SettingTransient, static_cast<float>(WorldLightGrid::kMinMaxEntries),
                     static_cast<float>(WorldLightGrid::kMaxMaxEntries),
                     [](SettingContext&, float value) { lightgrid::g_worldMaxEntries_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_worldMaxEntries_game); return true; }),
    // The world cells in the RT debug view: 1 at the pixel's point, 2 at its reflection hit.
    TC_SETTING_RANGE("lights.worldGridDebug", Int, SettingTransient, 0.0f, 2.0f,
                     [](SettingContext&, float value) { lightgrid::g_worldDebug_game = static_cast<unsigned>(value); return true; },
                     [](SettingContext&, float& out) { out = AsFloat(lightgrid::g_worldDebug_game); return true; }),
};
TC_SETTINGS(kLightRows);
}
}
