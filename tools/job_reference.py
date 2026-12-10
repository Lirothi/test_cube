r"""The reference times of docs/gameplay_activities_plan.md (J0 p.3, J4): a bot alone on a course, each boat, each course,
several runs, the arms in turn -- through an OPEN editor's MCP (MCP race_bots: the editor's own "bots' race" road).

    python tools/job_reference.py --port <n> [--tracks classic,reef] [--boats small_yacht,fast_boat_13,police_boat]
                                  [--repeats 3] [--laps 1] [--level hard] [--scale 4] [--debug 1] [--out <file.json>]

--port names YOUR editor (test_cube.exe --editor --level=data/levels/wind_test.json --mcp-port=<n>), never the owner's
8128 unless he asked. Every run names every bot.* and race.* knob at the value it had after the series' first
reset_settings (an arm never inherits another's), frame.timeScale at --scale, bot.debug (the bots' vision, drawn) at
--debug; the camera hangs on the boat. Arms in turn: run r goes through the (course, boat) pairs rotated by r. A run
that has not finished in 600 s of the world's clock is stopped and counted as such.

A race writes what the bots learned (data/bot_memory/<level>/<boat>.json) as any race does: back the folder up before a
series that must not teach the owner's bots, and put it back after.

Prints a line a run and a table: per course and boat, `finish` (the race's clock at the line), `time` (+ the penalties
of missed gates), misses, put-backs; mean, sd and spread of the runs -- the spread is the series' own noise floor.
Exit code 0 when every run finished.
"""
import argparse
import json
import socket
import statistics
import sys
import time
import urllib.request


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
    text = "\n".join(c.get("text", "") for c in result.get("content", []) if c.get("type") == "text")
    if result.get("isError"):
        raise RuntimeError(f"{name}: {text}")
    return text


def readouts(port):
    text = mcp(port, "get_readouts", {})
    return json.loads(text[:text.rfind("}") + 1])


def stop_play(port):
    if readouts(port)["race"]["active"]:
        mcp(port, "set_settings", {"set": "race.close:1"})
        mcp(port, "stop", {})
        t0 = time.time()
        while time.time() - t0 < 30 and readouts(port)["race"]["active"]:
            time.sleep(0.5)


def one_run(port, track, boat, a, base):
    mcp(port, "set_settings", {"set": base})
    mcp(port, "race_bots", {"track": track, "laps": a.laps, "boats": [{"kind": boat, "level": a.level}], "camera": 1})
    t0 = time.time()
    phases = []
    standing = None
    clock = 0.0
    while True:
        r = readouts(port)["race"]
        if r["phase"] not in phases:
            phases.append(r["phase"])
        clock = r["clock"]
        if r["phase"] == "finished" and r["standing"]:
            standing = r["standing"][0]
            break
        if clock > 600.0 or time.time() - t0 > 600.0 / max(a.scale, 0.25) + 90.0:
            break
        time.sleep(0.5)
    stop_play(port)
    return standing, phases, clock, time.time() - t0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--tracks", default="classic,reef")
    ap.add_argument("--boats", default="small_yacht,fast_boat_13,police_boat")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--laps", type=int, default=1)
    ap.add_argument("--level", default="hard", choices=["easy", "medium", "hard"])
    ap.add_argument("--scale", type=float, default=4.0)
    ap.add_argument("--debug", type=int, default=1)
    ap.add_argument("--out", default="")
    a = ap.parse_args()
    with socket.socket() as s:
        if s.connect_ex(("127.0.0.1", a.port)) != 0:
            print(f"job_reference: nothing listens on {a.port} (start an editor with --editor --mcp-port={a.port})")
            return 2
    tracks = a.tracks.split(",")
    boats = a.boats.split(",")
    pairs = [(t, b) for t in tracks for b in boats]

    stop_play(a.port)
    mcp(a.port, "reset_settings", {})
    knobs = json.loads(mcp(a.port, "get_settings", {"names": "bot.;race."}))["values"]
    knobs["bot.debug"] = float(a.debug)
    knobs["frame.timeScale"] = a.scale
    base = ";".join(f"{k}:{v:g}" for k, v in sorted(knobs.items()))
    print(f"job_reference: {len(pairs)} arms x {a.repeats}, {a.laps} lap(s), {a.level}, x{a.scale:g}; every run names {len(knobs)} knobs")

    runs = []
    try:
        for r in range(a.repeats):
            order = pairs[r % len(pairs):] + pairs[:r % len(pairs)]
            for track, boat in order:
                standing, phases, clock, real = one_run(a.port, track, boat, a, base)
                row = {"repeat": r, "track": track, "boat": boat, "phases": phases, "real": round(real, 1)}
                if standing and standing.get("finished"):
                    row.update({k: standing.get(k) for k in ("finish", "time", "missed", "penalty", "resets", "laps")})
                else:
                    row.update({"finish": None, "clock": round(clock, 1)})
                runs.append(row)
                print(json.dumps(row), flush=True)
    finally:
        try:
            stop_play(a.port)
            mcp(a.port, "set_settings", {"set": "frame.timeScale:1;bot.debug:0;race.watch:0"})
            mcp(a.port, "reset_settings", {})
        except Exception as e:  # the editor gone: nothing to put back
            print("job_reference: cleanup:", e)

    print()
    print(f"{'course':8s} {'boat':14s} {'n':>2s} {'finish mean':>11s} {'sd':>5s} {'min':>6s} {'max':>6s} {'time mean':>9s} {'misses':>7s} {'resets':>6s}")
    table = []
    for track, boat in pairs:
        done = [x for x in runs if x["track"] == track and x["boat"] == boat and x.get("finish") is not None]
        if not done:
            print(f"{track:8s} {boat:14s}  0  (no run finished)")
            continue
        f = [x["finish"] for x in done]
        t = [x["time"] for x in done]
        row = {"track": track, "boat": boat, "n": len(done), "finish": f, "time": t,
               "finishMean": statistics.mean(f), "finishSd": statistics.stdev(f) if len(f) > 1 else 0.0,
               "timeMean": statistics.mean(t), "missed": [x["missed"] for x in done], "resets": [x["resets"] for x in done]}
        table.append(row)
        print(f"{track:8s} {boat:14s} {len(done):2d} {row['finishMean']:11.1f} {row['finishSd']:5.1f} {min(f):6.1f} {max(f):6.1f} "
              f"{row['timeMean']:9.1f} {sum(row['missed']):7d} {sum(row['resets']):6d}")
    if a.out:
        with open(a.out, "w", encoding="utf-8") as fh:
            json.dump({"args": vars(a), "knobs": knobs, "runs": runs, "table": table}, fh, indent=1)
    return 0 if all(x.get("finish") is not None for x in runs) else 1


if __name__ == "__main__":
    sys.exit(main())
