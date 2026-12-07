#pragma once

#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

// The light grid's knobs (docs/light_grid_plan.md §3 "Ручки"; rendering/lighting/LightGrid.h). `--set lights.*`, MCP
// set_settings, Developer Controls > Debug > "Light grid" (app/settings/LightSettingRows.cpp). The render copies are
// the frame's: SceneRenderer reads them in ReconcileLightGrid (the buffers' sizes; a size changed is made there, the old
// buffers retired), DecideLightGrid (the screen grid's frame and bindings), EnsureFrameResources and
// UpdateWorldLightGrid (the world grid's build). Transient: an A/B and a debug view, not the player's graphics.
namespace lightgrid
{
// The screen grid is built (Main_LightGrid). 0 = no build pass, and a reader binds the one-cell grid that walks every
// lamp -- the old loop as the behaviour of that cell. On since its consumers were accepted (plan L2, L7; the owner's word
// 2026-12-05): the build costs ~0.02 ms, water over the frame walks every lamp without it (+1.9 ms at 105 lamps).
inline bool g_enabled = true;
inline bool g_enabled_game = true;
inline const bool g_enabled_knob = ::knob::Register(g_enabled_game, g_enabled, "lightgrid::g_enabled");
// A cell's side in render pixels (UE r.Forward.LightGridPixelSize 64).
inline unsigned g_pixels = 64u;
inline unsigned g_pixels_game = 64u;
inline const bool g_pixels_knob = ::knob::Register(g_pixels_game, g_pixels, "lightgrid::g_pixels");
// The slices in depth (UE r.Forward.LightGridSizeZ 32).
inline unsigned g_slices = 32u;
inline unsigned g_slices_game = 32u;
inline const bool g_slices_knob = ::knob::Register(g_slices_game, g_slices, "lightgrid::g_slices");
// The list's budget: entries a cell on average (UE r.Forward.MaxCulledLightsPerCell 32); the list is cells x this.
inline unsigned g_budget = 32u;
inline unsigned g_budget_game = 32u;
inline const bool g_budget_knob = ::knob::Register(g_budget_game, g_budget, "lightgrid::g_budget");
// The heat map over the frame (UE r.Forward.LightGridDebug): 1 the lamps of the pixel's cell at its depth, 2 the most
// crowded cell of its column; 0 off.
inline unsigned g_debugView = 0u;
inline unsigned g_debugView_game = 0u;
inline const bool g_debugView_knob = ::knob::Register(g_debugView_game, g_debugView, "lightgrid::g_debugView");
// The verify pass (Main_LightGridVerify): every pixel at six depths walks every lamp and looks each one that reaches it up
// in its cell's list; misses counted (get_readouts lightGrid.verifyMisses.screen), the first one logged.
inline bool g_verify = false;
inline bool g_verify_game = false;
inline const bool g_verify_knob = ::knob::Register(g_verify_game, g_verify, "lightgrid::g_verify");

// The world grid (L8, rendering/lighting/WorldLightGrid.h): flat cells over XZ of the lamps' box, built on the CPU when
// the lamps change, walked by the ray hits -- the RT reflection trace, the glass reflections, the GI probe trace. 0 = not
// built: the hits walk every lamp (the grid's one path: its walk-all state). Read once a frame in
// SceneRenderer::EnsureFrameResources (the build) and DecideLightGrid (the binding). On since L8's acceptance (the owner's
// word 2026-12-05): the traces cost less already at the level's 111 lamps; a lamp that moves rebuilds it (0.01-0.34 ms).
inline bool g_worldEnabled = true;
inline bool g_worldEnabled_game = true;
inline const bool g_worldEnabled_knob = ::knob::Register(g_worldEnabled_game, g_worldEnabled, "lightgrid::g_worldEnabled");
// A cell's side at least (m); the box / lights.worldGridRes when that is larger.
inline float g_worldMinCell = 4.0f;
inline float g_worldMinCell_game = 4.0f;
inline const bool g_worldMinCell_knob = ::knob::Register(g_worldMinCell_game, g_worldMinCell, "lightgrid::g_worldMinCell");
// Cells a side at most (UE r.RayTracing.LightGridResolution 256 is fixed; ours bounds a wide box).
inline unsigned g_worldRes = 128u;
inline unsigned g_worldRes_game = 128u;
inline const bool g_worldRes_knob = ::knob::Register(g_worldRes_game, g_worldRes, "lightgrid::g_worldRes");
// The list's ceiling (entries): past it the cell doubles (a Warning), never "walk every lamp".
inline unsigned g_worldMaxEntries = 1048576u;
inline unsigned g_worldMaxEntries_game = 1048576u;
inline const bool g_worldMaxEntries_knob =
    ::knob::Register(g_worldMaxEntries_game, g_worldMaxEntries, "lightgrid::g_worldMaxEntries");
// The cells as colours in the RT debug view (F6, Developer Controls > Reflections: the Reflection target; UE's light
// grid Visualize): 1 the pixel's own point, 2 its reflection ray's hit; 0 the view as it was.
inline unsigned g_worldDebug = 0u;
inline unsigned g_worldDebug_game = 0u;
inline const bool g_worldDebug_knob = ::knob::Register(g_worldDebug_game, g_worldDebug, "lightgrid::g_worldDebug");

// --light-grid-selftest (app/harness/GateHarnesses.h) -- not settings: the harness writes the game twins.
// The world grid's control (=world-drop): this lamp (points, then spots) in no cell; ~0u none.
inline unsigned g_worldDropLamp = ~0u;
inline unsigned g_worldDropLamp_game = ~0u;
inline const bool g_worldDropLamp_knob = ::knob::Register(g_worldDropLamp_game, g_worldDropLamp, "lightgrid::g_worldDropLamp");
// The arm the build runs (LIGHT_GRID_ARM_*: 1 leaves the lamp g_selfTestLamp out of every cell, 2 puts it into every
// cell) -- the self-test's controls.
inline unsigned g_selfTestArm = 0u;
inline unsigned g_selfTestArm_game = 0u;
inline const bool g_selfTestArm_knob = ::knob::Register(g_selfTestArm_game, g_selfTestArm, "lightgrid::g_selfTestArm");
inline unsigned g_selfTestLamp = 0u;
inline unsigned g_selfTestLamp_game = 0u;
inline const bool g_selfTestLamp_knob = ::knob::Register(g_selfTestLamp_game, g_selfTestLamp, "lightgrid::g_selfTestLamp");
// A new value asks the render half to copy the next built grid back whole (LightGrid::Dump); the dump carries it.
inline unsigned g_dumpRequest = 0u;
inline unsigned g_dumpRequest_game = 0u;
inline const bool g_dumpRequest_knob = ::knob::Register(g_dumpRequest_game, g_dumpRequest, "lightgrid::g_dumpRequest");
} // namespace lightgrid
