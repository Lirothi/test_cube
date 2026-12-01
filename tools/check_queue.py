#!/usr/bin/env python3
"""Architecture plan R18.2 (review 10.2.9): every command list of a frame reaches a queue through the RHI.

`frame.rhiThread` 1 runs every queue op of a frame in flight on the RHI thread (`Renderer::Rhi().Run`, AGENTS.md
"Threads and GPU lifetime"); a list submitted straight to a queue from anywhere else races it. The rule held by
discipline alone. This script holds it: `ExecuteCommandLists(` outside sources/rhi/ is a finding, unless the line says
why it may -- `// rhi-ok: <why>` (a self-test with a device and a queue of its own that runs instead of the app).
Comment text is ignored. Exit code = number of findings.

    python tools/check_queue.py
    python tools/check_queue.py --selftest   # the rule against planted lines: a call, a commented call, a marked call
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1] / "sources"
CALL = re.compile(r"\bExecuteCommandLists\s*\(")
MARK = re.compile(r"//\s*rhi-ok:\s*\S")


def strip_comments(line: str) -> str:
    line = re.sub(r"/\*.*?\*/", "", line)
    at = line.find("//")
    return line if at < 0 else line[:at]


def scan(rel: str, text: str):
    found = []
    in_block = False
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw
        if in_block:
            end = line.find("*/")
            if end < 0:
                continue
            line = line[end + 2:]
            in_block = False
        if "/*" in line and "*/" not in line[line.find("/*"):]:
            line = line[: line.find("/*")]
            in_block = True
        if CALL.search(strip_comments(line)) and not MARK.search(raw):
            found.append((rel, number, raw.strip()))
    return found


def selftest() -> int:
    cases = [
        ("rendering/x.cpp", "    queue->ExecuteCommandLists(1, lists);\n", 1),
        ("rendering/x.cpp", "    // queue->ExecuteCommandLists(1, lists);\n", 0),
        ("rendering/x.cpp", "    /* queue->ExecuteCommandLists(1, lists); */\n", 0),
        ("rendering/x.cpp", "    queue->ExecuteCommandLists(1, lists); // rhi-ok: its own device and queue\n", 0),
        ("rendering/x.cpp", "    queue->ExecuteCommandLists(1, lists); // rhi-ok:\n", 1),  # a mark says why
    ]
    failed = 0
    for rel, text, expected in cases:
        got = len(scan(rel, text))
        if got != expected:
            failed += 1
            print(f"selftest FAIL: {text.strip()!r}: {got} finding(s), expected {expected}")
    print(f"selftest: {len(cases) - failed} of {len(cases)} cases hold")
    return failed


def main() -> int:
    if "--selftest" in sys.argv:
        return selftest()
    findings = []
    for path in sorted(ROOT.rglob("*")):
        if path.suffix not in (".cpp", ".h"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        if rel.startswith("rhi/"):
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        findings += scan(rel, text)
    for rel, number, snippet in findings:
        print(f"{rel}:{number}: ExecuteCommandLists outside sources/rhi/: {snippet[:110]}")
    print(f"check_queue: {len(findings)} finding(s)")
    return len(findings)


if __name__ == "__main__":
    sys.exit(main())
