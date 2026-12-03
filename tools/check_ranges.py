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
The Environment Inspector (INSPECTOR) edits a level's sections, whose keys are a table (core/schema/KeyTable.h, the
headers *SettingsJson.h): a key the table clamps on both sides (`.Clamp(lo, hi)`) has its one range there.
  * a Draw function names its section's table first (`const auto keys = useKeys(X::Keys());`), and the group it then
    writes (`groupKey = "moon";`) is that table's nested section of the name -- a group the table has not (the time of
    day's "sun") has no keys; a part of a Draw function (R25: DrawTimeOfDayMoon, DrawBloomSun) names none of its own: it
    is checked under the table and the group in force where it is called;
  * dragF of a key its section clamps on both sides is dragKey (dragKeyInt for an int member, sliderKey for a float
    drawn as a slider), which takes that clamp; dragKey / sliderKey / dragKeyInt name such a key (a float member / an
    int one);
  * every ImGui::Slider* / ImGui::Drag* call carries `// range-ok: <why>`, and one that writes a key so clamped (the
    first `tgt()["key"]` / `withField("key"` after it) says `own write: <why>`.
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
INSPECTOR = ("editor/ui/EnvironmentInspector*.cpp",)
TABLES = ("app/scene/*Json.h", "rendering/core/*Json.h")  # the level sections' tables of keys
# The structs their members live in: the settings, the tables' own headers (DirectionalLightJson's values), the wind's
# state and the local lights' descs (R22.c).
STRUCTS = ("rendering/**/*Settings.h", "rendering/wind/WindState.h", "rendering/lighting/SpotLight.h",
           "rendering/lighting/PointLight.h") + TABLES

TABLE_FN = re.compile(r"const\s+schema::Table<([\w:]+)>&\s+(\w+)\(\)\s*\{")
SUBTABLE = re.compile(r"static\s+const\s+schema::Table<[\w:]+>\s+(\w+)\s*\{")
ENTRY = re.compile(r"schema::(Field|Nested|Custom)(?:<\w+>)?\(\s*\"([^\"]+)\"")
WHOLE = ("int", "std::uint32_t", "uint32_t", "unsigned", "std::int32_t", "int32_t")
FUNC = re.compile(r"^void EnvironmentInspector::(\w+)\(", re.M)
USE_KEYS = re.compile(r"\buseKeys\(\s*([\w:]+)\(\)\s*\)")
GROUP = re.compile(r"\bgroupKey\s*=(?!=)\s*([^;]+);|\bgroupKey\.clear\(\)")
DRAG = re.compile(r"(?<![\w.:>])(dragF|dragKey|dragKeyInt|sliderKey)\(")
CALL = re.compile(r"(?<![\w.:>])(Draw\w+)\(")  # R25: a call of another Draw function of the Inspector (a part)
WRITES = re.compile(r"(?:tgt\(\)\s*\[|withField\()\s*\"(\w+)\"")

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


def strip_code(text):
    """The text with its comments blanked (newlines kept, so positions and line numbers hold) and its strings kept."""
    out, i, n = [], 0, len(text)
    while i < n:
        ch = text[i]
        if ch in "\"'":
            j = i + 1
            while j < n and text[j] != ch and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def block_end(code, open_brace):
    """The index of the '}' matching the '{' at open_brace (strings skipped)."""
    _args, close = call_args(code, open_brace)
    return close


def parse_structs(texts):
    """{struct name: {member: type}} -- a member is a declaration at the start of a line of the struct's body."""
    structs = {}
    for text in texts:
        code = strip_code(text)
        for m in re.finditer(r"\bstruct\s+(\w+)\s*(?::[^{;]*)?\{", code):
            body = code[m.end():block_end(code, m.end() - 1)]
            members = structs.setdefault(m.group(1), {})
            for d in re.finditer(r"^\s*(?:const\s+)?([\w:]+)\s+(\w+)\s*(?:=|\{|;|\[)", body, re.M):
                members.setdefault(d.group(2), d.group(1))
    return structs


def number(text):
    try:
        return float(text.strip().rstrip("fF"))
    except ValueError:
        return text.strip()


def parse_tables(headers, structs):
    """{"Namespace::Function": section} from [(namespace = the header's stem, text)]. A section is {key: entry}, an entry
    {"kind": clamp | atLeast | none | nested | custom, "lo", "hi", "whole": True / False / None (unknown member),
    "section": the nested one}."""
    tables = {}
    for stem, text in headers:
        code = strip_code(text)
        for fm in TABLE_FN.finditer(code):
            struct, fn = fm.group(1).split("::")[-1], fm.group(2)  # vfx::WindState: the struct WindState
            body = code[fm.end():block_end(code, fm.end() - 1)]
            members = structs.get(struct, {})
            sections, nested = {}, {}
            for sm in SUBTABLE.finditer(body):
                inner = body.index("{", sm.end())  # `{ {`: the list of keys
                args, _ = call_args(body, inner)
                section = sections.setdefault(sm.group(1), {})
                for a, b in args:
                    entry_text = body[a:b]
                    em = ENTRY.search(entry_text)
                    if not em:
                        continue
                    kind, key = em.group(1), em.group(2)
                    entry = {"kind": "custom", "lo": None, "hi": None, "whole": None, "section": None}
                    if kind == "Nested":
                        target = re.search(r"\"\s*,\s*(\w+)\s*\)", entry_text)
                        entry["kind"] = "nested"
                        nested[(sm.group(1), key)] = target.group(1) if target else ""
                    elif kind == "Field":
                        clamp = re.search(r"\.Clamp\(\s*([^,]+),\s*([^)]+)\)", entry_text)
                        at_least = re.search(r"\.AtLeast\(\s*([^)]+)\)", entry_text)
                        member = re.search(r"&S::(\w+)", entry_text)
                        mtype = members.get(member.group(1)) if member else None
                        entry["whole"] = None if mtype is None else mtype in WHOLE
                        if clamp:
                            entry.update(kind="clamp", lo=number(clamp.group(1)), hi=number(clamp.group(2)))
                        elif at_least:
                            entry.update(kind="atLeast", lo=number(at_least.group(1)))
                        else:
                            entry["kind"] = "none"
                    section[key] = entry
            for (owner, key), target in nested.items():
                sections[owner][key]["section"] = sections.get(target)
            ret = re.search(r"\breturn\s+(\w+)\s*;", body)
            if ret and ret.group(1) in sections:
                tables[f"{stem}::{fn}"] = sections[ret.group(1)]
    return tables


def check_inspector(files, tables, out=print, listing=False):
    """files: {relative path: text}; tables: parse_tables'. Returns the number of findings.
    R25: a Draw function cut into parts (DrawTimeOfDayMoon, DrawBloomSun...) -- a part names no table of its own: it
    runs under the table and the group in force where its caller calls it (useKeys' scope and groupKey are members),
    so it is checked under those. Walked until the calls' contexts stop changing (a part of a part); a part called
    under two different contexts gets none."""
    inherited = {}
    for _ in range(4):
        calls = {}
        _check_inspector(files, tables, inherited, calls, lambda _m: None, False)
        if calls == inherited:
            break
        inherited = calls
    return _check_inspector(files, tables, inherited, {}, out, listing)


def _check_inspector(files, tables, inherited, calls, out, listing):
    findings = 0
    names = {m.group(1) for text in files.values() for m in FUNC.finditer(strip_code(text))}
    for path in sorted(files):
        text = files[path]
        lines = text.split("\n")
        code = strip_code(text)
        line_of = lambda pos: code.count("\n", 0, pos)  # noqa: E731
        funcs = [(0, "")] + [(m.start(), m.group(1)) for m in FUNC.finditer(code)]
        for f, (start, fname) in enumerate(funcs):
            end = funcs[f + 1][0] if f + 1 < len(funcs) else len(code)
            events = []
            for m in USE_KEYS.finditer(code, start, end):
                events.append((m.start(), "use", m))
            for m in GROUP.finditer(code, start, end):
                events.append((m.start(), "group", m))
            for m in DRAG.finditer(code, start, end):
                events.append((m.start(), "drag", m))
            for m in WIDGET.finditer(code, start, end):
                events.append((m.start(), "widget", m))
            for m in CALL.finditer(code, start, end):
                if m.group(1) in names and m.group(1) != fname:
                    events.append((m.start(), "call", m))
            tname, group = inherited.get(fname, (None, ""))
            table = tables.get(tname) if tname else None
            for pos, what, m in sorted(events, key=lambda e: e[0]):
                i = line_of(pos)
                if what == "use":
                    tname = "::".join(m.group(1).split("::")[-2:])
                    table = tables.get(tname)
                    group = ""
                    if table is None:
                        out(f"{path}:{i + 1}: useKeys({m.group(1)}()): no table of keys by that name in {TABLES}")
                        findings += 1
                    continue
                if what == "group":
                    value = (m.group(1) or "").strip()
                    lit = re.fullmatch(r"\"(\w*)\"", value)
                    group = "" if m.group(1) is None else (lit.group(1) if lit else "?")
                    continue
                if what == "call":
                    here = (tname if table is not None else None, group)
                    callee = m.group(1)
                    calls[callee] = here if calls.get(callee, here) == here else (None, "")
                    continue
                section = None
                if table is not None:
                    if group == "":
                        section = table
                    elif group in table and table[group]["kind"] == "nested":
                        section = table[group]["section"]
                if what == "drag":
                    if re.search(r"\bvoid\s+EnvironmentInspector::$", code[code.rfind("\n", 0, pos) + 1:pos]):
                        continue  # its definition
                    fn = m.group(1)
                    args, _ = call_args(code, m.end() - 1)
                    key_arg = code[args[1][0]:args[1][1]].strip() if len(args) > 1 else ""
                    lit = re.fullmatch(r"\"([^\"]+)\"", key_arg)
                    if not lit:
                        if fn != "dragF":
                            out(f"{path}:{i + 1}: {fn}({key_arg}...): the key is not a string literal")
                            findings += 1
                        continue
                    key = lit.group(1)
                    entry = section.get(key) if section is not None else None
                    where = f"group '{group}'" if group else "its section"
                    if fn == "dragF":
                        if entry is not None and entry["kind"] == "clamp":
                            take = "dragKeyInt" if entry["whole"] else "dragKey"
                            out(f"{path}:{i + 1}: dragF(\"{key}\") with its own span: the table clamps it to "
                                f"[{entry['lo']}, {entry['hi']}] -- {take} takes that range")
                            findings += 1
                        elif listing:
                            out(f"{path}:{i + 1}: dragF {key} ({entry['kind'] if entry else 'no table key'})")
                        continue
                    if section is None:
                        out(f"{path}:{i + 1}: {fn}(\"{key}\"): {fname} has no table of keys for {where} "
                            f"(useKeys(X::Keys()) first)")
                        findings += 1
                    elif entry is None:
                        out(f"{path}:{i + 1}: {fn}(\"{key}\"): no such key in {where}'s table")
                        findings += 1
                    elif entry["kind"] != "clamp":
                        out(f"{path}:{i + 1}: {fn}(\"{key}\"): the table does not clamp it on both sides "
                            f"({entry['kind']}) -- dragF with the widget's own span")
                        findings += 1
                    elif fn == "dragKeyInt" and entry["whole"] is not True:
                        out(f"{path}:{i + 1}: dragKeyInt(\"{key}\"): its member is "
                            f"{'a float' if entry['whole'] is False else 'of a type not found'} -- dragKey")
                        findings += 1
                    elif fn in ("dragKey", "sliderKey") and entry["whole"] is not False:
                        out(f"{path}:{i + 1}: dragKey(\"{key}\"): its member is "
                            f"{'an int' if entry['whole'] else 'of a type not found'} -- dragKeyInt")
                        findings += 1
                    elif listing:
                        out(f"{path}:{i + 1}: {fn} {key} [{entry['lo']}, {entry['hi']}]")
                    continue
                # an ImGui slider / drag of its own
                reason = reason_of(lines, i)
                why = (reason.group(1) or "").strip() if reason else ""
                if not why:
                    out(f"{path}:{i + 1}: ImGui::{m.group(1)} with its own range: say why (// range-ok: <why>)")
                    findings += 1
                    continue
                last = min(len(lines), i + 10)
                written = WRITES.search(code, pos, sum(len(x) + 1 for x in lines[:last]))
                key = written.group(1) if written else ""
                entry = section.get(key) if section is not None and key else None
                if entry is not None and entry["kind"] == "clamp" and not why.startswith(OWN_WRITE):
                    take = "dragKeyInt" if entry["whole"] else "dragKey"
                    out(f"{path}:{i + 1}: ImGui::{m.group(1)} writes \"{key}\", which the table clamps to "
                        f"[{entry['lo']}, {entry['hi']}]: {take}, or `// range-ok: {OWN_WRITE} <why>`")
                    findings += 1
                elif listing:
                    out(f"{path}:{i + 1}: ImGui::{m.group(1)} range-ok: {why}")
    return findings


def load_inspector():
    files = {}
    for pattern in INSPECTOR:
        for p in sorted(ROOT.glob(pattern)):
            files[p.relative_to(ROOT).as_posix()] = p.read_text(encoding="utf-8", errors="replace")
    structs = parse_structs(p.read_text(encoding="utf-8", errors="replace")
                            for pattern in STRUCTS for p in sorted(ROOT.glob(pattern)))
    headers = [(p.stem, p.read_text(encoding="utf-8", errors="replace"))
               for pattern in TABLES for p in sorted(ROOT.glob(pattern))]
    return files, parse_tables(headers, structs)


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
    header = ('struct T\n{\n    float a = 0.0f;\n    int n = 1;\n    float b = 0.0f;\n    float c = 0.0f;\n};\n'
              'namespace TJson\n{\ninline const schema::Table<T>& Keys()\n{\n    using S = T;\n'
              '    static const schema::Table<S> sub{ { schema::Field("m", &S::c).Clamp(0.0f, 5.0f) } };\n'
              '    static const schema::Table<S> table{ {\n'
              '        schema::Field("a", &S::a).Tolerant().Clamp(0.0f, 1.0f), // a comment, (\n'
              '        schema::Field("n", &S::n).Clamp(1.0f, 8.0f),\n'
              '        schema::Field("b", &S::b).AtLeast(0.0f),\n'
              '        schema::Nested<S>("sub", sub),\n    } };\n    return table;\n}\n} // namespace TJson\n')
    # R22.c: a table over a struct in a namespace (vfx::WindState), the struct in another header.
    wind_struct = 'namespace ns\n{\nstruct W\n{\n    float  s   = 0.0f; // aligned\n    int k = 2;\n};\n}\n'
    wind_header = ('namespace WJson\n{\ninline const schema::Table<ns::W>& Keys()\n{\n    using S = ns::W;\n'
                   '    static const schema::Table<S> table{ {\n'
                   '        schema::Field("s", &S::s).Clamp(0.0f, 1.0f),\n'
                   '        schema::Field("k", &S::k).Clamp(1.0f, 4.0f),\n    } };\n    return table;\n}\n}\n')
    tables = parse_tables([("TJson", header), ("WJson", wind_header)], parse_structs([header, wind_struct]))

    def insp(body, use="TJson::Keys", name="DrawT"):
        head = f"    const auto keys = useKeys({use}());\n" if use else ""
        return f"void EnvironmentInspector::{name}()\n{{\n{head}{body}\n}}\n"

    def part(body):
        return f"void EnvironmentInspector::DrawTPart()\n{{\n{body}\n}}\n"

    inspector_cases = [
        ("dragKey of a clamped float", insp('dragKey("A", "a", 0.5f, 0.01f);'), 0),
        ("dragF of a clamped float", insp('dragF("A", "a", 0.5f, 0.01f, 0.0f, 1.0f);'), 1),
        ("dragF of a key clamped below only", insp('dragF("B", "b", 1.0f, 0.1f, 0.0f, 9.0f);'), 0),
        ("dragKey of a key clamped below only", insp('dragKey("B", "b", 1.0f, 0.1f);'), 1),
        ("dragKey of an int member", insp('dragKey("N", "n", 2.0f, 1.0f);'), 1),
        ("dragKeyInt of an int member", insp('dragKeyInt("N", "n", 2);'), 0),
        ("dragKeyInt of a float member", insp('dragKeyInt("A", "a", 0);'), 1),
        ("dragKey of no such key", insp('dragKey("Z", "z", 0.0f, 0.1f);'), 1),
        ("a nested group's key", insp('groupKey = "sub";\ndragKey("M", "m", 1.0f, 0.1f);'), 0),
        ("dragF of a nested group's clamped key", insp('groupKey = "sub";\ndragF("M", "m", 1.0f, 0.1f, 0.0f, 5.0f);'), 1),
        ("a group the table has not", insp('groupKey = "sun";\ndragF("A", "a", 0.5f, 0.01f, 0.0f, 1.0f);'), 0),
        ("dragKey in a group the table has not", insp('groupKey = "sun";\ndragKey("A", "a", 0.5f, 0.01f);'), 1),
        ("back to the root", insp('groupKey = "sun";\ngroupKey.clear();\ndragF("A", "a", 0.5f, 0.01f, 0.0f, 1.0f);'), 1),
        ("no table named", insp('dragKey("A", "a", 0.5f, 0.01f);', use=None), 1),
        ("dragF where no table is named", insp('dragF("A", "a", 0.5f, 0.01f, 0.0f, 1.0f);', use=None), 0),
        ("a table not found", insp('dragF("B", "b", 1.0f, 0.1f, 0.0f, 9.0f);', use="Nope::Keys"), 1),
        ("a slider writing a clamped key", insp('int v = 2;\nconst bool c = ImGui::SliderInt("N", &v, 1, 8); '
                                                '// range-ok: x\nif (c) { tgt()["n"] = v; }'), 1),
        ("the same, its own write said why", insp('int v = 2;\n// range-ok: own write: x\n'
                                                  'const bool c = ImGui::SliderInt("N", &v, 1, 8);\n'
                                                  'if (c) { executeChange(withField("n", v), h); }'), 0),
        ("a slider of a key with no clamp", insp('float v = 2;\nconst bool c = ImGui::DragFloat("B", &v); '
                                                 '// range-ok: one side\nif (c) { tgt()["b"] = v; }'), 0),
        ("a slider without a reason", insp('float v = 2;\nif (ImGui::DragFloat("B", &v)) { tgt()["b"] = v; }'), 1),
        ("sliderKey of a clamped float", insp('sliderKey("A", "a", 0.5f);'), 0),
        ("sliderKey of a key clamped below only", insp('sliderKey("B", "b", 1.0f);'), 1),
        ("sliderKey of an int member", insp('sliderKey("N", "n", 2.0f);'), 1),
        ("a table over a struct in a namespace", insp('sliderKey("S", "s", 0.5f);\ndragKeyInt("K", "k", 2);',
                                                      use="WJson::Keys"), 0),
        ("dragF of its clamped key", insp('dragF("S", "s", 0.5f, 0.01f, 0.0f, 1.0f);', use="WJson::Keys"), 1),
        # R25: a part runs under its caller's table and group
        ("a part called under its caller's table and group",
         insp('groupKey = "sub";\nDrawTPart();') + part('dragKey("M", "m", 1.0f, 0.1f);'), 0),
        ("a part's dragF of the group's clamped key",
         insp('groupKey = "sub";\nDrawTPart();') + part('dragF("M", "m", 1.0f, 0.1f, 0.0f, 5.0f);'), 1),
        ("a part called where no table is named",
         insp('DrawTPart();', use=None) + part('dragKey("A", "a", 0.5f, 0.01f);'), 1),
        ("a part called under two tables",
         insp('DrawTPart();') + insp('DrawTPart();', use="WJson::Keys", name="DrawW") +
         part('dragKey("A", "a", 0.5f, 0.01f);'), 1),
    ]
    failed = 0
    for label, text, want in cases:
        got = check({"case.cpp": text}, rows, out=lambda _m: None)
        ok = got == want
        failed += 0 if ok else 1
        print(f"  {'ok  ' if ok else 'FAIL'} {label}: {got} finding(s), {want} wanted")
    for label, text, want in inspector_cases:
        got = check_inspector({"case.cpp": text}, tables, out=lambda _m: None)
        ok = got == want
        failed += 0 if ok else 1
        print(f"  {'ok  ' if ok else 'FAIL'} inspector: {label}: {got} finding(s), {want} wanted")
    total = len(cases) + len(inspector_cases)
    print(f"check_ranges self-test: {'PASS' if not failed else 'FAIL'} ({total} cases, {failed} wrong)")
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
    inspector, tables = load_inspector()
    findings += check_inspector(inspector, tables, listing="--list" in sys.argv)
    code = [strip_code(t) for t in inspector.values()]
    count = lambda name: sum(len(re.findall(rf"(?<![\w.:>]){name}\(", t)) for t in code)  # noqa: E731
    clamped = sum(1 for t in tables.values() for s in [t] + [e["section"] for e in t.values() if e["section"]]
                  for e in s.values() if e["kind"] == "clamp")
    print(f"check_ranges: {len(files)} files, {widgets} ImGui sliders / drags, {draws} DrawSetting calls, {spans} "
          f"DrawSettingSpan calls, {len(rows[0])} ranged rows, {sum(len(v) for v in rows[2].values())} row fields; "
          f"inspector: {len(inspector)} files, {sum(len(WIDGET.findall(t)) for t in code)} ImGui sliders / drags, "
          f"{count('dragKey')} dragKey, {count('sliderKey')} sliderKey, {count('dragKeyInt')} dragKeyInt, "
          f"{count('dragF')} dragF, {len(tables)} "
          f"tables ({clamped} keys clamped on both sides); {findings} finding(s)")
    return findings


if __name__ == "__main__":
    sys.exit(main())
