#include "editor/intent/EditorMcpServer.h"
#if WITH_EDITOR

// R21.3: what the server announces -- each tool's name, its description and its input schema (tools/list), from
// EditorMcpServer.cpp, bodies verbatim; the tools run there.

namespace
{
    using nlohmann::json;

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
} // namespace

namespace
{
    // R25: ToolList's tools, run by run, each as it was there and in its order (ToolList appends them).

    // The level's own: the guide, actions, queries, the environment, raycast, pick.
    json LevelTools()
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
                { "name", "get_environment" },
                { "description",
                  "The level's environment objects (time of day, sky atmosphere, clouds, post process, ocean, wind, "
                  "lights, camera) as the document holds them: each one's name, type, enabled and properties -- what "
                  "the Inspector wrote and Ctrl+S would save, before the runtime reads it through the section's "
                  "table of keys (which clamps). With runtime: true each also carries `runtime`, what the scene "
                  "took from it: the wind's parameters, the sun of a time of day or a directional light ({sun}), a "
                  "point or spot light's authored desc (null for a disabled light or a type the scene keeps nothing "
                  "of here). Changes nothing." },
                { "inputSchema", ObjectSchema({ { "type", {
                    { "type", "string" },
                    { "description", "only the objects of this environment type (timeOfDay, postProcess, "
                                     "volumetricCloud, ...); absent = all" } } },
                    { "runtime", {
                    { "type", "boolean" },
                    { "description", "add each object's `runtime`: what the scene read from it" } } } }) },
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
        });
    }

    // The view: the camera, the screenshot, the editor's UI.
    json ViewTools()
    {
        return json::array({
            {
                { "name", "get_camera" },
                { "description", "Where the editor's camera is and which way it faces; `viewProj` (rows, no jitter: "
                                 "[x y z 1] times it = clip, screen = ((x/w + 1)/2 * width, (1 - y/w)/2 * height)) and "
                                 "`display` [width, height] put a world point on the screen, for `ui` click `at` / drag." },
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
                  "item's label, window and rect, and `checked` for a checkbox, a ticked menu item or a selectable -- its "
                  "state as that frame drew it (buttons, menu items, selectables, tree nodes, tabs, checkboxes, inputs; "
                  "plain text is no item; a combo is listed only with `all`, unlabelled -- ImGui gives it no label -- but "
                  "a click by its label finds it), plus what is focused, hovered and open. `click` finds the item by its label "
                  "(the part before ## is enough) in `window` (its title as shown -- \"Level Editor\", an unsaved edit's \" *\" "
                  "aside -- its ### id or the full name `items` lists, a parent of a child window, \"popup\" for an open menu "
                  "or popup, empty = anywhere), brings that window to the front, moves the mouse onto it, checks it is "
                  "what is under the mouse -- else it refuses, names what is there and presses nothing (a docked window never "
                  "comes in front of a floating one) -- and clicks `button` (`double` for a "
                  "double-click; `mods` held through it, \"ctrl\" to type into a slider); the answer names what is open after it and the labels of the open popups. `hover` holds "
                  "the mouse on an item `seconds` (default 0.5: ImGui opens a submenu on hover after 0.30 s of stillness, "
                  "a delayed tooltip after 0.40 s) and at least `frames` frames; `scroll` turns the wheel `wheel` notches (> 0 up, default -5) "
                  "over one, and names what its window shows then -- the way to an item scrolled out of view. `key` presses a chord as the keyboard does (\"ctrl+z\", "
                  "\"escape\", \"f2\", \"delete\"); `type` types text into the active input. The mouse leaves the window "
                  "after each call unless `park` is false. Of the developer keys F1, F2, F4 (the texture "
                  "inspector), F6 (the RT debug view), F7 and F12 read ImGui's key, so `key` reaches them. A docked window behind another tab draws nothing: click its tab "
                  "first. The 3D view is no item: `click` with `at` [x, y] (display pixels; get_camera's viewProj puts a "
                  "world point there) presses where no window is -- the viewport's own click: a pick, an icon, Ctrl / Alt "
                  "in `mods` -- and is refused over a window; `drag` presses at `from`, moves to `to` in `steps` frames "
                  "with the button held and lets go there (a gizmo's handle); `drawlists` counts and checksums what the frame "
                  "drew outside every window (the viewport's icons, gizmo, labels: the background list; the foreground); "
                  "`viewport` answers where the view takes a click: `free`, the largest rectangle no window covers (aim "
                  "there), and for each of `points` the window under it (\"\" = the view). It "
                  "is the person's editor: a click does what theirs does -- never Save, never a file write the owner did "
                  "not ask for." },
                { "inputSchema", ObjectSchema({
                    { "action", { { "type", "string" }, { "enum", { "items", "click", "hover", "scroll", "key", "type",
                                                                    "drag", "drawlists", "viewport" } } } },
                    { "points", { { "type", "array" }, { "description", "viewport: [[x, y], ...] to name the window under" } } },
                    { "step", { { "type", "integer" }, { "description", "viewport: the probe grid in pixels (8..64, default 16)" } } },
                    { "at", { { "type", "array" }, { "description", "click: [x, y] of the viewport, display pixels, instead of a label" } } },
                    { "from", { { "type", "array" }, { "description", "drag: [x, y] where the button goes down" } } },
                    { "to", { { "type", "array" }, { "description", "drag: [x, y] where it comes up" } } },
                    { "steps", { { "type", "integer" }, { "description", "drag: frames from `from` to `to` (default 10)" } } },
                    { "window", { { "type", "string" },
                        { "description", "ImGui window name (\"Content Browser\", \"Level Editor\"), \"popup\", or empty" } } },
                    { "label", { { "type", "string" }, { "description", "click / hover: the item's label" } } },
                    { "index", { { "type", "integer" }, { "description", "which of several items with that label (from 0)" } } },
                    { "button", { { "type", "string" }, { "enum", { "left", "right", "middle" } } } },
                    { "double", { { "type", "boolean" } } },
                    { "mods", { { "type", "string" },
                        { "description", "click: modifiers held through it, ctrl / shift / alt / super joined by + (ctrl = a "
                                         "slider's text input: `type` the value, then `key` enter)" } } },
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
        });
    }

    // The settings, the readouts, the profile, memory, Developer Controls.
    json SettingsTools()
    {
        return json::array({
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
                  "failed -- the pixels' pages --, coarseFail -- the coarse pages left out, they take what the "
                  "pixels' leave --, per mip level, the pool's pages with an owner; every 30 frames, a few frames old): "
                  "`valid` false until the first sample after VSM is allocated, and again after it is released. "
                  "`vsmHzb` is its pages' two-pass HZB cull (vsm.hzbCull): `on` this frame, and of a frame a few "
                  "back the pairs it deferred, those pass B drew and those past the list. "
                  "`vsmHistory` is what its page render's history decided last frame: every page redrawn (forceAll), "
                  "the wind's levels, the levels that took the wind's pose (windTickMask), the wind's reach (0 = no "
                  "page needs the wind) and the views whose matrix changed (viewsDirty). "
                  "`lightGrid` is the light grid's (lights.grid) counters of the newest finished frame that built it "
                  "(`sampleFrame`; `valid` false until one arrived): its cells, pixels a cell, slices, budget a cell "
                  "and capacity, the lamps it walked (points, spots), the entries the cells asked for, the cells "
                  "past their budget (overflowCells: they walk every lamp), the most lamps in a cell, the furthest "
                  "lamp's reach along the view (far, m); with lights.gridVerify the points it checked and "
                  "`verifyMisses` a consumer at a time -- screen: lamps that reach a pixel but are not in its "
                  "cell's list (0 = the grid is right); rt, glass, gi: the world grid's consumers (the RT reflection "
                  "trace, the glass reflections, the GI probe trace), lamps that reach a ray hit but are not in its "
                  "cell's list -- null where nothing counted (lights.worldGrid off, the consumer not running, no "
                  "lights.gridVerify); `totals` counts every frame read back since the grid was made, none skipped "
                  "(frames, frames with an overflow, frames verified, frames with a miss, misses): two reads' "
                  "difference judges every frame between them; `world` is the world grid's (lights.worldGrid), null "
                  "until it exists: on (this frame's grid stands), built, cellsX, cellsZ, cellSize (m), the lamps' "
                  "box (min, max), entries, capacity, maxInCell, doublings (the cell doubled past "
                  "lights.worldGridMaxEntries), the lamps it was built from (points, spots), rebuilds and the last "
                  "one's CPU time (lastBuildMs); `verify` the newest finished frame's counters a consumer at a time "
                  "(rt, glass, gi: ran, points, hits, misses, and since the grid was made frames, missFrames, "
                  "missesTotal, pointsTotal). "
                  "`queues` is the last submitted frame's lists on the async compute queue (asyncComputeLists) and "
                  "the waits between the queues (crossQueueWaits), as Developer Controls > Frame prints them: a pass "
                  "that adds a wait between the queues shows here. "
                  "`inspectorPreview` is the texture inspector's (F4, `ui key f4`): the newest frame whose preview pass "
                  "was recorded (0 = never); near `frame`, the inspector shows a live picture of its target and a "
                  "screenshot (not clean) holds it -- the RT debug view (F6) draws into its Reflection target. "
                  "`streaming` is texture streaming's last cycle as Developer Controls > Streaming prints it: the "
                  "textures, those a box references (withBounds), left behind, the boxes (bounds), the cycles, the "
                  "cycle's calc ms, the screen size, and the wanted / budgeted / used MB. "
                  "In Play (docs/gameplay_activities_plan.md): `profile` is the session's player profile -- open, its slot "
                  "and path (outside a session the slot profile.slot names), requestedSlot, the coins, how many jobs are "
                  "done, the medals held (gold, silver, bronze), the lights bought, how many finds were taken, the file's "
                  "problems, dirty (an edit not yet written); `job` is the "
                  "level's jobs -- session, state (none, taken, running, result), whether the board's and the result's "
                  "windows are open, the job taken (name, key: the level file's stem and the object's id, kind, ticket), "
                  "`jobs` the board's list (n -- what job.accept takes --, name, key, kind, reward, available and why "
                  "not, done, best, medal, splits -- how many gates the best run's splits hold --, problems), `cargo` the boxes of a "
                  "delivery or a salvage (phase idle, waiting, loaded or delivered; salvage; wanted, the boat's slots, held "
                  "aboard, afloat, shed, returned -- put back where they went into the water --, inZone, note, objects -- 0 after Stop --, "
                  "afloatAt: where each box afloat lies), `result` the last job's race (finished, place, of, time, penalty, "
                  "missed, boat, success, medal and medalBefore, paid, the coins after, why; a cargo job's delivered, cargo, shed, "
                  "inTime). The `race` block holds "
                  "`nextGrid` (a job's grid armed: track, laps, boats, job, chase), `raceJob` (the job of the race on now), "
                  "while a chase is on `chase` (the runaway, its pace, its distance in m, held -- s on end within range, at "
                  "keepUp of its speed or more --, range, keepUp, seconds and lead: the rule, caught, the laps it has run, resets, lost, at: where it is) and "
                  "`result`: what the last race decided for the player (serial, job, finished, place, of, time, "
                  "penalty, boat, track, laps, splits -- the race's clock at each gate crossed; a chase's: finished = caught, time "
                  "= when), `splitsNow` the gates "
                  "crossed in the race on now. "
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
        });
    }

    // Undo, thumbnails, the staging folder and import, Play, the race bots.
    json AssetAndPlayTools()
    {
        return json::array({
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
        });
    }

    // The local model, the level file, the import's status, the distribution build.
    json ModelLevelAndBuildTools()
    {
        return json::array({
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
} // namespace

namespace editormcp
{
    json ToolList()
    {
        // R25: one json::array of every tool, 510 lines; the five runs of it are the functions above.
        json tools = json::array();
        for (json run : { LevelTools(), ViewTools(), SettingsTools(),
                          AssetAndPlayTools(), ModelLevelAndBuildTools() })
        {
            for (json& tool : run)
            {
                tools.push_back(std::move(tool));
            }
        }
        return tools;
    }
} // namespace editormcp

#endif // WITH_EDITOR
