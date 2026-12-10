r"""The reference times of docs/gameplay_activities_plan.md (J0 p.3, J4): a bot alone on a course, each boat, each course,
several runs, the arms in turn -- through an OPEN editor's MCP (MCP race_bots: the editor's own "bots' race" road) --
and the medals a timeTrial job's par gives them (J4).

    python tools/job_reference.py --port <n> [--tracks classic,reef] [--boats small_yacht,fast_boat_13,police_boat]
                                  [--repeats 3] [--laps 1] [--level hard[,easy,...]] [--scale 4] [--debug 1]
                                  [--out <file.json>] [--judge <earlier.json>] [--medals 1.0,1.06,1.15]
    python tools/job_reference.py --from <file.json> [--judge <earlier.json>]     (no editor: a series written before)

--port names YOUR editor (test_cube.exe --editor --level=data/levels/wind_test.json --mcp-port=<n>), never the owner's
8128 unless he asked. Every run names every bot.* and race.* knob at the value it had after the series' first
reset_settings (an arm never inherits another's), frame.timeScale at --scale, bot.debug (the bots' vision, drawn) at
--debug; the camera hangs on the boat. An arm is (course, boat, bot level); arms in turn: run r goes through the arms
rotated by r. A run that has not finished in 600 s of the world's clock is stopped and counted as such.

A race writes what the bots learned (data/bot_memory/<level>/<boat>.json) as any race does: back the folder up before a
series that must not teach the owner's bots, and put it back after.

Prints a line a run and a table: per arm, `time` (the race's clock at the line + the penalties of missed gates and
put-backs -- what a job's medal is judged by, Race::PlayerResult) -- median, mean, sd, cv = sd / median, min, max --,
misses, put-backs, rsd (1.4826 x the median absolute deviation: the spread without the tail), inc (runs over the
median x 1.10: the bot's incidents), `drift` (the mean of the second half of the runs minus the first: the bot learns its boat as it
races, bot.learn), and `par` = the median rounded to 0.5 s; then each course's par as a job's "par" key.

--judge <earlier.json>: par comes from that series' HARD runs (the median an arm), and so does the noise: rcv, the
robust spread of one arm (1.4826 x the median absolute deviation, / the median: the bot's tail -- a gate circled for, a
knock, +10-80 % a run, about one run in five -- swamps an sd), the median rcv of the arms. Each run of this series gets
time / par and its medal (JobSystem.cpp's MedalFor: gold <= par x medals[0], silver <= x [1], bronze <= x [2]; --medals =
Job.h's default). The findings:
    hard -- the bot takes gold within the noise: the median time / par of ALL its runs is within 1 +- 2 x 1.2533 x rcv /
            sqrt(n) (the median's own spread; an arm of three runs is one bad run from a wrong median, so the series is
            judged whole); and each arm's median is within bronze both ways (par x [1/medals[2], medals[2]]): a par of
            another boat or course shows there;
    easy / medium -- no run is gold: the gold threshold cuts something;
    a run that did not finish.
Exit code: the findings of --judge, else 0 when every run finished.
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


def one_run(port, track, boat, level, a, base):
    mcp(port, "set_settings", {"set": base})
    mcp(port, "race_bots", {"track": track, "laps": a.laps, "boats": [{"kind": boat, "level": level}], "camera": 1})
    t0 = time.time()
    phases = []
    standing = None
    clock = 0.0
    fps = []
    while True:
        full = readouts(port)
        r = full["race"]
        if r["phase"] == "racing" and full.get("fps"):
            fps.append(full["fps"])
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
    return standing, phases, clock, time.time() - t0, statistics.median(fps) if fps else 0.0


def load_series(path):
    """The runs of a series this tool wrote; a run of a file from before --level took a list names its file's level."""
    data = json.load(open(path, encoding="utf-8"))
    level = data.get("args", {}).get("level", "hard")
    for row in data["runs"]:
        row.setdefault("level", level)
    return data["runs"]


def summarize(runs):
    """Per arm (course, boat, level), in the order the arms first ran."""
    arms = {}
    for row in runs:
        arms.setdefault((row["track"], row["boat"], row["level"]), []).append(row)
    table = []
    for (track, boat, level), rows in arms.items():
        done = [x for x in rows if x.get("finish") is not None]
        entry = {"track": track, "boat": boat, "level": level, "n": len(done), "runs": len(rows)}
        if done:
            t = [x["time"] for x in done]
            med = statistics.median(t)
            sd = statistics.stdev(t) if len(t) > 1 else 0.0
            half = len(t) // 2
            rsd = 1.4826 * statistics.median(abs(x - med) for x in t)
            entry.update({"time": t, "finish": [x["finish"] for x in done], "median": med, "mean": statistics.mean(t), "sd": sd,
                          "cv": sd / med if med > 0 else 0.0, "rsd": rsd, "rcv": rsd / med if med > 0 else 0.0,
                          "incidents": sum(1 for x in t if x > med * 1.10), "min": min(t), "max": max(t),
                          "drift": statistics.mean(t[half:]) - statistics.mean(t[:half]) if half else 0.0,
                          "missed": sum(x.get("missed") or 0 for x in done), "resets": sum(x.get("resets") or 0 for x in done),
                          "par": round(med * 2.0) / 2.0})
        table.append(entry)
    return table


def print_table(table):
    print(f"{'course':8s} {'boat':14s} {'level':6s} {'n':>5s} {'median':>7s} {'mean':>7s} {'sd':>5s} {'cv':>6s} {'rsd':>5s} {'inc':>3s} "
          f"{'min':>6s} {'max':>6s} {'miss':>4s} {'rst':>3s} {'drift':>6s} {'par':>6s}")
    for e in table:
        n = f"{e['n']}/{e['runs']}"
        if not e["n"]:
            print(f"{e['track']:8s} {e['boat']:14s} {e['level']:6s} {n:>5s}  (no run finished)")
            continue
        print(f"{e['track']:8s} {e['boat']:14s} {e['level']:6s} {n:>5s} {e['median']:7.1f} {e['mean']:7.1f} {e['sd']:5.1f} {100 * e['cv']:5.1f}% {e['rsd']:5.1f} {e['incidents']:3d} "
              f"{e['min']:6.1f} {e['max']:6.1f} {e['missed']:4d} {e['resets']:3d} {e['drift']:+6.1f} {e['par']:6.1f}")
    pars = {}
    for e in table:
        if e["n"] and e["level"] == "hard":
            pars.setdefault(e["track"], {})[e["boat"]] = e["par"]
    for track, par in pars.items():
        print(f'par of a {track} job: "par": {json.dumps(par)}')


def medal(ratio, medals):
    for name, k in zip(("gold", "silver", "bronze"), medals):
        if ratio <= k:
            return name
    return "none"


def judge(runs, reference, medals):
    """The findings of the module's doc: the hard series' median off par by more than the noise allows, an arm off by more
    than bronze, a gold of a slower bot, a run that did not finish."""
    ref = {(e["track"], e["boat"]): e for e in summarize(reference) if e["n"] and e["level"] == "hard"}
    if not ref:
        print("judge: the earlier series has no finished hard run")
        return 1
    rcv = statistics.median(e["rcv"] for e in ref.values())
    findings = 0
    hard = []
    print(f"\njudged by par = the earlier series' hard median an arm; its noise rcv {100 * rcv:.2f} % (the arms' median); "
          f"medals x{medals[0]:g} / x{medals[1]:g} / x{medals[2]:g}")
    for e in summarize(runs):
        r = ref.get((e["track"], e["boat"]))
        name = f"{e['track']:8s} {e['boat']:14s} {e['level']:6s}"
        if not r:
            print(f"  {name}  no par in the earlier series: not judged")
            continue
        if e["n"] < e["runs"]:
            findings += 1
            print(f"  {name}  FAIL: {e['runs'] - e['n']} run(s) did not finish")
        if not e["n"]:
            continue
        ratios = [t / r["par"] for t in e["time"]]
        got = " | ".join(f"{t:6.1f} x{q:.3f} {medal(q, medals)}" for t, q in zip(e["time"], ratios))
        gold = sum(1 for q in ratios if q <= medals[0])
        if e["level"] == "hard":
            hard += ratios
            m = statistics.median(ratios)
            ok = 1.0 / medals[2] <= m <= medals[2]
            verdict = (f"median x{m:.3f}, {gold} gold of {e['n']}" if ok else
                       f"FAIL: median x{m:.3f} -- past bronze from par {r['par']:.1f} (a par of another boat or course?)")
        else:
            ok = gold == 0
            verdict = "ok: no gold" if ok else f"FAIL: {gold} gold of {e['n']}"
        findings += 0 if ok else 1
        print(f"  {name}  par {r['par']:6.1f}  {verdict}")
        print(f"      {got}")
    if hard:
        m = statistics.median(hard)
        band = 2.0 * 1.2533 * rcv / len(hard) ** 0.5
        ok = abs(m - 1.0) <= band
        findings += 0 if ok else 1
        gold = sum(1 for q in hard if q <= medals[0])
        print(f"  hard, all {len(hard)} runs: median x{m:.4f} {'within' if ok else 'FAIL: off'} 1 +- {band:.4f}; {gold} gold, "
              f"{sum(1 for q in hard if medals[0] < q <= medals[1])} silver, {sum(1 for q in hard if medals[1] < q <= medals[2])} bronze, "
              f"{sum(1 for q in hard if q > medals[2])} none")
    print(f"judge: {findings} finding(s)")
    return findings


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--tracks", default="classic,reef")
    ap.add_argument("--boats", default="small_yacht,fast_boat_13,police_boat")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--laps", type=int, default=1)
    ap.add_argument("--level", default="hard", help="a bot level or a list: easy, medium, hard")
    ap.add_argument("--scale", type=float, default=4.0)
    ap.add_argument("--debug", type=int, default=1)
    ap.add_argument("--out", default="")
    ap.add_argument("--from", dest="from_file", default="", help="a series written before: no editor, no runs")
    ap.add_argument("--judge", default="", help="a series whose hard runs give par and noise")
    ap.add_argument("--medals", default="1.0,1.06,1.15")
    a = ap.parse_args()
    medals = [float(x) for x in a.medals.split(",")]
    levels = a.level.split(",")
    if len(medals) != 3 or any(x not in ("easy", "medium", "hard") for x in levels):
        ap.error("--medals takes three numbers, --level easy / medium / hard")

    if a.from_file:
        runs = load_series(a.from_file)
    else:
        if not a.port:
            ap.error("--port (your editor) or --from (a series written before)")
        with socket.socket() as s:
            if s.connect_ex(("127.0.0.1", a.port)) != 0:
                print(f"job_reference: nothing listens on {a.port} (start an editor with --editor --mcp-port={a.port})")
                return 2
        arms = [(t, b, lv) for t in a.tracks.split(",") for b in a.boats.split(",") for lv in levels]

        stop_play(a.port)
        mcp(a.port, "reset_settings", {})
        knobs = json.loads(mcp(a.port, "get_settings", {"names": "bot.;race."}))["values"]
        knobs["bot.debug"] = float(a.debug)
        knobs["frame.timeScale"] = a.scale
        base = ";".join(f"{k}:{v:g}" for k, v in sorted(knobs.items()))
        print(f"job_reference: {len(arms)} arms x {a.repeats}, {a.laps} lap(s), x{a.scale:g}; every run names {len(knobs)} knobs")

        runs = []
        try:
            for r in range(a.repeats):
                order = arms[r % len(arms):] + arms[:r % len(arms)]
                for track, boat, level in order:
                    standing, phases, clock, real, fps = one_run(a.port, track, boat, level, a, base)
                    row = {"repeat": r, "track": track, "boat": boat, "level": level, "scale": a.scale, "phases": phases,
                           "real": round(real, 1), "fps": round(fps, 1)}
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
        if a.out:
            with open(a.out, "w", encoding="utf-8") as fh:
                json.dump({"args": vars(a), "knobs": knobs, "runs": runs, "table": summarize(runs)}, fh, indent=1)

    print()
    print_table(summarize(runs))
    if a.judge:
        return judge(runs, load_series(a.judge), medals)
    return 0 if all(x.get("finish") is not None for x in runs) else 1


if __name__ == "__main__":
    sys.exit(main())
