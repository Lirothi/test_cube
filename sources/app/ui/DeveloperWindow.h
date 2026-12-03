#pragma once

#include <optional>
#include <string>
#include <vector>

#if TC_SHIPPING
// A shipped build has no Developer Controls (docs/scalability_plan.md §7.1, §10 item 12): the class is this stub, its
// 4000 lines and the windows it owns (the ocean's, the texture inspector, the log viewer, the memory tab) are not
// compiled in -- the linker drops what nothing reaches. The same interface, every call a no-op.
#if WITH_EDITOR
class EditorPort; // R24: the Level Editor (app/EditorPort.h)
#endif
class InputManager;
class GraphicsSettingsManager;
class LevelManager;
class Renderer;
class Scene;
struct SceneRenderSettings;

class DeveloperWindow
{
public:
    bool IsOpen() const { return false; }
    void SetOpen(bool) {}
    void ToggleOpen() {}
    void ToggleTextureInspector() {}
    void ReleaseGpuResources() {}
    void ToggleOceanControls() {}
    void OpenOceanControls() {}
    void OpenMemoryTab() {}
    bool OpenTab(const std::string&) { return false; }
    bool IsLogWindowOpen() const { return false; }
    bool AnyWindowOpen() const { return false; }
    void ToggleLogWindow() {}
    bool Draw(Renderer&, Scene&, const InputManager&, LevelManager&, SceneRenderSettings&, GraphicsSettingsManager&) { return false; }
};
#else

#include "rendering/scene/SceneFrameData.h"
#include "app/ui/LogWindow.h"
#include "app/ui/MemoryTab.h"
#include "materials/Texture2D.h"
#include "app/ui/OceanControlsWindow.h" // R10.5: the ocean's window is the app's UI
#include "rendering/debug/TextureDebugViewer.h"
#include "ui/ImGuiWindowUtils.h"

#if WITH_EDITOR
class EditorPort; // R24: the Level Editor (app/EditorPort.h)
#endif
class InputManager;
enum class GraphicsControl;
class GraphicsSettingsManager;
class LevelManager;
class Renderer;
class Scene;

class DeveloperWindow
{
public:
    bool IsOpen() const { return open_; }
    void SetOpen(bool open) { open_ = open; }
    void ToggleOpen() { open_ = !open_; }
    void ToggleTextureInspector();
    // Shutdown, the GPU idle: the reset-icon atlas goes before the device does (the window itself outlives it).
    void ReleaseGpuResources()
    {
        resetIconAtlas_.reset();
        resetIconAtlasTried_ = false;
        resetIconAtlasReady_ = false;
    }
    void ToggleOceanControls() { oceanControlsWindow_.ToggleOpen(); }
    void OpenOceanControls() { oceanControlsWindow_.SetOpen(true); }
    // "--mem-window": the window open on the Memory tab, so a headless --shot can photograph it.
    void OpenMemoryTab() { open_ = true; activeTab_ = Tab::Memory; }
    // "--dev-tab=<label>": the window open on the tab of that label (case-insensitive: "gi", "lod"), for the
    // same reason. False (and the window left as it was) when no tab has that label.
    bool OpenTab(const std::string& label);
    // The tabs' labels in the navigation's order (MCP developer_controls names them).
    static std::vector<std::string> TabLabels();
    bool IsLogWindowOpen() const { return logWindow_.IsOpen(); }
    // A window of ours is on screen, and it wants the mouse: the play session lets it go.
    bool AnyWindowOpen() const { return open_ || logWindow_.IsOpen() || oceanControlsWindow_.IsOpen() || textureDebugViewer_.IsOpen(); }
    void ToggleLogWindow() { logWindow_.ToggleOpen(); }

    // Tabs edit scene settings live, including shadows and atmosphere previews.
    bool Draw(Renderer& renderer, Scene& scene, const InputManager& input, LevelManager& levelManager,
        SceneRenderSettings& settings, GraphicsSettingsManager& graphicsSettings
#if WITH_EDITOR
        , EditorPort& editorController
#endif
    );

private:
    enum class Tab
    {
        Scalability, Frame, AntiAliasing, Visibility, Reflections, Gi, Fog, Sky,
        Debug, Lod, Csm, Contact, Vsm, Tessy, Physics, Streaming, Memory, Bindings, Settings
    };
    struct TabEntry { Tab tab; const char* label; };
    // The navigation list, in its order: Draw's and OpenTab's one table.
    static const TabEntry kTabs[19];
    // The graphics levels (docs/scalability_plan.md §4.5): the levels of the groups, the knobs each sets, the last apply.
    void DrawScalabilityTab();
    // Every --set name of the settings registry (architecture plan R2.n): a widget by its type, through the row.
    // True when a persisted setting changed (the graphics settings save it as the other tabs' edits).
    bool DrawSettingsTab(Scene& scene, SceneRenderSettings& settings);
    // R10.4: a tab a file (app/ui/DeveloperTab<Tab>.cpp); Draw keeps the window, the navigation, the order and the
    // three tabs above, which only call out. A tab takes the Draw arguments its body reads, under Draw's names: the
    // bodies moved out of Draw verbatim.
    void DrawFrameTab(Renderer& renderer, Scene& scene, const InputManager& input, SceneRenderSettings& settings);
    void DrawAntiAliasingTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawVisibilityTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawReflectionsTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    // R25: its parts, each moved verbatim out of the tab.
    void DrawReflectionsTabUeSsr(SceneRenderSettings& settings);
    void DrawFogTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawSkyTab(Scene& scene, SceneRenderSettings& settings);
    void DrawDebugTab(Renderer& renderer, Scene& scene, LevelManager& levelManager, SceneRenderSettings& settings
#if WITH_EDITOR
        , EditorPort& editorController
#endif
    );
    void DrawGiTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawLodTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawCsmTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    // R25: its parts, each moved verbatim out of the tab.
    void DrawCsmTabBias(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings, CascadeShadowConfig& csmCfg);
    void DrawCsmTabReadout(const SceneFrameData::CascadeData& csm, ImGuiTableFlags csmTableFlags);
    void DrawCsmTabSdsm(Scene& scene, ImGuiTableFlags csmTableFlags);
    void DrawContactTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawVsmTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    // R25: its parts, each moved verbatim out of the tab.
    bool DrawVsmTabSmrt(); // returns smrtOn, as its checkbox left it
    void DrawVsmTabPages(Scene& scene);
    void DrawPhysicsTab(Scene& scene); // its own `settings` are physics' (they hid Draw's while it was a block)
    void DrawTessyTab(Scene& scene);
    void DrawStreamingTab(Renderer& renderer, Scene& scene, SceneRenderSettings& settings,
        GraphicsSettingsManager& graphicsSettings);
    void DrawBindingsTab(const InputManager& input);
    // The widget a graphics setting is drawn through in every tab -- the control, its reset icon, the scalability dot
    // (DeveloperTabs.h, through GRAPHICS_CONTROL). It reaches Draw's arguments and locals through frame_, set for the
    // length of Draw.
    struct Frame;
    Frame* frame_ = nullptr;
    template <class DrawFn>
    bool graphicsControl(GraphicsControl control, const char* id, float explicitWidth, const DrawFn& draw);
    // R22.a: a ranged setting (TC_SETTING_RANGE) as a slider over its row's own range, read through the row and written
    // through the registry, which clamps -- a value typed past an end (Ctrl+click) lands on it, as a --set does. The
    // tabs' one road to a ranged knob (tools/check_ranges.py). DrawSettingInt: whole numbers, for a row kept as a Float.
    // A name that is no ranged row reading back here draws a line saying so (an Error, once). True = applied.
    bool DrawSetting(const char* name, const char* label, const char* format = nullptr, int sliderFlags = 0);
    bool DrawSettingInt(const char* name, const char* label, const char* format = nullptr, int sliderFlags = 0);
    // A setting whose row has no two-sided range (TC_SETTING: clamped on one side, or not at all): the slider spans the
    // widget's own lo..hi, the value goes through the row all the same -- its clamp, its side effects -- so a value typed
    // past the row's floor lands on it. Its span says why it is its own (// range-ok:, tools/check_ranges.py).
    bool DrawSettingSpan(const char* name, const char* label, float lo, float hi, const char* format = nullptr,
                         int sliderFlags = 0);
    bool DrawSettingSpanInt(const char* name, const char* label, int lo, int hi, const char* format = nullptr,
                            int sliderFlags = 0);
    bool drawSetting(const char* name, const char* label, const char* format, int sliderFlags, bool whole,
                     const float* span);
    // S15: THE shadow-mode combo, drawn from the CSM and the VSM tabs.
    void DrawShadowModeCombo(const char* id);
    static bool IsGraphicsToggle(GraphicsControl control);
    static bool ResetIconButton(ImTextureID texture);
    // Hover text for a control (DeveloperWindow.cpp).
    static void DevHelp(const char* text);
    char settingsFilter_[64] = {};
    Tab activeTab_ = Tab::Frame;

    void RefreshLevelList();
    void ApplySunElevation(Scene& scene) const;
    float sunElevationMin_ = 0.0f;
    float sunElevationMax_ = 90.0f;
    float sunElevationSeconds_ = 10.0f;
    double sunElevationProgress_ = 0.0;
    double sunElevationAzimuth_ = 0.0;
    bool sunElevationPlaying_ = false;
    // Start/Stop trace capture. Its own window rather than a tab, so it stays reachable while the
    // ocean/other windows have focus — the stalls worth capturing happen WHILE dragging something
    // else, and a fixed frame count forces you to guess the length in advance.
    void DrawTraceControls();

    TextureDebugViewer textureDebugViewer_;
    std::optional<Texture2D> resetIconAtlas_; // made on first use, reset by ReleaseGpuResources
    OceanControlsWindow oceanControlsWindow_;
    LogWindow logWindow_;
    MemoryTab memoryTab_;
    ui::ImGuiWindowMaximizeState windowMaximize_;
    std::vector<std::string> availableLevelPaths_;
    std::string levelChangeStatus_;
    char levelPathBuffer_[1024] = "data/levels/demo.json";
    bool levelListScanned_ = false;
    bool preserveCameraOnLevelChange_ = false;
    bool traceWindowOpen_ = false;
    bool resetIconAtlasTried_ = false;
    bool resetIconAtlasReady_ = false;
    bool open_ = false;
};
#endif // TC_SHIPPING
