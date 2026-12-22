r"""What a hull does on a level's sea, for the cargo's loss rule (docs/gameplay_activities_plan.md §3.5, J6 step 1) --
through an OPEN editor's MCP (your own: test_cube.exe --editor --level=data/levels/wind_test.json --mcp-port=<n>).

    python tools/cargo_measure.py --port <n> [--seconds 25] [--reps 3] [--first 0] [--out <file.json>] [--boats a,b,c] [--arms a,b] [--set a.b:1]
    python tools/cargo_measure.py --from <file.json> [--from <file.json> ...]      (no editor: a series written before)

A run: Play from a camera on the boat's deck (profile slot 1, never the owner's 0), the helm taken (player.testInteract),
the boat put on open water (player.testPlace*: x, z, heading), 3 s to settle, then 25 s driven by player.testThrottle /
testRudder while get_readouts {history: 512} is read twice a second and its `hullHistory` (game::CargoSystem's trace:
a row a frame of the boat at the helm) stitched by row number. The arms:
    full_into      throttle 1 straight into the waves      careful        throttle 0.6 straight into the waves
    full_beam      throttle 1 straight across them         careful_turns  throttle 0.6, rudder +-0.5 every 4 s
    slalom         throttle 1, rudder +-1 every 2.5 s
"Into the waves" is wind_test's: the wind from 130 deg, its waves running toward (0.643, -0.766) in x, z -- the starts and
headings below are open water there (a ray down every 20 m of the 520 m path hits no land). Another level: other starts.
Reps go through the boats and the arms in turn, reversed every other rep. A series never saves the level; it ends with
Stop and reset_settings.

The table, per boat x arm x rep: fresh slams a minute and those at slamMax's cap (`impact` >= 0.39), the uncapped slam's
peaks (VesselState::slamUncapped: the fall into the wave the cap hides), the deck's vertical g (heave differenced over
0.1 s), tilt (acos up.y): its max, the seconds past 20 deg, the longest stretch past 20 and 25 deg; lateral g; the
seconds off the water (immersion < 2 %) and the longest flight. A run that ran aground (immersion 0 for a second or
more) is cut a second before it and says so. Then the
loss rule's two parts over a grid of thresholds -- losses a run summed over the reps: the careful arms must lose nothing,
full throttle on the light boat must lose.
"""
import argparse
import json
import math
import pathlib
import sys
import time
import urllib.request

BOATS = ["small_yacht 001", "fast_boat_13 001", "police_boat 001"]
INTO = -40.0
BEAM = 50.0
START_INTO = (-200.0, 250.0)
START_BEAM = (-150.0, -250.0)
RUN_S = 25.0
SETTLE_S = 3.0
ARMS = [
    ("full_into", START_INTO, INTO, 1.0, (0.0, 0.0)),
    ("full_beam", START_BEAM, BEAM, 1.0, (0.0, 0.0)),
    ("slalom", START_INTO, INTO, 1.0, (2.5, 1.0)),
    ("careful", START_INTO, INTO, 0.6, (0.0, 0.0)),
    ("careful_turns", START_INTO, INTO, 0.6, (4.0, 0.5)),
    # Not in the default series (--arms): slower still, straight into the waves -- where "careful" is calm on a boat that
    # is rougher at 60 % than flat out (fast_boat_13 on wind_test, 2026-12-11).
    ("t40", START_INTO, INTO, 0.4, (0.0, 0.0)),
    ("t25", START_INTO, INTO, 0.25, (0.0, 0.0)),
]
DEFAULT_ARMS = ["full_into", "full_beam", "slalom", "careful", "careful_turns"]


def mcp(port, name, args, timeout=60):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name, "arguments": args}}).encode()
    req = urllib.request.Request(f"http://127.0.0.1:{port}/mcp", data=body, method="POST",
                                 headers={"Content-Type": "application/json", "Accept": "application/json, text/event-stream",
                                          "Connection": "close"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        raw = r.read().decode("utf-8")
    if raw.startswith("event:") or raw.startswith("data:"):
        raw = "\n".join(line[5:].strip() for line in raw.splitlines() if line.startswith("data:"))
    msg = json.loads(raw)
    if "error" in msg:
        raise RuntimeError(f"{name}: {msg['error']}")
    result = msg.get("result", {})
    return "\n".join(c.get("text", "") for c in result.get("content", []) if c.get("type") == "text")


class Editor:
    def __init__(self, port, seconds=RUN_S):
        self.port = port
        self.seconds = seconds

    def call(self, name, args=None):
        return mcp(self.port, name, args or {})

    def readouts(self, history=0):
        return json.loads(self.call("get_readouts", {"history": history} if history else {}))

    def set(self, text):
        return self.call("set_settings", {"set": text})

    def wait(self, pred, timeout, what):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if pred(self.readouts()):
                return
            time.sleep(0.25)
        raise RuntimeError(f"{what}: not within {timeout} s")

    def stop(self):
        if self.readouts().get("job", {}).get("session"):
            self.call("stop")
            self.wait(lambda r: not r.get("job", {}).get("session"), 30, "stopped")

    def boats(self, names):
        answer = json.loads(self.call("query", {"ask": [{"query": "getTransform", "target": {"filter": names}, "params": {"limit": 50}}]}))
        return {o["name"]: o for o in answer.get("getTransform", {}).get("objects", [])}

    def to_helm(self, where):
        for _ in range(12):
            helm = self.readouts().get("helm", {})
            if helm.get("exists"):
                p = helm["position"]
                if math.hypot(p[0] - where[0], p[2] - where[2]) > 15.0:
                    raise RuntimeError(f"at the helm of another boat: {p} vs {where}")
                return
            self.set("player.testInteract:1")
            time.sleep(0.6)
        raise RuntimeError("not at the helm")

    def record(self, arm):
        name, start, heading, throttle, (period, amp) = arm
        self.set(f"player.testThrottle:0;player.testRudder:0;player.testPlaceX:{start[0]};player.testPlaceZ:{start[1]};"
                 f"player.testPlaceHeading:{heading};player.testPlace:1")
        time.sleep(SETTLE_S)
        rows = {}
        cols = []
        # The history holds the last 512 rows: ~2 s at 250 fps, but 8.5 s at 60 and 17 s at 30 -- the previous arm's
        # tail of the same session (its throttle still up) would be read as this run's. Only rows after this point.
        before = self.readouts(512).get("hullHistory", {}).get("rows", [])
        start_row = before[-1][0] if before else -1

        def take():
            nonlocal cols
            hist = self.readouts(512).get("hullHistory", {})
            cols = hist.get("columns", cols)
            for row in hist.get("rows", []):
                if row[0] > start_row:
                    rows[row[0]] = row

        t0 = time.time()
        self.set(f"player.testThrottle:{throttle};player.testRudder:0")
        last = None
        while time.time() - t0 < self.seconds:
            el = time.time() - t0
            rudder = 0.0 if period <= 0 else (amp if int(el / period) % 2 == 0 else -amp)
            if rudder != last:
                self.set(f"player.testRudder:{rudder}")
                last = rudder
            take()
            time.sleep(0.5)
        self.set("player.testThrottle:0;player.testRudder:0")
        take()
        return cols, [rows[k] for k in sorted(rows)]


def measure(args):
    out = pathlib.Path(args.out)
    data = json.loads(out.read_text()) if out.exists() else {"columns": None, "runs": []}
    ed = Editor(args.port, args.seconds)
    boats = args.boats.split(",") if args.boats else BOATS
    names = args.arms.split(",") if args.arms else DEFAULT_ARMS
    arms = [a for a in ARMS if a[0] in names]
    if len(arms) != len(names):
        raise RuntimeError(f"arms: {names}; known: {[a[0] for a in ARMS]}")
    ed.call("reset_settings")
    ed.set("cloud.enabled:0" + (";" + args.set if args.set else ""))
    where = ed.boats(boats)
    missing = [b for b in boats if b not in where]
    if missing:
        raise RuntimeError(f"boats not found: {missing}")
    try:
        for rep in range(args.first, args.first + args.reps):
            for boat in (boats if rep % 2 == 0 else list(reversed(boats))):
                p = where[boat]["position"]
                ed.stop()
                ed.set("profile.slot:1")  # never the owner's slot 0 (the plan's §7 risk 3)
                ed.call("set_camera", {"position": [p[0], p[1] + 2.5, p[2]], "lookAt": [p[0] + 5, p[1] + 1.5, p[2]]})
                ed.call("play", {"fromCamera": True})
                ed.wait(lambda r: r.get("job", {}).get("session"), 30, "session")
                time.sleep(1.0)
                ed.to_helm(p)
                for arm in (arms if rep % 2 == 0 else list(reversed(arms))):
                    cols, rows = ed.record(arm)
                    data["columns"] = cols
                    data["runs"].append({"boat": boat, "arm": arm[0], "rep": rep, "columns": cols, "rows": rows})
                    out.write_text(json.dumps(data))
                    print(f"rep {rep} {boat:18s} {arm[0]:14s} {len(rows)} rows", flush=True)
                ed.stop()
    finally:
        try:
            ed.set("player.testThrottle:0;player.testRudder:0")
            ed.stop()
        except Exception as e:  # noqa: BLE001
            print("stop:", e)
        ed.call("reset_settings")
    return [out]


# ---- the table -------------------------------------------------------------------------------------------------------

def load(paths):
    runs = []
    for p in paths:
        data = json.loads(pathlib.Path(p).read_text())
        for run in data["runs"]:
            run["c"] = {n: i for i, n in enumerate(run.get("columns") or data["columns"])}
            runs.append(run)
    return runs


def aground_at(run):
    """When the hull left the water for good -- immersion 0 for a second or more (a jump off a wave lasts less): the
    boat ran onto land (a beam run's heading drifts off the line the starts were checked along). None: it never did."""
    c = run["c"]
    if "immersion" not in c:
        return None
    start = None
    for r in run["rows"]:
        t = r[c["seconds"]]
        if r[c["immersion"]] < 0.01:
            start = t if start is None else start
            if t - start >= 1.0:
                return start
        else:
            start = None
    return None


def moving(run):
    """The driven rows, cut a second before the hull ran aground (aground_at): the beach is not the sea."""
    c = run["c"]
    rows = [r for r in run["rows"] if r[c["throttle"]] > 0.05]
    beached = aground_at(run)
    if beached is not None:
        rows = [r for r in rows if r[c["seconds"]] < beached - 1.0]
    return rows


def fresh_peaks(rows, c, col, rise):
    out = []
    prev = peak = None
    for r in rows:
        v = r[c[col]]
        if prev is not None and v > prev + rise:
            peak = v if peak is None else max(peak, v)
        elif peak is not None and v <= prev:
            out.append(peak)
            peak = None
        prev = v
    if peak is not None:
        out.append(peak)
    return out


def stretches(rows, c, inside):
    """Each stretch of rows where inside(row) holds: its length, s."""
    out = []
    run_ = 0.0
    prev = None
    for r in rows:
        t = r[c["seconds"]]
        if inside(r):
            run_ += (t - prev) if prev is not None else 0.0
        elif run_ > 0.0:
            out.append(run_)
            run_ = 0.0
        prev = t
    if run_ > 0.0:
        out.append(run_)
    return out


def tilt_stretches(rows, c, th):
    """Each stretch past th: its length, s."""
    return stretches(rows, c, lambda r: r[c["tiltDeg"]] > th)


def vertical_g(rows, c, window=0.1):
    if "heave" not in c:
        return []
    out = []
    j = 0
    for i, r in enumerate(rows):
        t = r[c["seconds"]]
        while j < i and t - rows[j][c["seconds"]] > window:
            j += 1
        if j < i and t - rows[j][c["seconds"]] > 0.5 * window:
            out.append(abs(r[c["heave"]] - rows[j][c["heave"]]) / (t - rows[j][c["seconds"]]) / 9.81)
    return out


def pct(values, q):
    s = sorted(values)
    return s[int(q * (len(s) - 1))] if s else float("nan")


def table(paths):
    runs = load(paths)
    groups = {}
    for run in runs:
        groups.setdefault((run["boat"], run["arm"]), []).append(run)
    print(f"{'boat':17s} {'arm':13s} rep v mean | slam/min cap/min | uncapped max  p90 | vertG p99  max | tilt max >20 s long20 long25 | latG max  p95")
    for (boat, arm), rs in groups.items():
        for run in sorted(rs, key=lambda r: r["rep"]):
            c = run["c"]
            rows = moving(run)
            if len(rows) < 10:
                continue
            minutes = (rows[-1][c["seconds"]] - rows[0][c["seconds"]]) / 60.0
            slams = fresh_peaks(rows, c, "impact", 0.05)
            capped = [s for s in slams if s >= 0.39]
            unc = fresh_peaks(rows, c, "slamUncapped", 0.05) if "slamUncapped" in c else []
            vg = vertical_g(rows, c)
            tilt = [r[c["tiltDeg"]] for r in rows]
            s20 = tilt_stretches(rows, c, 20)
            s25 = tilt_stretches(rows, c, 25)
            lat = [abs(r[c["lateralG"]]) for r in rows]
            vmean = sum(r[c["speed"]] for r in rows[len(rows) // 3:]) / max(1, len(rows) - len(rows) // 3)
            unc_s = f"{max(unc):12.2f} {pct(unc, 0.9):4.2f}" if unc else f"{'-':>12s} {'-':>4s}"
            vg_s = f"{pct(vg, 0.99):9.2f} {max(vg):4.2f}" if vg else f"{'-':>9s} {'-':>4s}"
            beached = aground_at(run)
            note = f"  AGROUND after {beached - rows[0][c['seconds']]:.1f} s: cut there" if beached is not None else ""
            # Off the water (immersion under 2 %): the seconds, and the longest flight.
            air = [s for s in stretches(rows, c, lambda r: "immersion" in c and r[c["immersion"]] < 0.02)]
            note = f"  air {sum(air):.2f} s, longest {max(air, default=0):.2f}" + note
            print(f"{boat[:17]:17s} {arm:13s} {run['rep']:3d} {vmean:6.1f} | {len(slams) / minutes:8.1f} {len(capped) / minutes:7.1f} | {unc_s} | {vg_s} | "
                  f"{max(tilt):8.1f} {sum(s20):6.2f} {max(s20, default=0):6.2f} {max(s25, default=0):6.2f} | {max(lat):8.2f} {pct(lat, 0.95):4.2f}{note}")
    print()
    print("the tilt part -- losses (a stretch past T deg longer than D s), summed over the reps")
    grid = [(t, d) for t in (18, 20, 22, 25, 30) for d in (0.3, 0.5, 0.75)]
    print(f"{'boat':17s} {'arm':13s} reps " + " ".join(f"{t}/{d:<4}" for t, d in grid))
    for (boat, arm), rs in groups.items():
        cells = [sum(1 for r in rs for s in tilt_stretches(moving(r), r["c"], t) if s > d) for t, d in grid]
        print(f"{boat[:17]:17s} {arm:13s} {len(rs):4d} " + " ".join(f"{n:7d}" for n in cells))
    if any("slamUncapped" in r["c"] for r in runs):
        print()
        print("the slam part -- losses (a fresh uncapped slam >= S, a share of the weight), summed over the reps that have it")
        levels = (0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 4.0, 6.0)
        print(f"{'boat':17s} {'arm':13s} reps " + " ".join(f"{s:>6}" for s in levels))
        for (boat, arm), rs in groups.items():
            have = [r for r in rs if "slamUncapped" in r["c"]]
            peaks = [p for r in have for p in fresh_peaks(moving(r), r["c"], "slamUncapped", 0.05)]
            print(f"{boat[:17]:17s} {arm:13s} {len(have):4d} " + " ".join(f"{sum(1 for p in peaks if p >= s):6d}" for s in levels))
        print()
        print("the game's rule -- boxes shed (0.75 of the weight on the plane, 30 deg x 0.75 s) | by the slam alone, whatever the speed | minutes")
        for (boat, arm), rs in groups.items():
            have = [rule_rows(r) for r in rs if "slamUncapped" in r["c"] and "planing" in r["c"]]
            if have:
                blind = [[(t, v, tilt, 1.0) for t, v, tilt, _ in rows] for rows in have]
                print(f"{boat[:17]:17s} {arm:13s} {sum(holds(r, 0.75, 30.0, 0.75) for r in have):4d} | {sum(holds(r, 0.75, 30.0, 0.75) for r in blind):4d} | "
                      f"{sum(r[-1][0] - r[0][0] for r in have if r) / 60.0:.1f}")


# ---- the rows a check feeds the game's rule (intent_regression TestCargo) ---------------------------------------------

def rule_rows(run):
    c = run["c"]
    return [(r[c["seconds"]], r[c["slamUncapped"]], r[c["tiltDeg"]], r[c["planing"]]) for r in moving(run)]


def holds(rows, slam_at, tilt_at, tilt_for, rise=0.05):
    """The game's loss rule, as app/game/Cargo.cpp CargoHolds has it, over (seconds, slamUncapped, tiltDeg, planing) rows:
    how many boxes it sheds. A fresh slam counts times the planing share and is judged by its peak once it stops rising;
    the deck past tilt_at for tilt_for sheds one, and one more each tilt_for it stays there (a slam's box that frame
    first)."""
    losses = 0
    primed, last, peak, tilted, prev_t = False, 0.0, 0.0, 0.0, None
    for t, v, tilt, planing in rows:
        dt = 0.0 if prev_t is None else t - prev_t
        prev_t = t
        loss = False
        if primed:
            if v > last + rise:
                peak = max(peak, v * planing)
            elif peak > 0.0 and v <= last:
                loss = peak >= slam_at
                peak = 0.0
        primed, last = True, v
        if tilt > tilt_at:
            tilted += dt
            if tilt_for > 0.0 and tilted >= tilt_for and not loss:
                tilted -= tilt_for
                loss = True
        else:
            tilted = 0.0
        losses += 1 if loss else 0
    return losses


def thin(rows, keep_tilt=20.0):
    """The rows the rule decides on, the others dropped: a row inside a fall of the slam reading (it falls, and so does the
    next) with no slam open, its deck and the next one's under keep_tilt, decides nothing -- the next row is still a fall
    against the one before it, and a tilt under the rule's resets its clock either way. The rule over the thinned rows
    is the rule over all of them for any tilt threshold from keep_tilt (extract checks it on a grid)."""
    out = []
    peak_open = False
    last = None
    for i, (t, v, tilt, planing) in enumerate(rows):
        nxt = rows[i + 1] if i + 1 < len(rows) else None
        falling = last is not None and v <= last
        drop = (falling and not peak_open and nxt is not None and nxt[1] <= v and tilt < keep_tilt and nxt[2] < keep_tilt)
        if last is not None:
            if v > last + 0.05:
                peak_open = True
            elif peak_open and v <= last:
                peak_open = False
        last = v
        if not drop:
            out.append((t, v, tilt, planing))
    return out


def extract(paths, out_path, arms):
    """--extract: the moving rows (moving()) of every run of `arms`, thinned (thin()), into the text file a check reads:
    `run <boat> <arm> <rep> <losses at 0.75 / 30 deg x 0.75 s>`, then `<seconds> <slamUncapped> <tiltDeg> <planing>` rows."""
    runs = load(paths)
    grid = [(s, t, d) for s in (0.5, 0.75, 1.0, 7.5) for t in (20.0, 25.0, 30.0) for d in (0.5, 0.75)]
    lines = ["# app/game/Cargo.h CargoHolds' rows: tools/cargo_measure.py --extract (a live series on wind_test, the moving rows thinned:",
             "# the rule over them is the rule over all of them). run <boat> <arm> <rep> <losses at slam 0.75, tilt 30 deg x 0.75 s>"]
    total = kept = 0
    for run in runs:
        if run["arm"] not in arms:
            continue
        c = run["c"]
        if "slamUncapped" not in c or "planing" not in c:
            continue
        rows = rule_rows(run)
        if len(rows) < 10:
            continue
        thinned = thin(rows)
        for s, t, d in grid:
            a, b = holds(rows, s, t, d), holds(thinned, s, t, d)
            if a != b:
                raise SystemExit(f"thin() changed the rule on {run['boat']} {run['arm']} {run['rep']} at {s}/{t}/{d}: {a} -> {b}")
        boat = run["boat"].split(" ")[0]
        lines.append(f"run {boat} {run['arm']} {run['rep']} {holds(rows, 0.75, 30.0, 0.75)}")
        lines += [f"{t:.4f} {v:.4f} {tilt:.3f} {planing:.4f}" for t, v, tilt, planing in thinned]
        total += len(rows)
        kept += len(thinned)
    pathlib.Path(out_path).write_text("\n".join(lines) + "\n")
    print(f"{out_path}: {kept} of {total} rows kept")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--extract", help="with --from: the rows intent_regression's TestCargo feeds the rule, into this file (--arms: which)")
    ap.add_argument("--port", type=int)
    ap.add_argument("--seconds", type=float, default=RUN_S, help="a run's length; at 25 %% throttle the open water lasts ~130 s")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--first", type=int, default=0)
    ap.add_argument("--boats", default="")
    ap.add_argument("--arms", default="", help="a comma list of the arms' names (default: the five above)")
    ap.add_argument("--out", default="cargo_measure.json")
    ap.add_argument("--set", default="", help='settings for the whole series after reset_settings, "a.b:1;c.d:2" (frame.maxFps:60: the rule at a player\'s frame rate)')
    ap.add_argument("--from", dest="sources", action="append", default=[])
    args = ap.parse_args()
    if args.sources and args.extract:
        extract(args.sources, args.extract, [a for a in args.arms.split(",") if a] or ["t25", "full_into"])
        return 0
    if args.sources:
        table(args.sources)
        return 0
    if not args.port:
        ap.error("--port (your editor's) or --from")
    if args.port == 8128:
        print("8128 is the owner's editor: name your own", file=sys.stderr)
        return 2
    table(measure(args))
    return 0


sys.exit(main())
