#!/usr/bin/env python3
"""Architecture plan R22.a: one range a knob, one road to it. A setting's range lives in its registry row
(TC_SETTING_RANGE, sources/app/settings/*SettingRows.cpp); the hand-written tabs draw a ranged setting with DrawSetting /
DrawSettingInt, which take the range from the row, and never with constants of their own. A row with no two-sided range
(clamped on one side, or not at all) is drawn with DrawSettingSpan / DrawSettingSpanInt: the slider's span is the
widget's own, the value goes through the row -- its clamp, its side effects -- as a --set does.

  * every ImGui::Slider* / ImGui::Drag* call in the tabs (FILES) carries `// range-ok: <why>` -- on a line of its
    statement up to the call's own line (a value with no row, a widget that edits something else) -- or it is a finding;
  * such a widget that writes a field a row writes (the last name of what it points at = the last name of an
    assignment in the row's apply) goes through that row instead (DrawSettingSpan), or its reason starts with
    `own write:` and says why it may not;
  * every DrawSetting / DrawSettingInt names its setting as a string literal, and that name is a TC_SETTING_RANGE row;
  * every DrawSettingSpan / DrawSettingSpanInt names a TC_SETTING row (a ranged one takes DrawSetting) and carries
    `// range-ok: <why>` for its span.
Exit code = findings.

    python tools/check_ranges.py              # check
    python tools/check_ranges.py --list       # every widget of the tabs and how it is drawn
    python tools/check_ranges.py --selftest   # each rule's breach is caught; the good cases are not
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1] / "sources"
FILES = ("app/ui/DeveloperTab*.cpp",)
ROWS = "app/settings/*SettingRows.cpp"

WIDGET = re.compile(r"\bImGui::((?:Slider|Drag)\w*)\(")
DRAW = re.compile(r"\b(DrawSetting(?:Int)?)\(\s*([^,)]*)")
SPAN = re.compile(r"\b(DrawSettingSpan(?:Int)?)\(\s*([^,)]*)")
ROW = re.compile(r"\b(TC_SETTING|TC_SETTING_RANGE)\(\s*\"([^\"]+)\"")
REASON = re.compile(r"//\s*range-ok:\s*(\S.*)?$")
ASSIGN = re.compile(r"([A-Za-z_][\w.:>\-]*)\s*=(?!=)")
OWN_WRITE = "own write:"


def call_args(text, open_paren):
    """The top-level arguments of the call whose '(' is at open_paren: [(start, end)], and the index of its ')'."""
    depth, start, args, i = 0, open_paren + 1, [], open_paren
    quote = None
    while i < len(text):
        ch = text[i]
        if quote:
            if ch == "\\":
                i += 1
            elif ch == quote:
                quote = None
        elif ch in "\"'":
            quote = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                args.append((start, i))
                return args, i
        elif ch == "," and depth == 1:
            args.append((start, i))
            start = i + 1
        i += 1
    return args, len(text)


def last_name(expr):
    """The last identifier of an lvalue or a pointer argument: `&render::g_x_game` -> g_x_game, `&c.cfg.bias` -> bias."""
    expr = re.sub(r"\[[^\]]*\]\s*$", "", expr.strip().lstrip("&").strip())
    m = re.search(r"(\w+)\W*$", expr)
    return m.group(1) if m else ""


def statement_start(lines, at):
    """The first line of the statement whose line `at` holds a widget: back to the line after one that ends a statement
    or opens / closes a block (a comment after it aside)."""
    s = at
    while s > 0 and not re.search(r"[;{}]\s*(//.*)?$", lines[s - 1].rstrip()):
        s -= 1
    return s


def reason_of(lines, i):
    reasons = [REASON.search(lines[k]) for k in range(statement_start(lines, i), i + 1)]
    reasons = [r for r in reasons if r]
    return reasons[-1] if reasons else None


def check(files, rows, out=print, listing=False):
    """files: {relative path: text}; rows: (ranged names, plain names, {field: [row names that write it]}).
    Returns the number of findings."""
    ranged, plain, targets = rows
    findings = 0
    for path in sorted(files):
        lines = files[path].split("\n")
        code_lines = [line.split("//")[0] for line in lines]
        code = "\n".join(code_lines)
        starts = [0]
        for line in code_lines:
            starts.append(starts[-1] + len(line) + 1)
        line_of = lambda pos: next(k for k in range(len(starts) - 1) if starts[k + 1] > pos)  # noqa: E731
        for m in WIDGET.finditer(code):
            i = line_of(m.start())
            reason = reason_of(lines, i)
            if not reason:
                out(f"{path}:{i + 1}: ImGui::{m.group(1)} with its own range: draw it with DrawSetting, or say "
                    f"why not (// range-ok: <why>)")
                findings += 1
                continue
            why = (reason.group(1) or "").strip()
            if not why:
                out(f"{path}:{i + 1}: ImGui::{m.group(1)}: range-ok without a reason")
                findings += 1
                continue
            args, _ = call_args(code, m.end() - 1)
            field = last_name(code[args[1][0]:args[1][1]]) if len(args) > 1 else ""
            owners = targets.get(field, [])
            if owners and not why.startswith(OWN_WRITE):
                out(f"{path}:{i + 1}: ImGui::{m.group(1)} writes {field}, which row {' / '.join(owners)} writes: "
                    f"DrawSettingSpan(\"{owners[0]}\", ...) puts it through the row, or `// range-ok: {OWN_WRITE} <why>`")
                findings += 1
            elif listing:
                out(f"{path}:{i + 1}: ImGui::{m.group(1)} range-ok: {why}")
        for m in DRAW.finditer(code):
            i = line_of(m.start())
            if re.search(r"\b(bool|void)\s+(\w+::)?DrawSetting", code_lines[i]):
                continue  # its declaration or definition
            arg = m.group(2).strip()
            lit = re.fullmatch(r"\"([^\"]+)\"", arg)
            if not lit:
                out(f"{path}:{i + 1}: {m.group(1)}({arg}...): the setting's name is not a string literal")
                findings += 1
            elif lit.group(1) in ranged:
                if listing:
                    out(f"{path}:{i + 1}: {m.group(1)} {lit.group(1)}")
            elif lit.group(1) in plain:
                out(f"{path}:{i + 1}: {m.group(1)}(\"{lit.group(1)}\"): the row has no range (TC_SETTING, not "
                    f"TC_SETTING_RANGE): DrawSettingSpan with the widget's span")
                findings += 1
            else:
                out(f"{path}:{i + 1}: {m.group(1)}(\"{lit.group(1)}\"): no such setting row")
                findings += 1
        for m in SPAN.finditer(code):
            i = line_of(m.start())
            if re.search(r"\b(bool|void)\s+(\w+::)?DrawSetting", code_lines[i]):
                continue
            arg = m.group(2).strip()
            lit = re.fullmatch(r"\"([^\"]+)\"", arg)
            reason = reason_of(lines, i)
            if not lit:
                out(f"{path}:{i + 1}: {m.group(1)}({arg}...): the setting's name is not a string literal")
                findings += 1
            elif lit.group(1) in ranged:
                out(f"{path}:{i + 1}: {m.group(1)}(\"{lit.group(1)}\"): a ranged row -- DrawSetting takes its range")
                findings += 1
            elif lit.group(1) not in plain:
                out(f"{path}:{i + 1}: {m.group(1)}(\"{lit.group(1)}\"): no such setting row")
                findings += 1
            elif not reason or not (reason.group(1) or "").strip():
                out(f"{path}:{i + 1}: {m.group(1)}(\"{lit.group(1)}\"): its span is its own -- say why "
                    f"(// range-ok: <why>)")
                findings += 1
            elif listing:
                out(f"{path}:{i + 1}: {m.group(1)} {lit.group(1)} range-ok: {reason.group(1).strip()}")
    return findings


def parse_rows(texts):
    """(ranged names, plain names, {field: [row names]}) from the rows' source texts. A row's fields are the last names
    of the assignments in its apply that reach outside it (an lvalue with a '.', '::' or '->')."""
    ranged, plain, targets = set(), set(), {}
    for text in texts:
        for m in ROW.finditer(text):
            kind, name = m.group(1), m.group(2)
            (ranged if kind == "TC_SETTING_RANGE" else plain).add(name)
            args, _ = call_args(text, text.index("(", m.start()))
            apply_index = 5 if kind == "TC_SETTING_RANGE" else 3
            if len(args) <= apply_index:
                continue
            body = text[args[apply_index][0]:args[apply_index][1]]
            for a in ASSIGN.finditer(body):
                lvalue = a.group(1)
                if body[a.end() - 2:a.end() - 1] in "!<>+-*/%&|^" and body[a.end() - 2] != " ":
                    continue
                after_call = a.start() > 0 and body[a.start() - 1] in ".:>"  # c.scene.CascadeConfig().bias
                if not re.search(r"\.|::|->", lvalue) and not after_call:
                    continue
                field = last_name(lvalue)
                if field and name not in targets.setdefault(field, []):
                    targets[field].append(name)
    return ranged, plain, targets


def load():
    files = {}
    for pattern in FILES:
        for p in sorted(ROOT.glob(pattern)):
            files[p.relative_to(ROOT).as_posix()] = p.read_text(encoding="utf-8", errors="replace")
    texts = [p.read_text(encoding="utf-8", errors="replace") for p in sorted(ROOT.glob(ROWS))]
    return files, parse_rows(texts)


def selftest():
    rows = parse_rows([
        'TC_SETTING_RANGE("a.ranged", Float, 0, 0.0f, 1.0f, [](C& c, float v) { c.s.a = v; return true; }, R),\n'
        'TC_SETTING_RANGE("b.int", Int, 0, 1.0f, 8.0f, [](C& c, float v) { c.s.b = (int)v; return true; }, R),\n'
        'TC_SETTING("c.plain", Float, 0, [](C&, float v) { render::g_plain_game = std::max(0.0f, v); return true; }, R),\n'
        'TC_SETTING("e.local", Float, 0, [](C& c, float v) { const float f = v * 2.0f; c.s.e = f; return true; }, R),\n'
        'TC_SETTING("f.call", Float, 0, [](C& c, float v) { c.scene.Cfg().bias = std::max(0.0f, v); return true; }, R),\n'])
    cases = [
        ("a bare slider", 'ImGui::SliderFloat("X", &x, 0.0f, 1.0f);', 1),
        ("a reason on the line", 'ImGui::SliderFloat("X", &x, 0.0f, 1.0f); // range-ok: no row', 0),
        ("a reason above, in the statement", 'y = 1;\n// range-ok: a UI band\nGRAPHICS_CONTROL(X, "x",\n'
                                             '    ImGui::DragFloat("X", &x, 0.1f, 0.0f, 9.0f));', 0),
        ("a reason in the statement before", '// range-ok: not this one\ny = 1;\nImGui::SliderInt("X", &x, 0, 3);', 1),
        ("an empty reason", 'ImGui::SliderInt("X", &x, 0, 3); // range-ok:', 1),
        ("a ranged row", 'GRAPHICS_CONTROL(X, "x", DrawSetting("a.ranged", "X", "%.2f"));', 0),
        ("an int row", 'if (DrawSettingInt("b.int", "N")) { y = 2; }', 0),
        ("a row with no range", 'DrawSetting("c.plain", "X");', 1),
        ("no such row", 'DrawSetting("d.none", "X");', 1),
        ("a name not a literal", 'DrawSetting(name, "X");', 1),
        ("a widget in a comment", '// ImGui::SliderFloat("X", &x, 0, 1) was here', 0),
        ("a widget writing a row's field", '// range-ok: one side only\n'
                                           'ImGui::SliderFloat("X", &render::g_plain_game, 0.0f, 9.0f);', 1),
        ("the same, its own write said why", '// range-ok: own write: the row also moves y\n'
                                             'ImGui::SliderFloat("X", &render::g_plain_game, 0.0f, 9.0f);', 0),
        ("a widget writing a ranged row's field", 'ImGui::SliderFloat("X", &cfg.a, 0.0f, 1.0f); // range-ok: x', 1),
        ("a field behind a call's result", 'ImGui::SliderFloat("X", &cfg.bias, 0.0f, 1.0f); // range-ok: x', 1),
        ("a local of an apply is no field",'ImGui::SliderFloat("X", &f, 0.0f, 1.0f); // range-ok: x', 0),
        ("a span of a plain row", 'DrawSettingSpan("c.plain", "X", 0.0f, 9.0f); // range-ok: clamped below only', 0),
        ("a span without a reason", 'DrawSettingSpan("c.plain", "X", 0.0f, 9.0f);', 1),
        ("a span of a ranged row", 'DrawSettingSpanInt("b.int", "N", 1, 8); // range-ok: x', 1),
        ("a span of no row", 'DrawSettingSpan("d.none", "X", 0.0f, 1.0f); // range-ok: x', 1),
    ]
    failed = 0
    for label, text, want in cases:
        got = check({"case.cpp": text}, rows, out=lambda _m: None)
        ok = got == want
        failed += 0 if ok else 1
        print(f"  {'ok  ' if ok else 'FAIL'} {label}: {got} finding(s), {want} wanted")
    print(f"check_ranges self-test: {'PASS' if not failed else 'FAIL'} ({len(cases)} cases, {failed} wrong)")
    return failed


def main():
    if "--selftest" in sys.argv:
        return selftest()
    files, rows = load()
    findings = check(files, rows, listing="--list" in sys.argv)
    stripped = ["\n".join(line.split("//")[0] for line in t.split("\n")) for t in files.values()]
    widgets = sum(len(WIDGET.findall(t)) for t in stripped)
    draws = sum(len(DRAW.findall(t)) for t in stripped)
    spans = sum(len(SPAN.findall(t)) for t in stripped)
    print(f"check_ranges: {len(files)} files, {widgets} ImGui sliders / drags, {draws} DrawSetting calls, {spans} "
          f"DrawSettingSpan calls, {len(rows[0])} ranged rows, {sum(len(v) for v in rows[2].values())} row fields, "
          f"{findings} finding(s)")
    return findings


if __name__ == "__main__":
    sys.exit(main())
