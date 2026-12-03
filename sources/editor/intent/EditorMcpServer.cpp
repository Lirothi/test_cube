#include "editor/intent/EditorMcpServer.h"
#include "core/memory/MemScope.h"
#if WITH_EDITOR

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// winsock2 BEFORE windows.h, as in LlmClient.cpp: windows.h pulls in the original winsock and
// the two declare the same names differently.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <functional>
#include <mutex>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iterator>

#include "rendering/view/Camera.h"
#include "editor/dist/DistBuildJob.h"
#include "editor/ui/BuildDistributionPanel.h"
#include "app/game/Race.h"
#include "app/game/RaceCourse.h"
#include "app/scene/Scene.h"
#include "core/logging/Log.h"
#include "core/threading/ThreadRole.h" // game thread plan G8b: WaitRenderForGame before a call runs
#include "editor/EditorContext.h"
#include "editor/commands/EditorCommand.h"
#include "editor/commands/EditorCommandStack.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/EditorIntentResolver.h"
#include "editor/intent/EditorSceneQuery.h"
#include "editor/intent/IntentPrompt.h"
#include "editor/intent/IntentSchema.h"
#include "editor/intent/McpUiDriver.h"
#include "editor/scene/EditorRaceTracks.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "rendering/core/RenderConstants.h" // g_cleanCapture: no selection outline in a `clean` shot
#include "rendering/core/Screenshot.h"
#include "ui/ImGuiLayer.h" // g_suppressImGuiDraw: the `clean` screenshot
#include "app/scene/SceneObjectFactory.h" // R9.3: editor_guide lists the object key tables
#include "core/schema/KeyTable.h"
#include "rendering/meshes/StaticMesh.h"
#include "rendering/renderables/TransparentStaticMesh.h"

namespace
{
    using nlohmann::json;
    using editormcp::ToolResult;

    constexpr float kPi = 3.14159265358979f;
    constexpr int kScreenshotSettleFrames = 6;

    ToolResult Error(std::string text)
    {
        ToolResult result;
        result.text = std::move(text);
        result.isError = true;
        return result;
    }

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    std::string Base64(const std::string& bytes)
    {
        static const char* kTable =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        std::size_t i = 0;
        while (i + 2 < bytes.size())
        {
            const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                static_cast<unsigned char>(bytes[i + 2]);
            out += kTable[(v >> 18) & 63];
            out += kTable[(v >> 12) & 63];
            out += kTable[(v >> 6) & 63];
            out += kTable[v & 63];
            i += 3;
        }
        if (i < bytes.size())
        {
            unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
            if (i + 1 < bytes.size())
            {
                v |= static_cast<unsigned char>(bytes[i + 1]) << 8;
            }
            out += kTable[(v >> 18) & 63];
            out += kTable[(v >> 12) & 63];
            out += i + 1 < bytes.size() ? kTable[(v >> 6) & 63] : '=';
            out += '=';
        }
        return out;
    }

    // THE LOCALHOST RULE, twice. Binding to 127.0.0.1 keeps other machines out; it does not keep
    // out a web page, because a browser on this machine can POST to 127.0.0.1 too -- and a
    // text/plain POST needs no CORS preflight, so "we never answer OPTIONS" is not a defence.
    // Browsers name the page in `Origin`, and a DNS-rebinding page shows up in `Host`. Anything
    // that is not this machine in either is refused. Claude Code sends neither a foreign Origin
    // nor a foreign Host, so it never notices this exists.
    //
    // AND A THIRD TIME (2026-11-18), because those two leave a page a way in. `Origin: null` is let through (a client
    // with no origin of its own may send it), and null is also what a browser sends for a sandboxed iframe or a
    // data: document -- so any web page could embed one and POST tool calls here blind; and a page served by ANY
    // local web server has a "local" Origin. What a page cannot do is send `Content-Type: application/json` without a
    // CORS preflight: the type is not one of the three a simple request may carry, the preflight is an OPTIONS, and
    // OPTIONS gets 405 here with no Access-Control header -- the browser then never sends the POST. So a body that is
    // not declared application/json is refused (415). Every MCP client declares it (the streamable-HTTP transport
    // requires it); a script must too (python's urllib does not unless told: headers={"Content-Type": "application/json"}).
    bool IsLocalAuthority(const std::string& value)
    {
        std::string v = Lower(value);
        for (const char* scheme : { "http://", "https://" })
        {
            if (v.rfind(scheme, 0) == 0)
            {
                v.erase(0, std::char_traits<char>::length(scheme));
            }
        }
        const std::size_t colon = v.find(':');
        const std::string host = colon == std::string::npos ? v : v.substr(0, colon);
        return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
    }

    // "application/json", whatever its case and its parameters ("; charset=utf-8").
    bool IsJsonContentType(const std::string& value)
    {
        static constexpr char kJson[] = "application/json";
        constexpr std::size_t kLength = sizeof(kJson) - 1;
        const std::string v = Lower(value);
        if (v.compare(0, kLength, kJson) != 0)
        {
            return false;
        }
        return v.size() == kLength || v[kLength] == ';' || v[kLength] == ' ' || v[kLength] == '\t';
    }

    // ------------------------------------------------------------------ the screenshot handoff

    struct ShotRequest
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool pending = false;
        bool done = false;
        bool ok = false;
        int framesLeft = 0;
        unsigned maxWidth = 0;
        std::string path;
        bool clean = false;   // the UI is not drawn until the capture (g_suppressImGuiDraw)
        std::string camera;   // the captured frame's camera, CameraText's form at full precision
        // `burst`: that many CONSECUTIVE frames from the settle frame on, as <stem>_000.png ... -- how a
        // history that adapts over a few frames is watched frame by frame (one call, no frame skipped).
        int burst = 1;
        int burstIndex = 0;
        std::string stem;          // `path` without ".png", for a burst
        std::string firstCamera;   // the burst's first frame's camera (`camera` ends as the last one's)
    };

    ShotRequest& Shot()
    {
        static ShotRequest request;
        return request;
    }

    std::string ShotPath()
    {
        wchar_t temp[MAX_PATH] = {};
        const DWORD length = ::GetTempPathW(MAX_PATH, temp);
        std::wstring wide = length > 0 ? std::wstring(temp, length) : std::wstring(L".\\");
        wide += L"test_cube_mcp_shot.png";
        const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
            static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        std::string narrow(static_cast<std::size_t>(bytes), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
            narrow.data(), bytes, nullptr, nullptr);
        return narrow;
    }

    // Socket thread. Asks the frame loop for a capture and waits for it -- a few frames late on
    // purpose, so whatever the last call changed has been drawn and the temporal filters have
    // stopped smearing it.
    ToolResult TakeScreenshot(const json& args)
    {
        // `path`: keep the PNG there (full size unless maxWidth says otherwise) and, unless `image`
        // asks for it, send no picture back -- a measurement is diffed from the file, and a 2560-wide
        // PNG is megabytes the conversation does not need. Without it: the old behaviour, a
        // downscaled picture to look at, the temp file removed.
        const std::string keepPath = args.is_object() ? args.value("path", std::string()) : std::string();
        if (!keepPath.empty() && (keepPath.size() < 5 || Lower(keepPath.substr(keepPath.size() - 4)) != ".png"))
        {
            return Error("`path` must name a .png file.");
        }
        const bool keep = !keepPath.empty();
        const int burst = std::clamp(args.is_object() ? args.value("burst", 1) : 1, 1, 240);
        if (burst > 1 && !keep)
        {
            return Error("`burst` writes its frames next to `path` (<stem>_000.png ...): give a `path`.");
        }
        const bool sendImage = burst == 1 && (args.is_object() ? args.value("image", !keep) : true);
        const int requested = args.is_object() ? args.value("maxWidth", keep ? 0 : 1280) : 1280;
        const unsigned maxWidth = requested <= 0 ? 0u : static_cast<unsigned>(std::clamp(requested, 320, 3840));
        // How many frames to let pass first: the default suits a placement; after set_settings the
        // exposure, the temporal filters and the clouds' history want ~60.
        const int settle = std::clamp(args.is_object() ? args.value("settleFrames", kScreenshotSettleFrames)
                                                       : kScreenshotSettleFrames, 1, 600);
        // `clean`: the frame without the editor's panels or the selection outline -- the scene and
        // the HUD, as a headless --shot shows it, so the picture can be compared with one.
        const bool clean = args.is_object() && args.value("clean", false);
        const std::string path = keep ? keepPath : ShotPath();
        std::remove(path.c_str());

        ShotRequest& shot = Shot();
        {
            std::lock_guard<std::mutex> lock(shot.mutex);
            if (shot.pending)
            {
                return Error("A screenshot is already being taken; ask again when it returns.");
            }
            shot.pending = true;
            shot.done = false;
            shot.ok = false;
            shot.framesLeft = settle;
            shot.maxWidth = maxWidth;
            shot.path = path;
            shot.clean = clean;
            shot.burst = burst;
            shot.burstIndex = 0;
            shot.stem = path.substr(0, path.size() - 4);
            shot.firstCamera.clear();
        }
        if (clean)
        {
            g_suppressImGuiDraw.store(true);
            render::g_cleanCapture.store(true);   // and no selection outline in the frame
        }

        std::unique_lock<std::mutex> lock(shot.mutex);
        const auto timeout = std::chrono::seconds(15 + settle / 10 + burst / 2);
        if (!shot.changed.wait_for(lock, timeout, [&] { return shot.done; }))
        {
            shot.pending = false;
            g_suppressImGuiDraw.store(false);
            render::g_cleanCapture.store(false);
            return Error("The editor did not present enough frames in time -- is the window "
                "minimised, or is the editor closed?");
        }
        const bool ok = shot.ok;
        const std::string camera = shot.camera;
        const std::string firstCamera = shot.firstCamera;
        lock.unlock();
        if (!ok)
        {
            return Error("The capture failed; the session log says why.");
        }
        if (burst > 1)
        {
            ToolResult result;
            char last[16];
            std::snprintf(last, sizeof(last), "_%03d.png", burst - 1);
            const std::string stem = path.substr(0, path.size() - 4);
            result.text = std::to_string(burst) + " consecutive frames" + (clean ? " without the editor's panels" : "") +
                ", the first " + std::to_string(settle) + " frames after this call arrived: " + stem + "_000.png .. " +
                stem + last + ". Camera of the first: " + firstCamera + ", of the last: " + camera;
            return result;
        }

        std::ifstream file(path, std::ios::binary);
        std::string png((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();
        if (!keep)
        {
            std::remove(path.c_str());
        }
        if (png.size() < 24)
        {
            return Error("The capture produced no image.");
        }
        // Width and height straight from the PNG header, so the text says what the image is.
        const auto be32 = [&](std::size_t at)
        {
            return (static_cast<unsigned>(static_cast<unsigned char>(png[at])) << 24) |
                (static_cast<unsigned>(static_cast<unsigned char>(png[at + 1])) << 16) |
                (static_cast<unsigned>(static_cast<unsigned char>(png[at + 2])) << 8) |
                static_cast<unsigned>(static_cast<unsigned char>(png[at + 3]));
        };
        ToolResult result;
        result.text = std::string(clean ? "The frame without the editor's panels or selection outline (scene + HUD), "
                                        : "The whole editor window, ") +
            std::to_string(be32(16)) + "x" + std::to_string(be32(20)) + ", captured " +
            std::to_string(settle) + " frames after this call arrived." +
            (clean ? "" : " The 3D view is the large pane in the middle; the panels around it are "
                          "the editor's own.") +
            (keep ? " Saved to " + path + "." : "") +
            // The frame's own camera: a frame taken mid-motion (camera.fly / camera.spin) is retaken still from
            // exactly here with set_camera, the reference a temporal filter's lag is measured against.
            (camera.empty() ? "" : " Camera of this frame: " + camera);
        if (sendImage)
        {
            result.pngBase64 = Base64(png);
        }
        return result;
    }

    // ------------------------------------------------------------------ tools

    json ObjectSchema(json properties = json::object(), json required = json::array())
    {
        json schema = { { "type", "object" }, { "properties", std::move(properties) } };
        if (!required.empty())
        {
            schema["required"] = std::move(required);
        }
        return schema;
    }

    json Vec3Schema(const char* description)
    {
        return { { "type", "array" }, { "items", { { "type", "number" } } },
                 { "minItems", 3 }, { "maxItems", 3 }, { "description", description } };
    }

    const char* kCommandDescription =
        "One editor command, in exactly the shape the editor's own model emits: "
        "{\"action\": \"<registry id>\", \"target\": {...}, \"params\": {...}}. `kind` may be "
        "left out. The action ids, what each takes and the exact filter/asset/zone names THIS "
        "level uses are in editor_guide -- read it before the first call.";

    std::string CommandTitle(const std::string& tool, const EditorIntent& intent)
    {
        return intent.action.empty() ? tool : tool + " " + intent.action;
    }

    // What a camera looks like as numbers, the same way round the `--cam-rot` code reads it:
    // yaw = atan2(forward.x, forward.z), pitch = atan2(-forward.y, horizontal length).
    std::string CameraText(const Camera& camera)
    {
        const Math::float3& p = camera.GetPosition();
        const Math::float3& d = camera.GetDirection();
        char text[256];
        std::snprintf(text, sizeof(text),
            "{\"position\":[%.2f,%.2f,%.2f],\"yawDeg\":%.1f,\"pitchDeg\":%.1f,"
            "\"forward\":[%.3f,%.3f,%.3f]}",
            p.x, p.y, p.z, camera.GetYaw() * 180.0f / kPi, camera.GetPitch() * 180.0f / kPi,
            d.x, d.y, d.z);
        return text;
    }

    bool ReadVec3(const json& args, const char* key, Math::float3& out)
    {
        const auto it = args.find(key);
        if (it == args.end() || !it->is_array() || it->size() != 3)
        {
            return false;
        }
        for (const json& value : *it)
        {
            if (!value.is_number())
            {
                return false;
            }
        }
        out = Math::float3((*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>());
        return true;
    }
}

namespace editormcp
{
    namespace
    {
        ImportHost* g_importHost = nullptr; // frame thread only, like every document tool
        DistHost* g_distHost = nullptr;     // the same
        RuntimeHost* g_runtimeHost = nullptr; // the same
        LevelHost* g_levelHost = nullptr; // the same
        PlayHost* g_playHost = nullptr; // the same
        ThumbnailHost* g_thumbnailHost = nullptr; // the same
        ModelHost* g_modelHost = nullptr; // the same
        // Game thread plan G6: calls that read the RENDER half (get_readouts: the exposure, the lights' shadows, VSM,
        // Tessy) run at the hand-over (ServiceHandOver from App's Sync), where both halves may be read.
        std::mutex g_handOverMutex;
        std::vector<std::function<void()>> g_handOverWork;

        // Architecture plan R9.3: editor_guide's last section -- an object's keys in the level file, read from the SAME
        // tables the level loader walks (SceneObjectFactory::StaticMeshKeys / TransparentMeshKeys), so the list cannot
        // fall behind the loader.
        template <class S>
        void ListKeys(std::string& out, const char* type, const schema::Table<S>& table)
        {
            out += std::string("\n") + type + ":\n";
            for (const schema::Key<S>& k : table.keys)
            {
                out += std::string("- ") + k.key;
                if (k.label) { out += std::string(" (") + k.label + ")"; }
                if (k.hint) { out += std::string(": ") + k.hint; }
                out += "\n";
            }
        }

        std::string LevelFileKeysGuide()
        {
            std::string out = "\n\nLEVEL FILE KEYS -- what an object of the level file may say, beside \"type\", \"name\", "
                              "\"position\", \"scale\" and \"mesh\" / \"model\" / \"material(s)\" (a mesh.json's keys fold "
                              "under the object's own, the object wins):\n";
            ListKeys(out, "staticMesh", SceneObjectFactory::StaticMeshKeys());
            ListKeys(out, "transparentMesh", SceneObjectFactory::TransparentMeshKeys());
            return out;
        }

        // Architecture plan R9.0: get_readouts carries the open level's state -- `level` {path, loading, dirty} -- when
        // the editor registered its level host; without one (the gate) the app's answer goes out as it came.
        std::string WithLevelBlock(std::string readouts)
        {
            if (!g_levelHost) { return readouts; }
            nlohmann::json answer = nlohmann::json::parse(readouts, nullptr, false);
            if (answer.is_discarded() || !answer.is_object()) { return readouts; }
            const LevelHost::Status status = g_levelHost->Describe();
            answer["level"] = { { "path", status.path }, { "loading", status.loading }, { "dirty", status.dirty } };
            return answer.dump();
        }
    }

    int HttpRefusal(const HttpRequestHead& head)
    {
        if ((!head.origin.empty() && head.origin != "null" && !IsLocalAuthority(head.origin)) ||
            (!head.host.empty() && !IsLocalAuthority(head.host)))
        {
            return 403;
        }
        if (head.path != "/mcp" && head.path != "/mcp/")
        {
            return 404;
        }
        // POST only. GET would open a stream for messages the server starts, and this one
        // never starts any; DELETE ends a session, and there are none to end.
        if (head.method != "POST")
        {
            return 405;
        }
        // The page's way in (the localhost rule, the third time): only a declared JSON body is read.
        if (!IsJsonContentType(head.contentType))
        {
            return 415;
        }
        return 0;
    }

    void ServiceHandOver()
    {
        std::vector<std::function<void()>> work;
        {
            std::lock_guard<std::mutex> lock(g_handOverMutex);
            work.swap(g_handOverWork);
        }
        for (std::function<void()>& item : work) { item(); }
    }

    void SetImportHost(ImportHost* host)
    {
        g_importHost = host;
    }

    void SetDistHost(DistHost* host)
    {
        g_distHost = host;
    }

    void SetThumbnailHost(ThumbnailHost* host)
    {
        g_thumbnailHost = host;
    }

    void SetPlayHost(PlayHost* host)
    {
        g_playHost = host;
    }

    void SetModelHost(ModelHost* host)
    {
        g_modelHost = host;
    }

    void SetLevelHost(LevelHost* host)
    {
        g_levelHost = host;
    }

    void SetRuntimeHost(RuntimeHost* host)
    {
        g_runtimeHost = host;
    }

    json ToolList()
    {
        return json::array({
            {
                { "name", "editor_guide" },
                { "description",
                  "Everything the editor knows how to do and what the OPEN level contains: "
                  "every action with its parameters, every query, the exact filter/asset/zone/"
                  "setting names this level uses, and the grammar the local model is held to. "
                  "It is the local model's own system prompt, rebuilt from the live document, "
                  "so it is never stale. Read it first; read it again after anything that "
                  "adds names (a new zone, a spawn of a new kind, a rename)." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "run_action" },
                { "description",
                  "Run ONE editor action on the open level: spawn, delete, move, rotate, "
                  "scale, randomizeRotation, group, rename, setColor, traceZone, createZone, "
                  "thin, align, distribute, snap, isolate, select, frame and the rest -- "
                  "editor_guide lists them all. It goes through the editor's own resolver, so "
                  "it is refused with a reason rather than half-applied, lands as ONE undo "
                  "entry, and answers with the same status line the person sees (\"Spawned 143 "
                  "... into Rocks; asked for 200; too crowded: ...\"). It shows up in the "
                  "person's command bar as it happens. It never saves the level; save_level "
                  "does, and only when the person asked for it." },
                { "inputSchema", ObjectSchema({ { "command", {
                    { "type", "object" }, { "description", kCommandDescription } } } },
                    json::array({ "command" })) },
            },
            {
                { "name", "preview_action" },
                { "description",
                  "What run_action WOULD do, without doing it: how many objects the target "
                  "reaches and in which groups, or why it would be refused. Worth it before "
                  "anything destructive and for checking that a filter reaches what you "
                  "meant." },
                { "inputSchema", ObjectSchema({ { "command", {
                    { "type", "object" }, { "description", kCommandDescription } } } },
                    json::array({ "command" })) },
            },
            {
                { "name", "query" },
                { "description",
                  "Ask the level questions that change nothing -- bounds of a filter, the "
                  "water level, ground height at a point, what is selected, what the camera is "
                  "looking at, a summary of what is in the level. `ask` is a list, "
                  "[{\"query\": \"bounds\", \"target\": {\"filter\": [\"models/tent/tent.mesh.json\"]}}, "
                  "{\"query\": \"waterLevel\"}], answered in one JSON object keyed by query. "
                  "editor_guide lists the queries and what each takes." },
                { "inputSchema", ObjectSchema({ { "ask", {
                    { "type", "array" }, { "items", { { "type", "object" } } },
                    { "description", "the questions, each {query, target?, params?}" } } } },
                    json::array({ "ask" })) },
            },
            {
                { "name", "physics_raycast" },
                { "description",
                  "A ray against the physics world (docs/physics_plan.md): what collides, so no leaves; the first surface along it, front or "
                  "back. Answers the object, the point, the normal and the distance. Far cheaper than `query lookingAt`, which walks triangles." },
                { "inputSchema", ObjectSchema({
                    { "origin", { { "type", "array" }, { "description", "[x, y, z]" } } },
                    { "direction", { { "type", "array" }, { "description", "[x, y, z]; normalised here" } } },
                    { "maxDistance", { { "type", "number" }, { "description", "metres, default 1000" } } } }) },
            },
            {
                { "name", "pick" },
                { "description",
                  "The viewport's click-to-select, without the mouse: a pick at a point of the screen through the object-id "
                  "channel the G-buffer and the forward passes write (the editor's own picking road). The frame in flight reads "
                  "the id under the point back and the viewport selects that object -- or clears the selection on empty "
                  "space -- a frame or two later, as a click does; read the result with `query` (selection). Refused while "
                  "another pick is in flight." },
                { "inputSchema", ObjectSchema({
                    { "u", { { "type", "number" }, { "description", "0..1 across the display, left to right" } } },
                    { "v", { { "type", "number" }, { "description", "0..1 down the display, top to bottom" } } } },
                    json::array({ "u", "v" })) },
            },
            {
                { "name", "get_camera" },
                { "description", "Where the editor's camera is and which way it faces." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "set_camera" },
                { "description",
                  "Put the camera somewhere, so a screenshot shows what you want to look at. "
                  "Give `lookAt` to aim at a point (the easy way) -- or \"sun\" / \"moon\" to face the "
                  "sky's sun or moon wherever the time of day has it, with offsetYawDeg/offsetPitchDeg to "
                  "put it off-centre -- or yawDeg/pitchDeg; with none it keeps its heading, and without "
                  "`position` its place. It moves the person's view too, and they will see it move "
                  "-- so move it when you need to look, not for fun. A jump is a camera CUT (every "
                  "temporal history restarts); `cut: false` makes it a very fast move instead, the way "
                  "a person's dash looks to the renderer -- follow it with screenshot `burst` to watch "
                  "the histories adapt frame by frame." },
                { "inputSchema", ObjectSchema({
                    { "position", Vec3Schema("world position [x, y, z]; y is up (default: where it is)") },
                    { "lookAt", { { "description",
                        "a world point to face [x, y, z], or the string \"sun\" or \"moon\"" } } },
                    { "offsetYawDeg", { { "type", "number" },
                        { "description", "with lookAt \"sun\"/\"moon\": turn the view this far RIGHT of it" } } },
                    { "offsetPitchDeg", { { "type", "number" },
                        { "description", "with lookAt \"sun\"/\"moon\": tilt the view this far BELOW it" } } },
                    { "yawDeg", { { "type", "number" },
                        { "description", "heading, 0 = +z, 90 = +x" } } },
                    { "pitchDeg", { { "type", "number" },
                        { "description", "positive looks DOWN" } } },
                    { "cut", { { "type", "boolean" },
                        { "description", "restart every temporal history (default true); false = a fast move "
                                         "the histories follow" } } } }) },
            },
            {
                { "name", "screenshot" },
                { "description",
                  "A picture of the editor window as it is now, a few frames after the call so "
                  "the last change is drawn. The way to see whether what you placed looks "
                  "right. Point the camera first with set_camera. For MEASURING a look (an A/B "
                  "of set_settings variants, a diff against a headless --shot): `clean` drops "
                  "the editor's panels (scene + HUD only), `path` keeps the full-size PNG there "
                  "and sends no picture back unless `image`, `settleFrames` ~60 lets exposure, "
                  "the temporal filters and the clouds settle after a change. The reply names the "
                  "captured frame's camera (position, yawDeg, pitchDeg at full precision): a frame "
                  "taken while set_settings camera.fly / camera.spin move the camera is retaken still "
                  "from there with set_camera -- the reference a temporal filter's lag is measured "
                  "against." },
                { "inputSchema", ObjectSchema({
                    { "maxWidth", { { "type", "integer" },
                        { "description", "downscale to at most this many pixels wide, 320-3840; "
                                         "0 = full size (default 1280, or full size with `path`)" } } },
                    { "path", { { "type", "string" },
                        { "description", "keep the PNG at this .png path (relative = the repo root)" } } },
                    { "image", { { "type", "boolean" },
                        { "description", "send the picture back too (default: true without `path`, "
                                         "false with it)" } } },
                    { "clean", { { "type", "boolean" },
                        { "description", "the frame without the editor's panels or the selection outline (default false)" } } },
                    { "settleFrames", { { "type", "integer" },
                        { "description", "frames to wait before the capture, 1-600 (default 6)" } } },
                    { "burst", { { "type", "integer" },
                        { "description", "capture this many CONSECUTIVE frames (1-240, default 1) as "
                                         "<path stem>_000.png ...; needs `path`, sends no picture" } } } }) },
            },
            {
                { "name", "ui" },
                { "description",
                  "Drive the editor's ImGui as a person does -- a menu, a context menu, a modal, a tab, a hotkey -- one "
                  "frame at a time (architecture plan R21.3). `items` lists what the last frame drew in `window`: each "
                  "item's label, window and rect (buttons, menu items, selectables, tree nodes, tabs, checkboxes, inputs; "
                  "plain text is no item; a combo is listed only with `all`, unlabelled -- ImGui gives it no label -- but "
                  "a click by its label finds it), plus what is focused, hovered and open. `click` finds the item by its label "
                  "(the part before ## is enough) in `window` (its title as shown -- \"Level Editor\", an unsaved edit's \" *\" "
                  "aside -- its ### id or the full name `items` lists, a parent of a child window, \"popup\" for an open menu "
                  "or popup, empty = anywhere), brings that window to the front, moves the mouse onto it, checks it is "
                  "what is under the mouse -- else it refuses, names what is there and presses nothing (a docked window never "
                  "comes in front of a floating one) -- and clicks `button` (`double` for a "
                  "double-click); the answer names what is open after it and the labels of the open popups. `hover` holds "
                  "the mouse on an item `seconds` (default 0.5: ImGui opens a submenu on hover after 0.30 s of stillness, "
                  "a delayed tooltip after 0.40 s) and at least `frames` frames; `scroll` turns the wheel `wheel` notches (> 0 up, default -5) "
                  "over one, and names what its window shows then -- the way to an item scrolled out of view. `key` presses a chord as the keyboard does (\"ctrl+z\", "
                  "\"escape\", \"f2\", \"delete\"); `type` types text into the active input. The mouse leaves the window "
                  "after each call unless `park` is false. A docked window behind another tab draws nothing: click its tab "
                  "first. It is the person's editor: a click does what theirs does -- never Save, never a file write the "
                  "owner did not ask for." },
                { "inputSchema", ObjectSchema({
                    { "action", { { "type", "string" }, { "enum", { "items", "click", "hover", "scroll", "key", "type" } } } },
                    { "window", { { "type", "string" },
                        { "description", "ImGui window name (\"Content Browser\", \"Level Editor\"), \"popup\", or empty" } } },
                    { "label", { { "type", "string" }, { "description", "click / hover: the item's label" } } },
                    { "index", { { "type", "integer" }, { "description", "which of several items with that label (from 0)" } } },
                    { "button", { { "type", "string" }, { "enum", { "left", "right", "middle" } } } },
                    { "double", { { "type", "boolean" } } },
                    { "seconds", { { "type", "number" }, { "description", "hover: how long to hold the mouse there (default 0.5)" } } },
                    { "frames", { { "type", "integer" }, { "description", "hover: and at least this many frames (default 40)" } } },
                    { "wheel", { { "type", "number" }, { "description", "scroll: wheel notches, > 0 up (default -5)" } } },
                    { "keys", { { "type", "string" }, { "description", "key: a chord, e.g. ctrl+z, ctrl+shift+s, escape, f2" } } },
                    { "text", { { "type", "string" }, { "description", "type: the characters" } } },
                    { "match", { { "type", "string" }, { "description", "items: only labels containing this (any case)" } } },
                    { "all", { { "type", "boolean" }, { "description", "items: also unlabelled and clipped items" } } },
                    { "limit", { { "type", "integer" }, { "description", "items: at most this many (default 300)" } } },
                    { "focus", { { "type", "boolean" }, { "description", "click / hover: bring the window to the front (default true)" } } },
                    { "park", { { "type", "boolean" }, { "description", "move the mouse off the window afterwards (default true)" } } } }) },
            },
            {
                { "name", "set_settings" },
                { "description",
                  "Change the running scene's settings the way `--set` does, through the SAME name "
                  "table (bloom.*, exposure.*, color.*, cloud.*, fog.*, sky.*, tod.*, light.*, "
                  "cloudTrace.*, frame.* ... -- the settings registry, app/settings/*SettingRows.cpp; "
                  "get_settings reads them). For A/B'ing a look without "
                  "relaunching: set, screenshot {clean, path, settleFrames}, reset_settings, next. "
                  "TRANSIENT: it does not touch the document (no undo entry, nothing to save) and "
                  "an Inspector edit of the same object re-applies the document over it. The "
                  "exposure re-meters from scratch afterwards unless `resetExposure` is false. "
                  "Answers which names were applied and which are unknown." },
                { "inputSchema", ObjectSchema({
                    { "set", { { "type", "string" },
                        { "description", "\"name:value;name:value\", exactly --set's syntax" } } },
                    { "resetExposure", { { "type", "boolean" },
                        { "description", "re-meter the exposure from scratch (default true)" } } } },
                    json::array({ "set" })) },
            },
            {
                { "name", "reset_settings" },
                { "description",
                  "Undo set_settings: every name it changed since the last reset goes back to the "
                  "value it had before (project-wide switches too -- cloudTrace.*, frame.*, vsm.* ...; "
                  "a name without a reader stays as set and the answer names it), the graphics levels "
                  "take those names back, and then the scene's settings are re-applied from what the "
                  "open DOCUMENT says (the level as edited, unsaved edits included): time of day, "
                  "camera exposure, colour, GTAO, height fog, bloom, sky atmosphere, clouds and the "
                  "ocean's look, and fog.debugView / fog.skyAlongView back to 0." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "get_settings" },
                { "description",
                  "Read the running scene's settings by their --set names: \"a.b;c.d\", or a prefix "
                  "ending in '.' or '*' (\"vsm.\", \"cloud.view*\") for every name under it. Answers "
                  "{\"values\": {name: value}, \"unreadable\": [...], \"unknown\": [...]} -- unreadable = "
                  "a name the table knows but cannot read back (an action, each boat's own vessel.*)." },
                { "inputSchema", ObjectSchema({
                    { "names", { { "type", "string" },
                        { "description", "\"name;name;prefix.\" -- names or prefixes, ';'-separated" } } } },
                    json::array({ "names" })) },
            },
            {
                { "name", "get_readouts" },
                { "description",
                  "What the renderer measured on the latest read-back frame: the metered and the "
                  "adapted EV100, the pre-exposure, the sun probe's disc colour (pre-exposed) and "
                  "visible share, the frame rate. The numbers behind a look, without a picture. "
                  "`localShadows` lists every spot / point light holding a shadow slot or being faded "
                  "as [lightIndex, slot (-1 = none), fade 0..1, resolution, atlasPage, x, y] (UE's shadow fade and size by "
                  "on-screen radius: a spot's square, a point's cube face). "
                  "`vsmPages` is VSM's page sample as Developer Controls > VSM draws it (requested, resident, new, "
                  "failed, per mip level, the pool's pages with an owner; every 30 frames, a few frames old): "
                  "`valid` false until the first sample after VSM is allocated, and again after it is released. "
                  "`vsmHzb` is its pages' two-pass HZB cull (vsm.hzbCull): `on` this frame, and of a frame a few "
                  "back the pairs it deferred, those pass B drew and those past the list. "
                  "`vsmHistory` is what its page render's history decided last frame: every page redrawn (forceAll), "
                  "the wind's levels, the levels that took the wind's pose (windTickMask), the wind's reach (0 = no "
                  "page needs the wind) and the views whose matrix changed (viewsDirty). "
                  "`history` adds that many of the newest frames, one row EACH (frame, adapted and "
                  "metered EV100, pre-exposure, pixel-probe mean rgb and max luminance, sun-probe "
                  "luminance) -- how a flicker is read: two calls land ~10 frames apart." },
                { "inputSchema", ObjectSchema({
                    { "history", { { "type", "integer" },
                        { "description", "per-frame rows to add, newest last, 0-512 (default 0)" } } } }) },
            },
            {
                { "name", "get_profile" },
                { "description",
                  "The profiler's rows, the same the HUD overlay shows: per GPU pass and CPU scope its "
                  "running average (EMA, ms) and its max since the last reset, and how many times it ran "
                  "last frame. `filter` keeps the names containing it (case-insensitive). `reset: true` "
                  "restarts the maxima after reading, so the next call's max is the worst frame between "
                  "the two -- how a stall or a per-frame rebuild is caught while something animates." },
                { "inputSchema", ObjectSchema({
                    { "filter", { { "type", "string" }, { "description", "substring of the scope names to keep" } } },
                    { "reset", { { "type", "boolean" }, { "description", "restart the maxima after reading" } } } }) },
            },
            {
                { "name", "get_memory" },
                { "description",
                  "Who holds the memory, now: the process (private, working set, mimalloc's own commit, the "
                  "NT heaps, operator new calls per frame, live allocations), the adapter (VRAM local / "
                  "budget / non-local), and the GPU census -- every resource, descriptor heap and query heap "
                  "the engine created, by owner tag (frame.gbuffer, bloom, shadow.vsm, rt.as, tex.stream, ...), "
                  "local and non-local MB, plus `untracked` (VRAM the engine did not create: driver, DLSS). "
                  "`top` lists the largest GPU objects by name (default 20, 0-500); `filter` keeps tags and "
                  "objects whose name contains it. `snapshot: \"A\"` saves the current state as A; "
                  "`diff: \"A\"` answers the change since A, per tag (Unreal Insights' Size A / Size B / Diff) "
                  "-- the diff is taken before the snapshot, so {diff:\"A\", snapshot:\"A\"} reads \"since the "
                  "last call\". `report: true` also writes the full memory report (every object) into the "
                  "session log. On this machine private counts the VRAM a second time (write-combined "
                  "mappings), so read CPU memory as mimalloc + NT heaps, not private." },
                { "inputSchema", ObjectSchema({
                    { "filter", { { "type", "string" }, { "description", "substring of tag or object names to keep" } } },
                    { "top", { { "type", "integer" }, { "description", "largest GPU objects to list, 0-500 (default 20)" } } },
                    { "snapshot", { { "type", "string" }, { "description", "save the current state under this label" } } },
                    { "diff", { { "type", "string" }, { "description", "answer the change since the snapshot with this label" } } },
                    { "report", { { "type", "boolean" }, { "description", "also write the full report into the session log" } } } }) },
            },
            {
                { "name", "developer_controls" },
                { "description",
                  "Open Developer Controls (F1) on a tab, as --dev-tab does at boot, so a screenshot shows that tab without a "
                  "relaunch; without `tab` (or \"\") the window closes. The label is matched case-insensitively, or by its "
                  "first word (\"aa\" for \"AA / Scale\"). The answer names every tab; an unknown label is refused and the "
                  "window stays as it was. It is the person's window too: close it when done." },
                { "inputSchema", ObjectSchema({
                    { "tab", { { "type", "string" },
                        { "description", "the tab's label (gi, fog, lod, contact, tessy, physics, streaming, bindings, ...); \"\" closes" } } } }) },
            },
            {
                { "name", "undo" },
                { "description",
                  "Undo the newest entry on the editor's undo stack -- WHOEVER made it, you or "
                  "the person. The answer names what was undone. One entry per call, the same "
                  "as Ctrl+Z." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "thumbnails" },
                { "description",
                  "Bake the Content Browser thumbnails of the named assets (mesh.json, material, texture) "
                  "exactly as the browser does -- the same cache, the same preview renderer, the level's "
                  "skybox as the environment -- also while the browser is hidden behind another tab (it "
                  "bakes only what it draws). Returns at once with each asset's state; call again until "
                  "every one is `ready` (a few frames each, one at a time), then `png` is the cached file "
                  "under editor_cache/thumbnails. An up-to-date cached PNG answers `ready` straight away." },
                { "inputSchema", ObjectSchema({
                    { "assets", { { "type", "array" }, { "items", { { "type", "string" } } },
                        { "description", "asset paths as the registry knows them, e.g. models/box/box.mesh.json" } } } }) },
            },
            {
                { "name", "list_staging" },
                { "description",
                  "What import_staging/ holds, as the editor's Import window sees it: each "
                  "folder's name, kind (mesh / textureSet / skybox), triangle and material "
                  "summary, longest side in metres, how many top-level nodes it could be split "
                  "into, its license line, and whether it is already in the project." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "import_asset" },
                { "description",
                  "Import one MESH folder from import_staging/ into the project, exactly as the "
                  "Import window's Import button does: textures to DDS, geometry baked with LODs, "
                  "models/<name>/<name>.mesh.json written, a CREDITS.md entry added. It WRITES FILES "
                  "(models/, data/materials/, CREDITS.md) and is not undoable -- only import what "
                  "the person asked for. It returns at once; the work runs in the background, "
                  "one import at a time, and finishes only while the Import window is open (this "
                  "opens it). Poll import_status. `targetSizeM` normalises the longest side to "
                  "that many metres inside the vertices (0 or absent keeps the source size -- "
                  "check longestSideM in list_staging first, Sketchfab sources are often in "
                  "centimetres); `split` makes one asset per top-level node, "
                  "models/<name>/<name>_node_<node>.mesh.json. Each glTF material is read as a LEAF CARD "
                  "(foliage shading, wind sway) when it is a two-sided alpha cutout whose cutout "
                  "removes 20 % or more of its surface, otherwise as a SURFACE (lit opaque, rigid); "
                  "the answer lists every material with its verdict and the measurement. `surfaces` "
                  "overrides it by material name, and also switches an already-imported asset's "
                  "wind slot and material shading -- the Import window's per-material choice." },
                { "inputSchema", ObjectSchema({
                    { "name", { { "type", "string" },
                        { "description", "the folder name under import_staging/" } } },
                    { "targetSizeM", { { "type", "number" },
                        { "description", "longest side in metres after import; 0 = keep" } } },
                    { "split", { { "type", "boolean" },
                        { "description", "one asset per top-level node (default false)" } } },
                    { "surfaces", { { "type", "object" },
                        { "additionalProperties", { { "type", "string" }, { "enum", json::array({ "leaf", "surface" }) } } },
                        { "description", "glTF material name -> \"leaf\" or \"surface\"; unnamed "
                                         "materials take the measured verdict" } } } },
                    json::array({ "name" })) },
            },
            {
                { "name", "play" },
                { "description",
                  "Start the play session, as the editor's Play does (UE's Play In Editor): the panels go, the world "
                  "simulates, the player stands at the level's Player Start, or falls from the camera without one. The "
                  "person's mouse stays theirs: drive the player with set_settings player.testMoveX / testMoveZ (-1..1, the "
                  "world's axes) / testJump / testCrouch / testSprint, read get_readouts' block `player`. While it plays the "
                  "level cannot be edited: run_action (but keepSimulation), undo, save_level and import_asset are refused. Reading, "
                  "screenshots and set_settings work; open_level ends the session. It starts at this frame's end." },
                { "inputSchema", ObjectSchema({
                    { "fromCamera", { { "type", "boolean" },
                        { "description", "start from the camera even with a Player Start (default false)" } } } }) },
            },
            {
                { "name", "stop" },
                { "description",
                  "Stop the play session: every body back where the level has it, the camera where it stood, the panels as "
                  "they were. Nothing of it is in the level, unless keepSimulation was asked for." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "race_bots" },
                { "description",
                  "A bots' race on one of the level's courses, as the Inspector's course section \"Race N bots\" starts it: Play "
                  "starts, a boat of each named kind (1 to 4 places; a kind is the asset of a level boat that carries \"raceBot\" -- "
                  "the race makes its OWN copies, the boats at the shore stay where they are) is made on the course's grid, the "
                  "fastest in front, each bot at its level, and the race runs after the countdown; its boats go when it is over. The "
                  "chase camera on `camera`. In Play, Tab (a person's) moves the camera on, V its view; set_settings race.watch:<grid "
                  "place> / camera.boatView:0|1|2 do it for a script. get_readouts' block race follows it." },
                { "inputSchema", ObjectSchema({
                    { "track", { { "type", "string" },
                        { "description", "the course: its raceTrack name, \"\" or \"classic\" = the level's first (default)" } } },
                    { "laps", { { "type", "integer" }, { "description", "1-20 (default race.laps)" } } },
                    { "boats", { { "type", "array" },
                        { "items", { { "type", "object" }, { "properties", {
                            { "kind", { { "type", "string" }, { "description", "the kind of boat: its asset's name (\"police_boat\") or mesh.json path" } } },
                            { "level", { { "type", "string" }, { "enum", json::array({ "easy", "medium", "hard" }) } } } } } } },
                        { "description", "the grid's places; absent = four, the fleet's kinds in turn, at `level`" } } },
                    { "level", { { "type", "string" }, { "enum", json::array({ "easy", "medium", "hard" }) },
                        { "description", "a place's level when it names none (default hard)" } } },
                    { "camera", { { "description", "the place the camera chases: 1-4, or a kind (its first place); absent = none" } } } }) },
            },
            {
                { "name", "model" },
                { "description",
                  "The Command Bar's local model (llama-server) as a person drives it. status: the server (up, started by this "
                  "editor or found), busy, the panel's status line, the box's last outcome and the model's last raw answer -- "
                  "poll it until busy is false. ask {phrase}: the phrase goes down the box exactly as typed (--chat's road) from "
                  "this frame's end; a command comes back as a preview waiting for Run. run: press Run on that preview (one undo "
                  "entry; nothing is saved). stop: the panel's \"Stop server\" -- whatever serves the endpoint, started here or "
                  "not. The model's settings (on, endpoint, keepServerAfterExit) are the editor's own (editor_state.json)." },
                { "inputSchema", ObjectSchema({
                    { "action", { { "type", "string" }, { "enum", json::array({ "status", "ask", "run", "stop" }) } } },
                    { "phrase", { { "type", "string" }, { "description", "ask: what a person would type into the box" } } } },
                    json::array({ "action" })) },
            },
            {
                { "name", "save_level" },
                { "description",
                  "Save the open level to its file, exactly as Ctrl+S writes it (the editor's own "
                  "serializer): every unsaved edit -- yours and the person's -- goes to disk. Call it "
                  "ONLY when the person asked you to save; otherwise edits stay theirs to keep or "
                  "discard. Refused when the level has no file yet (Save As is the person's). The "
                  "editor camera's per-level state is not saved with it: set_camera moved it for "
                  "screenshots." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "open_level" },
                { "description",
                  "Open another level file, as File > Open does: the load runs at the next frame -- poll "
                  "get_camera or editor_guide until they answer from the new level. Refused while the open "
                  "level has unsaved edits unless discardChanges is true (those edits are the person's: ask "
                  "first). For a check across levels; take the person back to their level when done." },
                { "inputSchema", ObjectSchema({
                    { "path", { { "type", "string" },
                        { "description", "the level file, e.g. data/levels/demo.json" } } },
                    { "discardChanges", { { "type", "boolean" },
                        { "description", "open even with unsaved edits, which are lost (default false)" } } } },
                    json::array({ "path" })) },
            },
            {
                { "name", "import_status" },
                { "description",
                  "Whether an import is running, its texture progress, the Import window's "
                  "status line (\"Imported <name> ...\" or \"Import FAILED ... see "
                  "asset_import.log\"), and the name of the last import that finished." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "build_dist" },
                { "description",
                  "Starts a distribution build (docs/distribution_build_plan.md §8): tools/build_dist.py with a profile "
                  "(tools/dist/<name>.json) -- the Build Distribution window's road, one build at a time. mode: check (the "
                  "dependency walk and its report, seconds), record (Release runs -> shader_list.txt, minutes), content (cook + "
                  "the folder from the Shipping exe as built, ~1 min), full (MSBuild Cook + Shipping first). levels / bootLevel / "
                  "version / encrypt override the profile for this build, overrideLicences: true ships the assets a profile with "
                  "strictLicences refuses (release: no known licence in CREDITS.md; a warning each, listed in the report) -- only "
                  "when the person asked; flavour picks the exe: shipping (the game) or development "
                  "(the same packaged game with Developer Controls and the whole command line, folder <product>-<version>-dev, "
                  "never encrypted). Refused while the level plays, while a build runs, for a "
                  "level that is not a file, a bootLevel outside levels. Answers {id}; poll build_dist_status. content / full write "
                  "dist/ and the record mode rewrites tools/dist/*.txt: only when the person asked." },
                { "inputSchema", ObjectSchema({
                    { "profile", { { "type", "string" }, { "description", "a profile name in tools/dist (default test)" } } },
                    { "mode", { { "type", "string" }, { "description", "check | record | content | full (default check)" } } },
                    { "levels", { { "type", "array" }, { "items", { { "type", "string" } } },
                        { "description", "the shipped levels, e.g. [\"data/levels/wind_test.json\"] (default: the profile's)" } } },
                    { "bootLevel", { { "type", "string" }, { "description", "the level the build starts in (one of levels)" } } },
                    { "version", { { "type", "string" }, { "description", "e.g. 0.1.1 (default: the profile's)" } } },
                    { "encrypt", { { "type", "boolean" }, { "description", "false = this build unencrypted" } } },
                    { "overrideLicences", { { "type", "boolean" },
                        { "description", "true = this build ships assets without a known licence (the profile's strictLicences kept)" } } },
                    { "flavour", { { "type", "string" },
                        { "description", "shipping | development (default: the profile's, else shipping)" } } } }) },
            },
            {
                { "name", "build_dist_cancel" },
                { "description",
                  "Cancels the running distribution build: its whole process tree (python, MSBuild, the cook, the staged game) "
                  "ends; nothing reaches the output folder (it is built in .dist_tmp and renamed only when finished)." },
                { "inputSchema", ObjectSchema() },
            },
            {
                { "name", "build_dist_status" },
                { "description",
                  "The distribution build's state: running, stage, fraction, the stages' times, errors, the last 12 events and, "
                  "when it is done, the folder / zip / report / version / bytes. id: build_dist's (0 = the last)." },
                { "inputSchema", ObjectSchema({ { "id", { { "type", "integer" } } } }) },
            },
        });
    }

    std::optional<json> HandleMessage(const json& message, ToolHost& host)
    {
        const auto reply = [&](json result) -> json
        {
            return { { "jsonrpc", "2.0" }, { "id", message.value("id", json()) },
                     { "result", std::move(result) } };
        };
        const auto fail = [&](int code, const std::string& text) -> json
        {
            return { { "jsonrpc", "2.0" },
                     { "id", message.is_object() ? message.value("id", json()) : json() },
                     { "error", { { "code", code }, { "message", text } } } };
        };

        if (!message.is_object())
        {
            return fail(-32600, "a JSON-RPC message is an object");
        }
        const std::string method = message.value("method", "");
        // No id: a notification -- `notifications/initialized` and friends -- which is answered
        // with nothing. No method: a reply to a request this server never sends.
        if (!message.contains("id") || method.empty())
        {
            return std::nullopt;
        }

        const json params = message.value("params", json::object());
        if (method == "initialize")
        {
            // Whatever version the client speaks: this server uses nothing but tools, which
            // every published revision has in the same shape.
            const std::string version = params.is_object()
                ? params.value("protocolVersion", std::string("2025-06-18"))
                : std::string("2025-06-18");
            return reply({
                { "protocolVersion", version },
                { "capabilities", { { "tools", { { "listChanged", false } } } } },
                { "serverInfo", { { "name", "test_cube-editor" }, { "version", "1.0" } } },
                { "instructions",
                  "This is the test_cube level editor, live. Call editor_guide first: it is the "
                  "complete list of what the editor can do and of the names the open level uses. "
                  "Then run_action / preview_action to edit, query to ask, set_camera + "
                  "screenshot to look. Every edit is one undo entry and appears in the person's "
                  "command bar. Edits stay unsaved until save_level, which writes the level as "
                  "Ctrl+S does -- call it only when the person asked you to save." },
            });
        }
        if (method == "ping")
        {
            return reply(json::object());
        }
        if (method == "tools/list")
        {
            return reply({ { "tools", ToolList() } });
        }
        if (method == "tools/call")
        {
            const std::string name = params.is_object() ? params.value("name", "") : "";
            bool known = false;
            for (const json& tool : ToolList())
            {
                known = known || tool.value("name", "") == name;
            }
            if (!known)
            {
                return fail(-32602, "no tool called '" + name + "'");
            }
            const json arguments = params.is_object()
                ? params.value("arguments", json::object()) : json::object();
            const ToolResult result = host.Call(name, arguments);
            json content = json::array({ { { "type", "text" }, { "text", result.text } } });
            if (!result.pngBase64.empty())
            {
                content.push_back({ { "type", "image" }, { "data", result.pngBase64 },
                                    { "mimeType", "image/png" } });
            }
            return reply({ { "content", std::move(content) }, { "isError", result.isError } });
        }
        return fail(-32601, "no method '" + method + "'");
    }

    ToolResult RunDocumentTool(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        const std::string& name,
        const json& arguments,
        CallRecord& outRecord)
    {
        outRecord = CallRecord{};
        outRecord.title = name;
        EditorContext& ctx = actionCtx.editor;

        if (name == "play" || name == "stop")
        {
            if (!g_playHost)
            {
                return Error("There is no running app here to play in.");
            }
            const bool play = name == "play";
            ToolResult result;
            if (play == g_playHost->Playing())
            {
                result.text = play ? "Already playing." : "Not playing.";
                return result;
            }
            g_playHost->Request(play, arguments.is_object() && arguments.value("fromCamera", false));
            result.text = play ? "Playing from this frame's end. get_readouts: block player." : "Stopped at this frame's end: the bodies and the camera back.";
            outRecord.verdict = result.text;
            outRecord.show = true;
            return result;
        }
        if (name == "model")
        {
            if (!g_modelHost) { return Error("There is no Command Bar model here (this host has none)."); }
            const std::string action = arguments.is_object() && arguments.contains("action") && arguments["action"].is_string()
                ? arguments["action"].get<std::string>() : std::string();
            ToolResult result;
            if (action == "status")
            {
                const ModelHost::Status s = g_modelHost->Describe();
                result.text = json{ { "configured", s.configured }, { "warmed", s.warmed }, { "busy", s.busy },
                                    { "serverUp", s.serverUp }, { "ownsServer", s.ownsServer },
                                    { "previewAwaitsRun", s.previewAwaitsRun }, { "askPending", s.askPending },
                                    { "serverLine", s.serverLine }, { "boxStatus", s.boxStatus },
                                    { "lastAnswer", s.lastAnswer.substr(0, 4000) } }.dump();
                return result;
            }
            if (action == "ask")
            {
                const std::string phrase = arguments.contains("phrase") && arguments["phrase"].is_string()
                    ? arguments["phrase"].get<std::string>() : std::string();
                if (phrase.empty()) { return Error("ask needs a phrase."); }
                g_modelHost->Ask(phrase);
                result.text = "Sent down the Command Bar from this frame's end: \"" + phrase + "\". Poll model {action: status} "
                              "until busy is false; a command waits for run.";
            }
            else if (action == "run")
            {
                std::string status;
                const bool ran = g_modelHost->RunPreview(status);
                result.text = ran ? "Run pressed: " + status : "No preview waits for Run.";
                result.isError = !ran;
            }
            else if (action == "stop")
            {
                std::string status;
                const bool stopped = g_modelHost->StopServer(status);
                result.text = (stopped ? "Stop server: " : "Stop server refused: ") + status;
                result.isError = !stopped;
            }
            else
            {
                return Error("model's action is one of status, ask, run, stop.");
            }
            outRecord.verdict = result.text;
            outRecord.failed = result.isError;
            outRecord.show = true;
            return result;
        }
        if (name == "race_bots")
        {
            if (!g_playHost) { return Error("There is no running app here to race in."); }
            if (g_playHost->Playing()) { return Error("The level is playing: call stop first (a bots' race starts its own session)."); }
            const json args = arguments.is_object() ? arguments : json::object();
            std::string track = args.value("track", std::string());
            if (track == "classic") { track.clear(); }
            const auto levelOf = [](const std::string& text, int fallback)
            {
                return text == "easy" ? 0 : text == "medium" ? 1 : text == "hard" ? 2 : fallback;
            };
            const int level = levelOf(args.value("level", std::string("hard")), 2);
            // The places: kinds of boat of the fleet (the assets of the boats that carry raceBot), by their name or path.
            const std::vector<std::string> fleet = editorrace::RaceFleet(ctx.document);
            const auto kindOf = [&](const std::string& kind) -> std::string
            {
                for (const std::string& asset : fleet)
                {
                    if (asset == kind || editorrace::KindName(asset) == kind) { return asset; }
                }
                return std::string();
            };
            std::string known;
            for (const std::string& asset : fleet) { known += (known.empty() ? "" : ", ") + ("'" + editorrace::KindName(asset) + "'"); }
            std::vector<editorrace::BotRacePick> picks;
            if (args.contains("boats") && args["boats"].is_array())
            {
                for (const json& item : args["boats"])
                {
                    const std::string kind = item.is_string() ? item.get<std::string>() : item.is_object() ? item.value("kind", item.value("name", std::string())) : std::string();
                    const std::string asset = kindOf(kind);
                    if (asset.empty()) { return Error("No kind of boat '" + kind + "' in the fleet. The level's: " + (known.empty() ? "none" : known) + "."); }
                    picks.push_back(editorrace::BotRacePick{ asset, item.is_object() ? levelOf(item.value("level", std::string()), level) : level });
                }
            }
            else
            {
                for (std::size_t i = 0; i < 4 && !fleet.empty(); ++i) { picks.push_back(editorrace::BotRacePick{ fleet[i % fleet.size()], level }); }
            }
            // The camera: a place on the grid (1-4), or the first place of a kind.
            int watch = -1;
            if (args.contains("camera") && args["camera"].is_number_integer()) { watch = args["camera"].get<int>() - 1; }
            else if (args.contains("camera") && args["camera"].is_string() && !args["camera"].get<std::string>().empty())
            {
                const std::string asset = kindOf(args["camera"].get<std::string>());
                for (std::size_t i = 0; i < picks.size() && watch < 0; ++i) { watch = picks[i].asset == asset ? static_cast<int>(i) : -1; }
                if (watch < 0) { return Error("No place of '" + args["camera"].get<std::string>() + "' on the grid for the camera."); }
            }
            const int laps = args.contains("laps") && args["laps"].is_number() ? args["laps"].get<int>()
                                                                                : static_cast<int>(std::lround(game::RaceSettingsRef().laps));
            std::string why;
            if (!editorrace::RequestBotRace(ctx.document, track, laps, picks, watch, &why)) { return Error("No bots' race: " + why + "."); }
            g_playHost->Request(true, false);
            ToolResult result;
            result.text = "Racing " + std::to_string(picks.size()) + " bot boat(s) on '" + game::TrackDisplayName(track) + "', " +
                          std::to_string(std::clamp(laps, 1, 20)) + " laps, from this frame's end. get_readouts: block race.";
            outRecord.verdict = result.text;
            outRecord.show = true;
            return result;
        }
        // A session runs on the level as it stands: an edit under it is a level nobody meant, and Stop would keep half of it.
        if (g_playHost && g_playHost->Playing())
        {
            const json command = (arguments.is_object() && arguments.contains("command")) ? arguments["command"] : arguments;
            const bool keep = name == "run_action" && command.is_object() && command.value("action", std::string()) == "keepSimulation";
            if (!keep && (name == "run_action" || name == "undo" || name == "save_level" || name == "import_asset"))
            {
                outRecord.failed = true;
                outRecord.verdict = "refused: the level is playing";
                return Error("The level is playing: call stop first. Only keepSimulation edits it from here.");
            }
        }

        if (name == "ui")
        {
            // The server's host hands `ui` to mcpui::Run before it gets here (it spans frames); this road has none.
            return Error("ui drives the editor's ImGui frame by frame, and this host runs no frames");
        }

        if (name == "editor_guide")
        {
            const intentschema::Vocabulary vocabulary =
                intentschema::BuildVocabulary(ctx.document, actionCtx.assets);
            const std::string gbnf = intentschema::BuildGbnf(vocabulary);
            ToolResult result;
            result.text =
                "WHAT FOLLOWS IS THE EDITOR'S OWN MODEL'S SYSTEM PROMPT, built just now from the "
                "open level. The ACTIONS and QUERIES sections, the name lists and the grammar are "
                "the contract, and they are yours as they stand. The parts about thinking, "
                "answering in one JSON object per turn and choosing needs_api are written for a "
                "small local model and do not bind you: pass run_action the "
                "{action, target, params} object and read what comes back. Where the editor "
                "cannot do something, it is C++ in sources/editor/intent/EditorActionRegistry.cpp "
                "and can be added.\n\n" +
                intentprompt::BuildSystemPrompt(ctx.document, actionCtx.assets, vocabulary,
                    "Claude Code (over MCP)", gbnf) +
                LevelFileKeysGuide();
            return result;
        }

        if (name == "run_action" || name == "preview_action")
        {
            const bool dryRun = name == "preview_action";
            json command = arguments.contains("command") ? arguments["command"] : arguments;
            if (!command.is_object())
            {
                outRecord.failed = true;
                return Error("`command` must be an object: {\"action\": ..., \"target\": ..., "
                    "\"params\": ...}");
            }
            if (!command.contains("kind"))
            {
                command["kind"] = "command";
            }
            EditorIntent intent;
            std::string error;
            if (!intentschema::ParseAnswer(command.dump(), intent, error))
            {
                outRecord.failed = true;
                outRecord.verdict = error;
                return Error("Could not read that command: " + error);
            }
            if (intent.kind != EditorIntentKind::Command)
            {
                outRecord.failed = true;
                return Error("run_action takes a command; questions go to `query`.");
            }
            intent.sourceLabel = "claude";
            outRecord.title = CommandTitle(name, intent);

            const EditorIntentPreview preview = BuildIntentPreview(actionCtx, intent);
            if (!preview.executable)
            {
                outRecord.failed = !dryRun;
                outRecord.verdict = preview.problem;
                return Error(preview.problem.empty() ? "Refused, with no reason given."
                                                     : preview.problem);
            }
            // A question dressed as an action (`count`) is answered by the preview itself;
            // "running" it would only say that there is nothing to run.
            if (preview.answerOnly || dryRun)
            {
                ToolResult result;
                result.text = (dryRun ? "Would run: " : "") + preview.summary;
                if (dryRun)
                {
                    // The count is about OBJECTS. A verb with no noun (setTime, createZone) or a
                    // setting edit has none, and "(0 targets)" after "time of day: 15:08 -> 06:15"
                    // read as "and it will do nothing".
                    const EditorActionDesc* desc = EditorActionRegistry::Builtin().Find(intent.action);
                    const bool aboutObjects = !desc || desc->target == EditorTargetKind::Objects ||
                                              !preview.targets.empty();
                    std::string details = aboutObjects ? std::to_string(preview.targets.size()) + " targets" : "";
                    for (const EditorIntentPreview::Group& group : preview.groups)
                    {
                        details += (details.empty() ? "" : ", ") + group.label + " x" + std::to_string(group.count);
                    }
                    if (!details.empty())
                    {
                        result.text += " (" + details + ")";
                    }
                }
                return result;
            }

            std::string status;
            const bool ran = ExecuteIntent(actionCtx, commandStack, preview, status);
            outRecord.action = intent.action;
            outRecord.verdict = status;
            outRecord.ran = ran;
            outRecord.failed = !ran;
            outRecord.show = true;
            ToolResult result;
            result.text = status.empty() ? preview.summary : status;
            result.isError = !ran;
            return result;
        }

        if (name == "query")
        {
            const json query = { { "kind", "query" },
                                 { "ask", arguments.value("ask", json::array()) } };
            EditorIntent intent;
            std::string error;
            if (!intentschema::ParseAnswer(query.dump(), intent, error) ||
                intent.kind != EditorIntentKind::Query)
            {
                return Error("Could not read those questions: " + error);
            }
            ToolResult result;
            result.text = editorquery::Answer(actionCtx, intent);
            return result;
        }

        if (name == "physics_raycast")
        {
            Math::float3 origin, direction;
            if (!ReadVec3(arguments, "origin", origin) || !ReadVec3(arguments, "direction", direction) || direction.Dot(direction) < 1.0e-12f)
            {
                return Error("physics_raycast needs origin and a non-zero direction, each [x, y, z].");
            }
            physics::RayHit hit;
            nlohmann::json answer;
            if (ctx.scene.Physics().RayCast(origin, direction.Normalized(), arguments.value("maxDistance", 1000.0f), hit))
            {
                answer = { { "hit", true }, { "distance", hit.distance },
                    { "point", { hit.point.x, hit.point.y, hit.point.z } }, { "normal", { hit.normal.x, hit.normal.y, hit.normal.z } },
                    { "object", hit.object ? hit.object->GetGeometryPath() : std::string() } };
            }
            else
            {
                answer = { { "hit", false } };
            }
            ToolResult result;
            result.text = answer.dump();
            return result;
        }

        if (name == "pick")
        {
            // Architecture plan R11 (the editor's part of the frame): the object-id channel's one user, reachable without a
            // mouse -- Renderer::RequestObjectIdPick as ViewportGizmo makes it on a click; the gizmo consumes the result.
            const json u = arguments.value("u", json());
            const json v = arguments.value("v", json());
            if (!u.is_number() || !v.is_number() || u.get<double>() < 0.0 || u.get<double>() > 1.0 ||
                v.get<double>() < 0.0 || v.get<double>() > 1.0)
            {
                return Error("pick needs u and v, each 0..1 (across and down the display).");
            }
            const float x = static_cast<float>(u.get<double>()) * static_cast<float>(ctx.renderer.GetWidth());
            const float y = static_cast<float>(v.get<double>()) * static_cast<float>(ctx.renderer.GetHeight());
            if (!ctx.renderer.RequestObjectIdPick(std::min(x, static_cast<float>(ctx.renderer.GetWidth()) - 0.5f),
                                                  std::min(y, static_cast<float>(ctx.renderer.GetHeight()) - 0.5f)))
            {
                return Error("The pick was refused: no frame to read it from, or another pick is still in flight.");
            }
            ToolResult result;
            result.text = "Pick requested at (" + std::to_string(x) + ", " + std::to_string(y) +
                          ") display pixels; the viewport selects what is there within a few frames -- query selection.";
            return result;
        }

        if (name == "get_camera")
        {
            ToolResult result;
            result.text = CameraText(ctx.scene.CameraRef());
            return result;
        }

        if (name == "set_camera")
        {
            Camera& camera = ctx.scene.CameraRef();
            Math::float3 position = camera.GetPosition();
            if (arguments.contains("position") && !ReadVec3(arguments, "position", position))
            {
                return Error("`position` must be [x, y, z].");
            }
            float yaw = camera.GetYaw();
            float pitch = camera.GetPitch();
            Math::float3 target;
            const std::string body = arguments.contains("lookAt") && arguments["lookAt"].is_string()
                ? Lower(arguments["lookAt"].get<std::string>()) : std::string();
            if (body == "moon" && !ctx.scene.GetTimeOfDay().Present())
            {
                return Error("This level has no time of day, so no moon to face.");
            }
            if (body == "sun" || body == "moon")
            {
                // The SKY's sun (time of day) or the moon, wherever it is now -- above the horizon or not.
                // The offsets put it off the view's centre, where a lens flare chain has room to show.
                const Math::float3 d = body == "sun" ? ctx.scene.GetSunToward() : ctx.scene.GetTimeOfDay().MoonToward();
                yaw = std::atan2(d.x, d.z) + arguments.value("offsetYawDeg", 0.0f) * kPi / 180.0f;
                pitch = std::atan2(-d.y, std::sqrt(d.x * d.x + d.z * d.z)) +
                        arguments.value("offsetPitchDeg", 0.0f) * kPi / 180.0f;
            }
            else if (ReadVec3(arguments, "lookAt", target))
            {
                const Math::float3 d = target - position;
                const float flat = std::sqrt(d.x * d.x + d.z * d.z);
                if (flat < 1e-4f && std::fabs(d.y) < 1e-4f)
                {
                    return Error("`lookAt` is the camera's own position; there is nothing to face.");
                }
                yaw = std::atan2(d.x, d.z);
                pitch = std::atan2(-d.y, flat);
            }
            else
            {
                if (arguments.contains("yawDeg") && arguments["yawDeg"].is_number())
                {
                    yaw = arguments["yawDeg"].get<float>() * kPi / 180.0f;
                }
                if (arguments.contains("pitchDeg") && arguments["pitchDeg"].is_number())
                {
                    pitch = arguments["pitchDeg"].get<float>() * kPi / 180.0f;
                }
            }
            camera.SetPosition(position);
            camera.SetYawPitchRoll(yaw, pitch, 0.0f);
            camera.CalcMatrices(&ctx.renderer);
            // A jump, not a pan: the temporal filters must not blend the old view into the new -- unless `cut` is false:
            // then it is a very fast move (the camera history, the SDSM partition cache and every temporal filter keep
            // theirs and follow it), which is what a person's quick dash looks like to the renderer.
            const bool cut = !arguments.contains("cut") ||
                !((arguments["cut"].is_boolean() && !arguments["cut"].get<bool>()) ||
                  (arguments["cut"].is_number() && arguments["cut"].get<double>() == 0.0));
            if (cut)
            {
                camera.ResetHistory();
            }
            outRecord.verdict = "camera moved";
            outRecord.show = true;
            ToolResult result;
            result.text = CameraText(camera);
            return result;
        }

        if (name == "undo")
        {
            if (!commandStack.CanUndo())
            {
                return Error("Nothing to undo.");
            }
            const EditorCommand* newest = commandStack.HistoryEntry(commandStack.AppliedCount() - 1);
            const std::string label = newest ? std::string(newest->HistoryLabel()) : "an edit";
            commandStack.Undo(ctx);
            outRecord.verdict = "undid " + label;
            outRecord.ran = true;
            outRecord.show = true;
            ToolResult result;
            result.text = "Undid: " + label;
            return result;
        }

        if (name == "save_level")
        {
            if (!g_levelHost)
            {
                return Error("There is no open level here to save.");
            }
            std::string text;
            const bool saved = g_levelHost->Save(text);
            outRecord.title = "save_level";
            outRecord.verdict = text;
            outRecord.failed = !saved;
            outRecord.show = true;
            ToolResult result;
            result.text = text;
            result.isError = !saved;
            return result;
        }

        if (name == "open_level")
        {
            if (!g_levelHost)
            {
                return Error("There is no level editor here to open a level with.");
            }
            const std::string path = arguments.value("path", std::string());
            if (path.empty())
            {
                return Error("open_level needs a path (e.g. data/levels/demo.json).");
            }
            const bool discard = arguments.contains("discardChanges") && arguments["discardChanges"].is_boolean() &&
                                 arguments["discardChanges"].get<bool>();
            std::string text;
            const bool opening = g_levelHost->Open(path, discard, text);
            outRecord.title = "open_level " + path;
            outRecord.verdict = text;
            outRecord.failed = !opening;
            outRecord.show = true;
            ToolResult result;
            result.text = text;
            result.isError = !opening;
            return result;
        }

        if (name == "thumbnails")
        {
            if (!g_thumbnailHost)
            {
                return Error("There is no Content Browser here to bake thumbnails with.");
            }
            std::vector<std::string> assets;
            if (arguments.contains("assets") && arguments["assets"].is_array())
            {
                for (const json& a : arguments["assets"])
                {
                    if (a.is_string()) { assets.push_back(a.get<std::string>()); }
                }
            }
            if (assets.empty())
            {
                return Error("thumbnails needs `assets`: asset paths, e.g. [\"models/box/box.mesh.json\"].");
            }
            ToolResult result;
            result.text = g_thumbnailHost->Request(assets);
            return result;
        }

        if (name == "build_dist" || name == "build_dist_status" || name == "build_dist_cancel")
        {
            if (name == "build_dist_cancel")
            {
                if (!g_distHost) { return Error("There is no Build Distribution window here."); }
                std::string text;
                if (!g_distHost->Cancel(text)) { return Error(text); }
                ToolResult result;
                result.text = text;
                return result;
            }
            if (name == "build_dist_status")
            {
                if (!g_distHost) { return Error("There is no Build Distribution window here."); }
                ToolResult result;
                result.text = g_distHost->Status(arguments.is_object() ? arguments.value("id", 0) : 0);
                return result;
            }
            dist::BuildRequest request;
            if (arguments.is_object())
            {
                request.profile = arguments.value("profile", std::string("test"));
                request.mode = arguments.value("mode", std::string("check"));
                request.bootLevel = arguments.value("bootLevel", std::string());
                request.version = arguments.value("version", std::string());
                request.flavour = arguments.value("flavour", std::string());
                request.noEncrypt = arguments.contains("encrypt") && arguments["encrypt"].is_boolean() && !arguments["encrypt"].get<bool>();
                request.overrideLicences = arguments.contains("overrideLicences") && arguments["overrideLicences"].is_boolean() &&
                                           arguments["overrideLicences"].get<bool>();
                if (arguments.contains("levels"))
                {
                    if (!arguments["levels"].is_array()) { return Error("build_dist `levels` is an array of level paths."); }
                    for (const json& level : arguments["levels"])
                    {
                        if (level.is_string()) { request.levels.push_back(level.get<std::string>()); }
                    }
                }
            }
            else
            {
                request.profile = "test";
                request.mode = "check";
            }
            // Its check and record runs put the game on this GPU, and a cook reads what the session may be changing.
            if (g_playHost && g_playHost->Playing())
            {
                outRecord.failed = true;
                outRecord.verdict = "refused: the level is playing";
                return Error("The level is playing: call stop first.");
            }
            std::string why;
            if (!BuildDistributionPanel::ValidateRequest(request, why))
            {
                outRecord.failed = true;
                outRecord.verdict = "refused: " + why;
                return Error("build_dist refused: " + why);
            }
            if (!g_distHost) { return Error("There is no Build Distribution window here to build with."); }
            std::string text;
            if (!g_distHost->Start(request, text))
            {
                outRecord.failed = true;
                outRecord.verdict = "refused: " + text;
                return Error("build_dist refused: " + text);
            }
            ToolResult result;
            result.text = text;
            outRecord.verdict = text;
            outRecord.show = true;
            return result;
        }

        if (name == "list_staging" || name == "import_asset" || name == "import_status")
        {
            if (!g_importHost)
            {
                return Error("There is no Import window here to import with.");
            }
            ToolResult result;
            if (name == "list_staging")
            {
                result.text = g_importHost->Staging();
                return result;
            }
            if (name == "import_status")
            {
                result.text = g_importHost->Status();
                return result;
            }
            const std::string asset = arguments.value("name", std::string());
            if (asset.empty())
            {
                return Error("import_asset needs `name`, a folder under import_staging/.");
            }
            const float targetSizeM = arguments.contains("targetSizeM") &&
                arguments["targetSizeM"].is_number() ? arguments["targetSizeM"].get<float>() : 0.0f;
            const bool split = arguments.value("split", false);
            std::map<std::string, std::string> surfaces;
            if (arguments.contains("surfaces"))
            {
                if (!arguments["surfaces"].is_object())
                {
                    return Error("import_asset `surfaces` is an object: {\"<material>\": \"leaf\" | \"surface\"}.");
                }
                for (const auto& [material, what] : arguments["surfaces"].items())
                {
                    if (!what.is_string())
                    {
                        return Error("import_asset `surfaces`['" + material + "'] must be \"leaf\" or \"surface\".");
                    }
                    surfaces[material] = what.get<std::string>();
                }
            }
            std::string text;
            const bool started = g_importHost->Start(asset, targetSizeM, split, surfaces, text);
            outRecord.title = "import_asset " + asset;
            outRecord.verdict = text;
            outRecord.failed = !started;
            outRecord.show = true;
            result.text = text;
            result.isError = !started;
            return result;
        }

        if (name == "set_settings" || name == "get_settings" || name == "get_readouts" || name == "get_profile" ||
            name == "get_memory" || name == "developer_controls")
        {
            if (!g_runtimeHost)
            {
                return Error("There is no running app here to set or read (this host has none).");
            }
            if (name == "developer_controls")
            {
                const std::string tab = arguments.is_object() && arguments.contains("tab") && arguments["tab"].is_string()
                    ? arguments["tab"].get<std::string>() : std::string();
                std::vector<std::string> tabs;
                const bool done = g_runtimeHost->DeveloperTab(tab, tabs);
                std::string list;
                for (const std::string& t : tabs) { list += (list.empty() ? "" : ", ") + t; }
                ToolResult result;
                result.text = !done ? "No Developer Controls tab is called '" + tab + "'; the window is as it was. The tabs: " + list + "."
                    : tab.empty() ? "Developer Controls closed."
                    : "Developer Controls open on '" + tab + "' from this frame; a screenshot shows it. The tabs: " + list + ".";
                result.isError = !done;
                outRecord.verdict = result.text;
                outRecord.failed = !done;
                outRecord.show = true;
                return result;
            }
            if (name == "get_settings")
            {
                const std::string spec = arguments.value("names", std::string());
                json values = json::object();
                json unreadable = json::array();
                json unknown = json::array();
                const auto readOne = [&](const std::string& n) {
                    float v = 0.0f;
                    if (g_runtimeHost->Read(n, v)) { values[n] = v; return; }
                    // Names() matches a PREFIX: "bloom.int" is under bloom.intensity, not a name of its own.
                    const std::vector<std::string> under = g_runtimeHost->Names(n);
                    if (std::find(under.begin(), under.end(), n) != under.end()) { unreadable.push_back(n); }
                    else { unknown.push_back(n); }
                };
                std::size_t at = 0;
                while (at <= spec.size())
                {
                    std::size_t end = spec.find(';', at);
                    if (end == std::string::npos) { end = spec.size(); }
                    std::string item = spec.substr(at, end - at);
                    at = end + 1;
                    item.erase(0, item.find_first_not_of(" \t"));
                    item.erase(item.find_last_not_of(" \t") + 1);
                    if (item.empty()) { continue; }
                    if (item.back() == '.' || item.back() == '*')
                    {
                        if (item.back() == '*') { item.pop_back(); }
                        const std::vector<std::string> names = g_runtimeHost->Names(item);
                        if (names.empty()) { unknown.push_back(item + "*"); }
                        for (const std::string& n : names) { readOne(n); }
                    }
                    else
                    {
                        readOne(item);
                    }
                }
                ToolResult result;
                result.text = json{ { "values", values }, { "unreadable", unreadable }, { "unknown", unknown } }.dump();
                result.isError = values.empty() && unreadable.empty();
                return result;
            }
            if (name == "get_memory")
            {
                const auto str = [&](const char* key) {
                    return arguments.contains(key) && arguments[key].is_string() ? arguments[key].get<std::string>() : std::string();
                };
                ToolResult result;
                const int top = std::clamp(arguments.value("top", 20), 0, 500);
                const bool report = arguments.contains("report") && arguments["report"].is_boolean() && arguments["report"].get<bool>();
                result.text = g_runtimeHost->Memory(str("filter"), top, str("snapshot"), str("diff"), report);
                return result;
            }
            if (name == "get_profile")
            {
                ToolResult result;
                const std::string filter = arguments.contains("filter") && arguments["filter"].is_string()
                    ? arguments["filter"].get<std::string>() : std::string();
                const bool reset = arguments.contains("reset") && arguments["reset"].is_boolean() && arguments["reset"].get<bool>();
                result.text = g_runtimeHost->Profile(filter, reset);
                return result;
            }
            if (name == "get_readouts")
            {
                ToolResult result;
                const int history = std::clamp(arguments.value("history", 0), 0, 512);
                result.text = WithLevelBlock(g_runtimeHost->Readouts(history)); // R9.0: + the open level
                return result;
            }
            // "name:value;name:value", --set's own syntax.
            const std::string spec = arguments.value("set", std::string());
            std::vector<std::string> applied;
            std::vector<std::string> unknown;
            std::size_t at = 0;
            while (at <= spec.size())
            {
                std::size_t end = spec.find(';', at);
                if (end == std::string::npos) { end = spec.size(); }
                const std::string pair = spec.substr(at, end - at);
                at = end + 1;
                const std::size_t colon = pair.rfind(':');
                if (pair.find_first_not_of(" \t") == std::string::npos) { continue; }
                if (colon == std::string::npos || colon == 0)
                {
                    unknown.push_back(pair + " (not name:value)");
                    continue;
                }
                std::string key = pair.substr(0, colon);
                key.erase(0, key.find_first_not_of(" \t"));
                key.erase(key.find_last_not_of(" \t") + 1);
                char* stop = nullptr;
                const std::string number = pair.substr(colon + 1);
                const float value = std::strtof(number.c_str(), &stop);
                if (stop == number.c_str())
                {
                    unknown.push_back(pair + " (the value is not a number)");
                    continue;
                }
                if (g_runtimeHost->Apply(key, value))
                {
                    applied.push_back(key + " = " + number);
                }
                else
                {
                    unknown.push_back(key + " (unknown setting)");
                }
            }
            if (!applied.empty() && arguments.value("resetExposure", true))
            {
                g_runtimeHost->ResetExposure();
            }
            std::string text = "Applied " + std::to_string(applied.size()) + ":";
            for (const std::string& a : applied) { text += " " + a + ";"; }
            if (!unknown.empty())
            {
                text += " NOT applied:";
                for (const std::string& u : unknown) { text += " " + u + ";"; }
            }
            outRecord.title = "set_settings";
            outRecord.verdict = text;
            outRecord.failed = applied.empty();
            outRecord.show = true;
            ToolResult result;
            result.text = text;
            result.isError = applied.empty();
            return result;
        }

        if (name == "reset_settings")
        {
            // First what set_settings changed, back to its value before (architecture plan R2.n: the project-wide
            // names a document does not hold no longer stay as last set).
            const std::string restored = g_runtimeHost ? g_runtimeHost->Restore() : std::string();
            // Every environment object a setting reaches, re-applied from the document through
            // EnvironmentRuntime -- the road an Inspector edit takes. Lights, the camera's lens, the
            // skybox image and the wind are left alone: nothing in set_settings reaches them, and
            // re-applying a skybox rebuilds its texture.
            static const char* kTypes[] = { "timeOfDay", "cameraExposure", "colorPipeline", "gtao",
                "heightFog", "postProcess", "bloom", "skyAtmosphere", "volumetricCloud", "ocean" };
            int count = 0;
            for (const EditorObject& env : ctx.document.Environment())
            {
                if (std::find_if(std::begin(kTypes), std::end(kTypes),
                        [&](const char* t) { return env.type == t; }) != std::end(kTypes))
                {
                    EnvironmentRuntime::Apply(ctx, env);
                    ++count;
                }
            }
            // The height fog's debug view and colour A/B are not in the document but belong to the fog object, not to
            // the project: a debug view left on read as "the fog" in every later arm (2026-10-31, a whole UE side-by-side
            // sweep measured fog.debugView 4 after a reset).
            g_fogDebugView = 0u;
            g_fogSkyAlongView = false;
            if (g_runtimeHost)
            {
                g_runtimeHost->ResetExposure();
            }
            outRecord.title = "reset_settings";
            outRecord.verdict = (restored.empty() ? std::string() : restored + " ") + "settings back to the document (" +
                                std::to_string(count) + " objects)";
            outRecord.show = true;
            ToolResult result;
            result.text = (restored.empty() ? std::string() : restored + " ") + "Re-applied " + std::to_string(count) +
                " environment objects from the open document; the exposure re-meters from scratch.";
            return result;
        }

        return Error("'" + name + "' is not a document tool.");
    }

    // ------------------------------------------------------------------ the server

    struct Server::Job
    {
        std::string name;
        json arguments;
        std::promise<ToolResult> done;
        std::atomic<bool> abandoned{ false };
    };

    class Server::QueueHost final : public ToolHost
    {
    public:
        explicit QueueHost(Server& server) : server_(server) {}

        ToolResult Call(const std::string& name, const json& arguments) override
        {
            ++server_.callCount_;
            {
                std::lock_guard<std::mutex> lock(server_.lastCallMutex_);
                server_.lastCall_ = name;
            }
            LOG_INFO(logging::LogCategory::Editor, "MCP: tools/call {}", name);

            if (name == "screenshot")
            {
                return TakeScreenshot(arguments);
            }
            if (name == "ui")
            {
                return mcpui::Run(arguments); // R21.3: frame by frame, ImGuiLayer's hooks
            }

            auto job = std::make_shared<Job>();
            job->name = name;
            job->arguments = arguments;
            std::future<ToolResult> future = job->done.get_future();
            {
                std::lock_guard<std::mutex> lock(server_.jobsMutex_);
                server_.jobs_.push_back(job);
            }
            // The frame thread picks it up within a frame. Minutes would mean the editor is
            // not drawing at all -- closed, or its window not updating -- and the call is then
            // withdrawn rather than left to run whenever it wakes, long after anyone waited.
            if (future.wait_for(std::chrono::seconds(60)) != std::future_status::ready)
            {
                job->abandoned = true;
                return Error("The editor did not take this call within 60 s -- is the Level "
                    "Editor open? It was withdrawn, unless it had already started.");
            }
            return future.get();
        }

    private:
        Server& server_;
    };

    Server::Server() = default;

    Server::~Server()
    {
        Stop();
    }

    bool Server::Start(int port, std::string& outError)
    {
        if (running_)
        {
            return true;
        }
        static const bool winsockReady = []
        {
            WSADATA data{};
            return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }();
        if (!winsockReady)
        {
            outError = "Winsock would not start";
            return false;
        }

        const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET)
        {
            outError = "could not open a socket (error " + std::to_string(::WSAGetLastError()) + ")";
            return false;
        }
        // EXCLUSIVE, not reusable: a second editor must fail to bind -- loudly, in its panel --
        // rather than quietly share the port and leave it to chance which one Claude reaches.
        BOOL exclusive = TRUE;
        ::setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<u_short>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
        {
            const int code = ::WSAGetLastError();
            ::closesocket(listener);
            outError = code == WSAEADDRINUSE || code == WSAEACCES
                ? "port " + std::to_string(port) + " is taken -- another editor is probably "
                  "serving MCP there already"
                : "could not bind 127.0.0.1:" + std::to_string(port) + " (error " +
                  std::to_string(code) + ")";
            return false;
        }
        if (::listen(listener, 8) != 0)
        {
            outError = "could not listen (error " + std::to_string(::WSAGetLastError()) + ")";
            ::closesocket(listener);
            return false;
        }

        listenSocket_ = static_cast<std::uintptr_t>(listener);
        port_ = port;
        host_ = std::make_unique<QueueHost>(*this);
        stopping_ = false;
        running_ = true;
        thread_ = std::thread([this] { AcceptLoop(); });
        LOG_INFO(logging::LogCategory::Editor,
            "MCP: listening on http://127.0.0.1:{}/mcp -- Claude Code reaches the editor here",
            port);
        return true;
    }

    void Server::Stop()
    {
        if (!running_)
        {
            return;
        }
        stopping_ = true;

        // Everyone waiting is told first, so the socket thread is not sitting on a future
        // for a minute while this waits to join it.
        {
            std::lock_guard<std::mutex> lock(jobsMutex_);
            for (const std::shared_ptr<Job>& job : jobs_)
            {
                job->done.set_value(Error("The editor is closing."));
            }
            jobs_.clear();
        }
        {
            ShotRequest& shot = Shot();
            std::lock_guard<std::mutex> lock(shot.mutex);
            if (shot.pending)
            {
                shot.ok = false;
                shot.done = true;
                shot.pending = false;
            }
        }
        Shot().changed.notify_all();

        // Closing the listener is what makes a blocked accept() return; shutting the current
        // client does the same for a recv() halfway through a request.
        ::closesocket(static_cast<SOCKET>(listenSocket_));
        const std::uintptr_t client = currentClient_.load();
        if (client != ~static_cast<std::uintptr_t>(0))
        {
            ::shutdown(static_cast<SOCKET>(client), SD_BOTH);
        }
        if (thread_.joinable())
        {
            thread_.join();
        }
        running_ = false;
        LOG_INFO(logging::LogCategory::Editor, "MCP: stopped listening on port {}", port_);
    }

    std::string Server::LastCall() const
    {
        std::lock_guard<std::mutex> lock(lastCallMutex_);
        return lastCall_;
    }

    std::vector<CallRecord> Server::Service(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack)
    {
        std::vector<std::shared_ptr<Job>> taken;
        {
            std::lock_guard<std::mutex> lock(jobsMutex_);
            taken.swap(jobs_);
        }
        std::vector<CallRecord> records;
        if (!taken.empty())
        {
            // Game thread plan G8b: a call may set or read anything (set_settings reaches the renderer, the ocean, the
            // exposure): the render thread's frame in flight finishes first. Calls are rare; the frame's overlap is not.
            threading::WaitRenderForGame("EditorMcpServer::Service");
        }
        for (const std::shared_ptr<Job>& job : taken)
        {
            if (job->abandoned)
            {
                continue;
            }
            if (job->name == "get_readouts")
            {
                std::lock_guard<std::mutex> lock(g_handOverMutex);
                g_handOverWork.push_back([job]() {
                    ToolResult result;
                    try
                    {
                        if (!g_runtimeHost)
                        {
                            result = Error("There is no running app here to set or read (this host has none).");
                        }
                        else
                        {
                            result.text = WithLevelBlock(
                                g_runtimeHost->Readouts(std::clamp(job->arguments.value("history", 0), 0, 512)));
                        }
                    }
                    catch (const std::exception& e)
                    {
                        result = Error(std::string("That call threw: ") + e.what());
                    }
                    job->done.set_value(std::move(result));
                });
                continue;
            }
            CallRecord record;
            ToolResult result;
            // A malformed argument surfaces as a json exception from deep inside a reader; it
            // is the caller's mistake and must come back as an answer, not take the editor down.
            try
            {
                result = RunDocumentTool(actionCtx, commandStack, job->name, job->arguments,
                    record);
            }
            catch (const std::exception& e)
            {
                result = Error(std::string("That call threw: ") + e.what());
                record.failed = true;
                record.verdict = result.text;
            }
            records.push_back(record);
            job->done.set_value(std::move(result));
        }
        return records;
    }

    void Server::AcceptLoop()
    {
        MEM_SCOPE(MemTag::EditorIntent); // memory profiling M3
        logging::SetCurrentThreadName("EditorMcp");
        const SOCKET listener = static_cast<SOCKET>(listenSocket_);
        while (!stopping_)
        {
            const SOCKET client = ::accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET)
            {
                if (stopping_)
                {
                    break;
                }
                ::Sleep(10);
                continue;
            }
            currentClient_ = static_cast<std::uintptr_t>(client);
            HandleConnection(static_cast<std::uintptr_t>(client));
            currentClient_ = ~static_cast<std::uintptr_t>(0);

            // A GRACEFUL close, not a bare closesocket. A refusal (403, 404, 405) is sent
            // before the request body has been read, and closing a socket with unread bytes
            // in it makes Windows send a RESET -- which the client sees as "connection
            // dropped" before it ever reads the refusal. Measured: a foreign Origin came back
            // as a network error instead of 403. So: say we are done sending, swallow what is
            // still arriving for a moment, and only then close.
            ::shutdown(client, SD_SEND);
            DWORD drainMs = 500;
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&drainMs),
                sizeof(drainMs));
            char sink[4096];
            for (int drained = 0; drained < (1 << 20);)
            {
                const int n = ::recv(client, sink, sizeof(sink), 0);
                if (n <= 0)
                {
                    break;
                }
                drained += n;
            }
            ::closesocket(client);
        }
    }

    void Server::HandleConnection(std::uintptr_t clientHandle)
    {
        const SOCKET client = static_cast<SOCKET>(clientHandle);
        DWORD timeoutMs = 10000;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs),
            sizeof(timeoutMs));

        const auto send = [client](int code, const char* reason, const std::string& body,
                              const char* extraHeaders = "")
        {
            std::string response = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n";
            if (!body.empty())
            {
                response += "Content-Type: application/json\r\n";
            }
            response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
            response += "Connection: close\r\n";
            response += extraHeaders;
            response += "\r\n";
            response += body;
            std::size_t sent = 0;
            while (sent < response.size())
            {
                const int n = ::send(client, response.data() + sent,
                    static_cast<int>(std::min<std::size_t>(response.size() - sent, 1 << 20)), 0);
                if (n <= 0)
                {
                    return;
                }
                sent += static_cast<std::size_t>(n);
            }
        };

        std::string data;
        char buffer[8192];
        std::size_t headerEnd = std::string::npos;
        while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos)
        {
            if (data.size() > 64 * 1024)
            {
                send(431, "Request Header Fields Too Large", "");
                return;
            }
            const int n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0)
            {
                return;
            }
            data.append(buffer, static_cast<std::size_t>(n));
        }

        const std::string head = data.substr(0, headerEnd);
        std::string body = data.substr(headerEnd + 4);
        const std::size_t lineEnd = head.find("\r\n");
        const std::string requestLine = head.substr(0, lineEnd);
        const std::size_t firstSpace = requestLine.find(' ');
        const std::size_t secondSpace = requestLine.find(' ', firstSpace + 1);
        if (firstSpace == std::string::npos || secondSpace == std::string::npos)
        {
            send(400, "Bad Request", "");
            return;
        }
        const std::string method = requestLine.substr(0, firstSpace);
        std::string path = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
        const std::size_t query = path.find('?');
        if (query != std::string::npos)
        {
            path.erase(query);
        }

        std::size_t contentLength = 0;
        std::string origin;
        std::string host;
        std::string contentType;
        std::size_t at = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
        while (at < head.size())
        {
            std::size_t end = head.find("\r\n", at);
            if (end == std::string::npos)
            {
                end = head.size();
            }
            const std::string line = head.substr(at, end - at);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos)
            {
                const std::string key = Lower(line.substr(0, colon));
                std::string value = line.substr(colon + 1);
                value.erase(0, value.find_first_not_of(" \t"));
                if (key == "content-length")
                {
                    contentLength = static_cast<std::size_t>(std::strtoull(value.c_str(), nullptr, 10));
                }
                else if (key == "origin")
                {
                    origin = value;
                }
                else if (key == "host")
                {
                    host = value;
                }
                else if (key == "content-type")
                {
                    contentType = value;
                }
            }
            at = end + 2;
        }

        // The transport's gate (HttpRefusal: the localhost rule and the JSON body), before a byte of the body is read.
        switch (HttpRefusal(HttpRequestHead{ method, path, origin, host, contentType }))
        {
        case 0:
            break;
        case 403:
            LOG_WARNING(logging::LogCategory::Editor,
                "MCP: refused a request from origin '{}' host '{}' -- not this machine",
                origin, host);
            send(403, "Forbidden", "");
            return;
        case 404:
            send(404, "Not Found", "");
            return;
        case 405:
            send(405, "Method Not Allowed", "", "Allow: POST\r\n");
            return;
        default:
            // 415. The answer says what is wanted: a script that forgot the header reads it here.
            LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Editor,
                "MCP: refused a POST declared as '{}' (origin '{}') -- a call's body is application/json; a web page "
                "cannot declare that without a preflight, which is the point",
                contentType, origin);
            send(415, "Unsupported Media Type", json{ { "jsonrpc", "2.0" }, { "id", nullptr },
                { "error", { { "code", -32600 },
                    { "message", "Content-Type must be application/json (the MCP transport's own rule)" } } } }.dump());
            return;
        }
        if (contentLength > 16u * 1024u * 1024u)
        {
            send(413, "Payload Too Large", "");
            return;
        }
        while (body.size() < contentLength)
        {
            const int n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0)
            {
                return;
            }
            body.append(buffer, static_cast<std::size_t>(n));
        }
        body.resize(contentLength);

        json message = json::parse(body, nullptr, false);
        if (message.is_discarded())
        {
            send(400, "Bad Request", json{ { "jsonrpc", "2.0" }, { "id", nullptr },
                { "error", { { "code", -32700 }, { "message", "that is not JSON" } } } }.dump());
            return;
        }

        // A batch is an array of messages; the current revision dropped batching, older
        // clients still send it, and answering both costs one loop.
        json replies = json::array();
        const auto handle = [&](const json& one)
        {
            std::optional<json> reply;
            try
            {
                reply = HandleMessage(one, *host_);
            }
            catch (const std::exception& e)
            {
                reply = json{ { "jsonrpc", "2.0" },
                    { "id", one.is_object() ? one.value("id", json()) : json() },
                    { "error", { { "code", -32603 }, { "message", e.what() } } } };
            }
            if (reply)
            {
                replies.push_back(std::move(*reply));
            }
        };
        if (message.is_array())
        {
            for (const json& one : message)
            {
                handle(one);
            }
        }
        else
        {
            handle(message);
        }

        if (replies.empty())
        {
            send(202, "Accepted", "");   // notifications only: nothing to say back
            return;
        }
        send(200, "OK", message.is_array() ? replies.dump() : replies[0].dump());
    }

    bool ScreenshotCapturesThisFrame()
    {
        ShotRequest& shot = Shot();
        std::lock_guard<std::mutex> lock(shot.mutex);
        return shot.pending && !shot.done && shot.framesLeft == 1;
    }

    void ServiceScreenshot(Renderer& renderer, const Camera& camera)
    {
        ShotRequest& shot = Shot();
        std::unique_lock<std::mutex> lock(shot.mutex);
        if (!shot.pending || shot.done)
        {
            return;
        }
        if (--shot.framesLeft > 0)
        {
            return;
        }
        std::string path = shot.path;
        if (shot.burst > 1)
        {
            char suffix[16];
            std::snprintf(suffix, sizeof(suffix), "_%03d.png", shot.burstIndex);
            path = shot.stem + suffix;
        }
        const unsigned maxWidth = shot.maxWidth;
        lock.unlock();

        // CameraText's fields at the precision set_camera needs to land on the same pixels (0.1 degree is ~3 px of
        // a 2560-wide frame at 90 degrees).
        char cameraText[256];
        {
            const Math::float3& p = camera.GetPosition();
            std::snprintf(cameraText, sizeof(cameraText), "{\"position\":[%.5f,%.5f,%.5f],\"yawDeg\":%.5f,\"pitchDeg\":%.5f}",
                p.x, p.y, p.z, camera.GetYaw() * 180.0f / kPi, camera.GetPitch() * 180.0f / kPi);
        }

        const bool ok = Screenshot::SaveBackbufferPng(renderer, path, maxWidth);
        if (!ok)
        {
            LOG_WARNING(logging::LogCategory::Editor, "MCP: screenshot to {} failed", path);
        }

        lock.lock();
        shot.camera = cameraText;
        if (shot.burstIndex == 0)
        {
            shot.firstCamera = cameraText;
        }
        // A burst takes the very next frame again, until its last one or the first failure.
        if (ok && ++shot.burstIndex < shot.burst)
        {
            shot.framesLeft = 1;
            return;
        }
        shot.ok = ok;
        shot.done = true;
        shot.pending = false;
        if (shot.clean)
        {
            // The panels come back with the next frame; the picture already has what it needed.
            g_suppressImGuiDraw.store(false);
            render::g_cleanCapture.store(false);
            shot.clean = false;
        }
        lock.unlock();
        shot.changed.notify_all();
    }
}

#endif // WITH_EDITOR
