#pragma once
#if WITH_EDITOR

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "editor/scene/EditorSceneDocument.h" // nlohmann::json

struct EditorActionContext;
namespace dist { struct BuildRequest; }
class Camera;
class EditorCommandStack;
class Renderer;

// Claude Code, driving the editor.
//
// An MCP server (Model Context Protocol, streamable-HTTP transport) inside the editor process,
// bound to 127.0.0.1 only. It exposes the SAME action registry the local model drives, through
// the SAME road: a call is read by intentschema::ParseAnswer, previewed by BuildIntentPreview and
// executed by ExecuteIntent. So everything the command bar guarantees holds for a caller that is
// not the local model -- typed parameters, the preview's refusals, one undo entry per call, a
// spawn joining its kind's group, a shortfall that says which rule refused it -- and anything
// added to the registry later is reachable from here the moment it exists.
//
// WHAT IT CANNOT DO IS SAVE. There is no tool for it and there is not going to be one: the level
// is saved by the person at the keyboard and by nobody else. Everything done through here lives
// in the open document, shows up in the command bar's transcript as it happens, and comes back
// out with Ctrl+Z.
namespace editormcp
{
    // One tool call's answer: text to read, and optionally a PNG to look at.
    struct ToolResult
    {
        std::string text;
        std::string pngBase64;   // non-empty: an image content block goes out with the text
        bool isError = false;
    };

    // Whoever actually runs a tool. The server's host queues onto the frame thread; the gate's
    // runs it on the spot against its own document.
    class ToolHost
    {
    public:
        virtual ~ToolHost() = default;
        virtual ToolResult Call(const std::string& name, const nlohmann::json& arguments) = 0;
    };

    // The protocol and nothing else: one JSON-RPC message in, its reply out -- or nullopt for a
    // notification, which gets none. No sockets and no threads, so the gate can drive it.
    std::optional<nlohmann::json> HandleMessage(const nlohmann::json& message, ToolHost& host);

    // The tools as tools/list reports them.
    nlohmann::json ToolList();

    // The transport's own gate, decided from a request's head before any of its body is read: the HTTP status that
    // refuses it (403 not this machine, 404 not /mcp, 405 not a POST, 415 a body that is not declared
    // application/json), 0 = it is served. No socket, so the gate drives it (intent_regression,
    // TestMcpDrivesTheSameRoad). The 415 is what keeps a web page out: see the rule in EditorMcpServer.cpp.
    struct HttpRequestHead
    {
        std::string method;
        std::string path;        // without its query
        std::string origin;      // the headers' values; empty = the header is absent
        std::string host;
        std::string contentType;
    };
    int HttpRefusal(const HttpRequestHead& head);

    // What one call did, for the command bar's transcript.
    struct CallRecord
    {
        std::string title;     // "run_action spawn"
        std::string verdict;   // the status line the call returned
        std::string action;    // the registry id when an action ran, for the session memory
        bool ran = false;      // the document changed
        bool failed = false;
        // Worth a line in the person's transcript: something happened to the level or to
        // their view. Reads (the guide, a query, a screenshot) are not -- they change nothing,
        // and a transcript full of them would bury the edits.
        bool show = false;
    };

    // The Import window, for list_staging / import_asset / import_status. It is not part of the
    // action context -- it owns files, not the document -- so the editor registers it here and a
    // host without one (the gate) answers those tools with a refusal. Frame thread only.
    class ImportHost
    {
    public:
        virtual ~ImportHost() = default;
        virtual std::string Staging() = 0;          // JSON array of what import_staging holds
        // `surfaces`: glTF material name -> "leaf" | "surface", the Import window's per-material
        // choice; the rest take the measured verdict. False + the reason when it cannot start.
        virtual bool Start(const std::string& name, float targetSizeM, bool split,
            const std::map<std::string, std::string>& surfaces, std::string& outText) = 0;
        virtual std::string Status() = 0;           // JSON object
    };
    void SetImportHost(ImportHost* host);

    // build_dist / build_dist_status (docs/distribution_build_plan.md §8.4): the Build Distribution window's road -- the
    // same tools/build_dist.py run (dist::TheBuildJob). The request is checked here first (BuildDistributionPanel::
    // ValidateRequest, Play); a host without one (the gate) refuses after that. Frame thread only.
    class DistHost
    {
    public:
        virtual ~DistHost() = default;
        // False + the reason (a build is running, no python); the text of a start is {"id": N, ...}.
        virtual bool Start(const dist::BuildRequest& request, std::string& outText) = 0;
        virtual std::string Status(int id) = 0;      // JSON object
        virtual bool Cancel(std::string& outText) = 0; // the running build's whole process tree; false = none runs
    };
    void SetDistHost(DistHost* host);

    // The Content Browser's thumbnails, for `thumbnails`: the named assets' previews baked exactly as the
    // browser bakes them (AssetThumbnailCache, the PNGs under editor_cache/thumbnails) -- also while the
    // browser sits behind another tab, where it does not draw and so bakes nothing. Registered by the editor;
    // a host without one (the gate) refuses. Frame thread only.
    class ThumbnailHost
    {
    public:
        virtual ~ThumbnailHost() = default;
        // Queues what is not ready yet; a JSON array, one {asset, state, png} per asset.
        virtual std::string Request(const std::vector<std::string>& assets) = 0;
    };
    void SetThumbnailHost(ThumbnailHost* host);

    // The open level's FILE, for save_level: written exactly as Ctrl+S writes it (the editor's own
    // serializer). Only when the person asked -- owner, 2026-10-23: «сам все сохраняй что надо»; an
    // edit over MCP is otherwise theirs to keep or discard. Registered by the editor like the import
    // window; a host without one (the gate) refuses. Frame thread only.
    class LevelHost
    {
    public:
        virtual ~LevelHost() = default;
        virtual bool Save(std::string& outText) = 0; // false + the reason (no file yet, write failed)
        // open_level: File > Open's road; the load runs at the next frame. False + the reason (no such file, unsaved
        // edits without discardChanges).
        virtual bool Open(const std::string& path, bool discardChanges, std::string& outText) = 0;
        // get_readouts' block `level` (architecture plan R9.0): the open document's normalized path, whether a level
        // change is in flight (open_level asked it; it loads at a later frame), whether the document has unsaved
        // edits. A script that opens a level waits for `path` = its file and `loading` false before it saves.
        struct Status
        {
            std::string path;
            bool loading = false;
            bool dirty = false;
        };
        virtual Status Describe() = 0;
    };
    void SetLevelHost(LevelHost* host);

    // play / stop, and what they forbid. The session is the app's (docs/play_mode_plan.md): the editor hands the request over at this frame's end. A host without one (the gate)
    // refuses. Frame thread only.
    class PlayHost
    {
    public:
        virtual ~PlayHost() = default;
        virtual bool Playing() const = 0;
        virtual void Request(bool play, bool fromCamera) = 0;
    };
    void SetPlayHost(PlayHost* host);

    // model: the Command Bar's local model as a person drives it (architecture plan R17.5) -- a phrase down the box's
    // own road (--chat's: CommandBarPanel::SubmitPhrase from this frame's end), Run on the preview it left, the panel's
    // "Stop server", and what the box and the server say. The editor registers it; a host without one (the gate)
    // refuses. Frame thread only.
    class ModelHost
    {
    public:
        virtual ~ModelHost() = default;
        struct Status
        {
            bool configured = false;   // a model and a server exe are named
            bool warmed = false;       // the warmup was sent (the server started, or found)
            bool busy = false;         // a request in flight, in the foreground or behind it
            bool serverUp = false;     // the server answered its last health check
            bool ownsServer = false;   // this editor started it (and Stop terminates it)
            bool previewAwaitsRun = false;
            bool askPending = false;   // an `ask` not yet handed to the box
            std::string serverLine;    // the model's status line, as the panel shows it
            std::string boxStatus;     // the box's last outcome ("Spawned ...", a refusal, an answer)
            std::string lastAnswer;    // the model's last raw answer
        };
        virtual Status Describe() const = 0;
        virtual void Ask(const std::string& phrase) = 0;
        virtual bool RunPreview(std::string& outStatus) = 0; // false: no preview waits for Run
        virtual bool StopServer(std::string& outStatus) = 0;
    };
    void SetModelHost(ModelHost* host);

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

    // Runs one tool on the frame thread -- everything except `screenshot`, which needs the frame
    // loop's safe point instead. Public so the gate can drive it directly.
    ToolResult RunDocumentTool(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        const std::string& name,
        const nlohmann::json& arguments,
        CallRecord& outRecord);

    class Server
    {
    public:
        Server();
        ~Server();
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;

        bool Start(int port, std::string& outError);
        void Stop();
        bool Running() const { return running_.load(); }
        int Port() const { return port_; }

        // FRAME THREAD, once a frame: runs every call the socket thread has queued and hands
        // back what each one did, so it can be shown where the person is looking.
        std::vector<CallRecord> Service(const EditorActionContext& actionCtx,
            EditorCommandStack& commandStack);

        // For the panel's status line.
        unsigned long long CallCount() const { return callCount_.load(); }
        std::string LastCall() const;

    private:
        struct Job;
        class QueueHost;

        void AcceptLoop();
        void HandleConnection(std::uintptr_t client);

        std::atomic<bool> running_{ false };
        std::atomic<bool> stopping_{ false };
        std::uintptr_t listenSocket_ = ~static_cast<std::uintptr_t>(0);
        // The connection being served, so Stop can cut a recv() short instead of waiting out
        // its timeout.
        std::atomic<std::uintptr_t> currentClient_{ ~static_cast<std::uintptr_t>(0) };
        int port_ = 0;
        std::thread thread_;
        std::unique_ptr<QueueHost> host_;

        mutable std::mutex jobsMutex_;
        std::vector<std::shared_ptr<Job>> jobs_;

        std::atomic<unsigned long long> callCount_{ 0 };
        mutable std::mutex lastCallMutex_;
        std::string lastCall_;
    };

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
