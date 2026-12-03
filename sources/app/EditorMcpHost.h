#pragma once
#if WITH_EDITOR

#include <string>
#include <vector>

class Camera;
class Renderer;

// The editor's MCP server (editor/intent/EditorMcpServer.h) as the app meets it (architecture plan R24): the runtime
// host App implements and registers, and the three calls of App's frame loop into the server. Moved verbatim from
// EditorMcpServer.h on 2026-12-03, so app/ includes nothing of editor/; EditorMcpServer.cpp defines the functions.
namespace editormcp
{
    // The running app's own knobs, for set_settings / get_readouts: the `--set` name table (App.cpp
    // ApplySweepValue) and what the renderer measured. App registers it -- it owns both -- and a
    // host without one (the gate) answers those tools with a refusal. Frame thread only.
    //
    // This is how a look is A/B'd without relaunching: one editor process, set_settings, a clean
    // screenshot to a file, reset_settings, the next variant. A relaunch costs ~15 s of boot and
    // warm-up for one picture.
    class RuntimeHost
    {
    public:
        virtual ~RuntimeHost() = default;
        // One `--set` name and value through the SAME table `--set` / `--sweep` use; false = unknown.
        virtual bool Apply(const std::string& name, float value) = 0;
        // get_settings: one name's value now (false = unknown, or a name without a reader), and every name the table
        // knows that starts with `prefix` (architecture plan R2.n: the settings registry's rows and families).
        virtual bool Read(const std::string& name, float& out) = 0;
        virtual std::vector<std::string> Names(const std::string& prefix) = 0;
        // reset_settings: every name Apply changed since the last Restore back to the value it had before the first
        // change (a name without a reader stays as set, and is named), the graphics levels' pins on them gone; the
        // answer says what it did. Then the document is re-applied over it.
        virtual std::string Restore() = 0;
        // Re-meter from scratch, so a changed scene does not inherit the previous adaptation.
        virtual void ResetExposure() = 0;
        // What the frame measured (exposure, the sun probe, frame rate), as a JSON object; with
        // `historyRows` > 0 also that many of the newest per-frame rows (ExposureMetering::History).
        virtual std::string Readouts(int historyRows) = 0;
        // The profiler's rows (the HUD overlay's: EMA average and max per scope, GPU and CPU) whose name
        // contains `filter` (case-insensitive; empty = all), as a JSON object; `resetMax` then restarts
        // the maxima, so the next call's max covers the time between the two.
        virtual std::string Profile(const std::string& filter, bool resetMax) = 0;
        // The memory census (rendering/core/MemoryReport.h MemoryJson), as a JSON object: the process
        // and the adapter, the GPU census by tag, the `top` largest GPU objects whose name or tag
        // contains `filter`; `diff` against a snapshot saved earlier, then `snapshot` saves the
        // current state under that label; `report` also writes the full report into the session log.
        virtual std::string Memory(const std::string& filter, int top, const std::string& snapshot,
            const std::string& diff, bool report) = 0;
        // developer_controls: Developer Controls open on the tab of that label (case-insensitive, or the label's first
        // word: "aa"), the --dev-tab road, so a script photographs a tab in a running editor instead of a boot per tab;
        // an empty label closes the window. `outTabs` gets every label in the window's order; false = no tab has that
        // label (the window left as it was).
        virtual bool DeveloperTab(const std::string& label, std::vector<std::string>& outTabs) = 0;
    };
    void SetRuntimeHost(RuntimeHost* host);

    // The screenshot handoff. The socket thread asks; App's frame loop fulfils it at the same
    // safe point `--shot` uses, where the frame has been presented and the GPU can be waited
    // on. Called by App every frame; costs one uncontended lock when nobody asked. `camera` is the
    // camera this frame was drawn with: the reply names its pose, so a frame taken mid-motion can be
    // retaken still from exactly there.
    void ServiceScreenshot(Renderer& renderer, const Camera& camera);
    // The frame being built now is the one a pending screenshot will capture at its end (`frame.recordDt`: only
    // such a frame advances the world). True from the frame after the request's settle count reaches 1, so a
    // recording script asks with settleFrames 2 or more.
    bool ScreenshotCapturesThisFrame();
    // Game thread plan G6: the calls that read the render half (get_readouts), run at the hand-over (App's Sync).
    void ServiceHandOver();
}

#endif // WITH_EDITOR
