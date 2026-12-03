#!/usr/bin/env python3
"""Architecture plan R0.1: the numbers of docs/architecture_review_plan.md in one command.

Sections 1 and 3 of the plan (the map, the include graph, header reach, big files and functions) and the counters
that section 11 measures its steps by (Systems::Get outside app/, the extern of App.h, the setting-name chains of
App.cpp, static_assert(sizeof), As*() downcasts, string action names, test* fields, ...). Each counter names the step
that drives it to zero or watches it. Read-only; prints to stdout.

    python tools/arch_metrics.py                       # everything (a few seconds)
    python tools/arch_metrics.py --mechanic <commit>.. # what a commit touched, by subfolder (section 9.4)
    python tools/arch_metrics.py --root <tree>         # another tree, e.g. `git archive <commit> | tar -x -C <tree>`
    python tools/arch_metrics.py --fields rendering/shadows/GpuScene.h GpuScene
                                                       # a class's fields by the .cpp files that read and write them
                                                       # (R19.0, R20.0: where a class is cut into types)
    python tools/arch_metrics.py --calls rendering/core/Renderer.h Renderer
                                                       # the .cpp that reach a header, the class's methods they
                                                       # call and the services behind them (R23.0)
    python tools/arch_metrics.py --check-reach [--update] [--limits <file>] [--root <tree>]
                                                       # R23.4: the ratchet -- a header of tools/arch_reach_limits.txt
                                                       # reached by more .cpp or dragging more headers than its row, or
                                                       # the average .cpp past its row, is a finding (exit code);
                                                       # --update only lowers
    python tools/arch_metrics.py --functions [<lines>] # R25: every function body longer than <lines> (300)
    python tools/arch_metrics.py --functions-selftest  # R25: the cases the function counter must get right

The include graph and the layer table are tools/check_layers.py's.
"""

import collections
import pathlib
import re
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import check_layers  # noqa: E402

REPO = check_layers.REPO


def mod1(rel):
    return rel.split("/")[0] if "/" in rel else "(root)"


def mod2(rel):
    parts = rel.split("/")
    if len(parts) > 2:
        return parts[0] + "/" + parts[1]
    return parts[0] if len(parts) > 1 else "(root)"


def strip_comments(lines):
    """Lines with // and /* */ comment text removed. A string or character literal on one line is kept whole, so a
    "/*" or "//" inside one starts no comment (R23: "app/settings/*SettingRows.cpp" in a string hid the rest of a
    file); a ' after a letter or digit is a digit separator (1'000), not a literal. Raw strings are not parsed."""
    out = []
    in_block = False
    for line in lines:
        text = []
        i = 0
        n = len(line)
        while i < n:
            if in_block:
                end = line.find("*/", i)
                if end < 0:
                    break
                in_block = False
                i = end + 2
                continue
            c = line[i]
            if c == "/" and line.startswith("//", i):
                break
            if c == "/" and line.startswith("/*", i):
                in_block = True
                i += 2
                continue
            if c == '"' or (c == "'" and not (i > 0 and (line[i - 1].isalnum() or line[i - 1] == "_"))):
                j = i + 1
                while j < n and line[j] != c:
                    j += 2 if line[j] == "\\" else 1
                text.append(line[i:j + 1])
                i = j + 1
                continue
            text.append(c)
            i += 1
        out.append("".join(text))
    return out


class Tree:
    def __init__(self, root=REPO):
        self.root = root
        self.files = check_layers.load_sources(root / "sources")
        self.code = {rel: strip_comments(lines) for rel, lines in self.files.items()}
        self.edges = check_layers.include_edges(self.files)
        self.out = collections.defaultdict(set)
        for source, target, _ in self.edges:
            self.out[source].add(target)

    def count(self, pattern, scope=None, comments=False, flags=0):
        """(total matches, {file: matches}) of a regex over code (comments stripped unless comments=True)."""
        rx = re.compile(pattern, flags)
        per = {}
        for rel in self.files:
            if scope and not scope(rel):
                continue
            lines = self.files[rel] if comments else self.code[rel]
            n = sum(len(rx.findall(line)) for line in lines)
            if n:
                per[rel] = n
        return sum(per.values()), per


def section(title):
    print()
    print(f"=== {title} ===")


def top(per, n=6):
    return ", ".join(f"{rel.split('/')[-1]}({k})" for rel, k in sorted(per.items(), key=lambda x: (-x[1], x[0]))[:n])


def print_map(tree):
    section("1. Map (plan section 1)")
    groups = collections.OrderedDict([
        ("rendering/", ["rendering"]), ("editor/", ["editor"]), ("app/", ["app"]), ("core/", ["core"]),
        ("ocean/", ["ocean"]), ("physics/", ["physics"]),
        ("materials, text, vfx, assets, input, ui", ["materials", "text", "vfx", "assets", "input", "ui"]),
        ("(root)", ["(root)"]),
    ])
    for name, mods in groups.items():
        rels = [rel for rel in tree.files if mod1(rel) in mods]
        lines = sum(sum(1 for l in tree.files[rel] if l.strip()) for rel in rels)
        print(f"  {name:42s} files={len(rels):4d}  non-blank lines={lines:7d}")
    cpp = [rel for rel in tree.files if rel.endswith(".cpp")]
    total = sum(sum(1 for l in lines if l.strip()) for lines in tree.files.values())
    print(f"  total: {len(tree.files)} files, {total} non-blank lines; {len(cpp)} .cpp, {len(tree.files) - len(cpp)} headers")
    shaders = [p for p in (tree.root / "shaders").rglob("*") if p.suffix in (".hlsl", ".hlsli", ".h") and p.is_file()]
    shader_lines = sum(len(p.read_text(encoding="utf-8", errors="replace").split("\n")) for p in shaders)
    print(f"  shaders/: {len(shaders)} files, {shader_lines} lines")
    shader_list = tree.root / "tools" / "dist" / "shader_list.txt"
    if shader_list.exists():
        entries = [l for l in shader_list.read_text(encoding="utf-8").split("\n") if l.startswith("shaders/")]
        print(f"  tools/dist/shader_list.txt: {len(entries)} permutations (R5.2)")
    vcxproj = tree.root / "test_cube.vcxproj"
    if vcxproj.exists():
        configs = re.findall(r'ProjectConfiguration Include="([^"]+)"',
                             vcxproj.read_text(encoding="utf-8", errors="replace"))
        print(f"  test_cube.vcxproj: {len(configs)} configurations ({', '.join(configs)})")
    passes = render_pass_count(tree)
    if passes is not None:
        print(f"  RenderPass entries (rendering/core/RenderPass.h): {passes}")


def render_pass_count(tree):
    code = tree.code.get("rendering/core/RenderPass.h")
    if not code:
        return None
    inside = False
    n = 0
    for line in code:
        if re.match(r"\s*enum class RenderPass\b", line):
            inside = True
            continue
        if inside:
            if line.strip().startswith("}"):
                break
            n += len(re.findall(r"\b(Main_\w+|[A-Z]\w*)\s*(?:=\s*[^,]+)?,", line))
    return n


def sccs(nodes, graph):
    index, low, on_stack, stack, result = {}, {}, set(), [], []
    counter = [0]
    sys.setrecursionlimit(10000)

    def visit(v):
        index[v] = low[v] = counter[0]
        counter[0] += 1
        stack.append(v)
        on_stack.add(v)
        for w in graph.get(v, ()):
            if w not in index:
                visit(w)
                low[v] = min(low[v], low[w])
            elif w in on_stack:
                low[v] = min(low[v], index[w])
        if low[v] == index[v]:
            comp = []
            while True:
                w = stack.pop()
                on_stack.discard(w)
                comp.append(w)
                if w == v:
                    break
            result.append(sorted(comp))

    for v in sorted(nodes):
        if v not in index:
            visit(v)
    return result


def print_layers(tree):
    section("2. Layers (plan F1, section 4; tools/check_layers.py)")
    graph = collections.defaultdict(set)
    module_edges = collections.Counter()
    for source, target, _ in tree.edges:
        a, b = mod2(source), mod2(target)
        if a != b:
            graph[a].add(b)
        if mod1(source) != mod1(target):
            module_edges[(mod1(source), mod1(target))] += 1
    nodes = set(mod2(rel) for rel in tree.files)
    comps = sorted((c for c in sccs(nodes, graph) if len(c) > 1), key=len, reverse=True)
    print(f"  subfolders: {len(nodes)}; strongly connected components larger than one: "
          + ", ".join(str(len(c)) for c in comps))
    if comps:
        print(f"  the largest ({len(comps[0])}): " + ", ".join(comps[0]))
    print("  module -> module include edges (file to file) of the F1 table:")
    for a, b in (("rendering", "app"), ("materials", "rendering"), ("rendering", "materials"), ("core", None),
                 ("rendering", "ocean"), ("rendering", "physics"), ("rendering", "vfx"), ("physics", "ocean"),
                 ("ocean", "app"), ("vfx", "app"), ("text", "app"), ("app", "editor")):
        if b is None:
            n = sum(k for (s, t), k in module_edges.items() if s == a and t != a)
            print(f"    {a} -> anything above: {n}")
        else:
            print(f"    {a} -> {b}: {module_edges.get((a, b), 0)}")
    check_layers.summary(tree.files, check_layers.read_allowance() if tree.root == REPO else [])


def print_headers(tree):
    section("3. Header reach (plan F5)")
    cpps = [rel for rel in tree.files if rel.endswith(".cpp")]
    closure_size = {}
    rebuild = collections.Counter()
    total_headers = 0
    total_lines = 0
    for cpp in cpps:
        seen = set()
        todo = [cpp]
        while todo:
            x = todo.pop()
            for t in tree.out.get(x, ()):
                if t not in seen:
                    seen.add(t)
                    todo.append(t)
        closure_size[cpp] = len(seen)
        total_headers += len(seen)
        total_lines += sum(len(tree.files[h]) for h in seen)
        for h in seen:
            rebuild[h] += 1
    print(f"  a .cpp includes on average {total_headers / len(cpps):.0f} project headers, "
          f"{total_lines / len(cpps):.0f} lines")
    print(f"  headers by the .cpp a change rebuilds (of {len(cpps)}):")
    for h, n in rebuild.most_common(14):
        print(f"    {n:4d} ({100 * n // len(cpps):2d} %)  {len(tree.files[h]):5d} lines  {h}")
    for h in ("rendering/core/Renderer.h", "app/camera/Camera.h", "rendering/view/Camera.h", "app/App.h",
              "core/task/TaskSystem.h", "app/scene/SceneFrameData.h", "rendering/scene/SceneFrameData.h"):
        if h in tree.files:
            seen = set()
            todo = [h]
            while todo:
                x = todo.pop()
                for t in tree.out.get(x, ()):
                    if t not in seen:
                        seen.add(t)
                        todo.append(t)
            print(f"    {h}: rebuilds {rebuild[h]} .cpp, drags {len(seen)} project headers")


_LITERAL = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])\'')
_TEMPLATE = re.compile(r"^template\s*<[^{]*?>\s*")
_TYPE = re.compile(r"^(?:typedef\s+)?(?:class|struct|union|enum)\b")


def block_kind(header):
    """What a brace opened at namespace or class scope starts, from the code since the last ; { or } before it:
    "scope" (a namespace, extern "C", a class / struct / union / enum -- what is inside is looked at), "data" (an
    initializer: `kTable[] = {`, `Foo kFoo{`) or "func" (a parameter list, or nothing -- a constructor body after a
    brace member initializer)."""
    text = _TEMPLATE.sub("", header.strip())
    if re.match(r"(?:inline\s+)?namespace\b", text) or text.startswith("extern"):
        return "scope"
    if _TYPE.match(text) and "=" not in text:
        return "scope"
    if text.endswith("="):
        return "data"
    if "(" in text or not text:
        return "func"
    return "data"


def function_bodies(lines):
    """[(length, first line index, header)] of the function bodies in a .cpp's comment-free lines: a brace block opened
    at namespace or class scope whose declaration has a parameter list; the lambdas and blocks inside one are its own.
    Architecture plan R25: the old rule -- a brace at column 0 -- took a namespace with a comment above it for a
    function (editorcontroller's 1333 lines) and saw no function inside a namespace at all."""
    bodies = []
    stack = []  # (kind, first line, header); kinds: scope, func, data, inner
    header = []
    continued = False  # a preprocessor line ending in a backslash
    parens = 0  # a { } ; inside ( ) -- a default argument `= {}`, a lambda handed to a call -- opens no block
    for i, raw in enumerate(lines):
        stripped = raw.strip().lstrip("\ufeff")  # a file's BOM before its first #include
        if continued or stripped.startswith("#"):
            continued = stripped.endswith("\\")
            continue
        line = _LITERAL.sub('""', raw)
        pos = 0
        for m in re.finditer(r"[(){};]", line):
            if m.group() in "()":
                parens = max(0, parens + (1 if m.group() == "(" else -1))
                continue
            if parens:
                continue
            header.append(line[pos:m.start()])
            pos = m.end()
            c = m.group()
            if c == "{":
                text = " ".join("".join(header).split())
                if any(kind != "scope" for kind, _, _ in stack):
                    stack.append(("inner", i, text))
                else:
                    stack.append((block_kind(text), i, text))
            elif c == "}" and stack:
                kind, start, text = stack.pop()
                if kind == "func":
                    bodies.append((i - start, start, text))
            header = []
        header.append(line[pos:] + " ")
    return bodies


def function_blocks(tree):
    """[(length, file, line, header)] of the function bodies of every .cpp (function_bodies), longest first."""
    blocks = []
    for rel, code in tree.code.items():
        if rel.endswith(".cpp"):
            blocks += [(n, rel, start + 1, text[:100]) for n, start, text in function_bodies(code)]
    return sorted(blocks, reverse=True)


def functions_selftest():
    """Cases the counter must get right, each with the length it must report (None = no function there)."""
    cases = [
        ("a namespace under a comment is no function; the function inside is",
         ["// a comment", "namespace ns", "{", "    void F(int a)", "    {", "        G();", "        H();", "    }", "}"],
         [(3, "void F(int a)")]),
        ("a class in a .cpp is a scope; its inline method is a function",
         ["class C final : public B", "{", "public:", "    int Get() const", "    {", "        return 1;", "    }", "};"],
         [(2, "public: int Get() const")]),
        ("a data table at namespace scope is no function",
         ["static const int kTable[] =", "{", "    1, 2,", "    3,", "};"], []),
        ("a brace initializer without '=' is data", ["Foo kFoo{", "    1,", "};"], []),
        ("a lambda and an if inside a function are the function's",
         ["void F()", "{", "    auto g = [](int x) {", "        return x;", "    };", "    if (a)", "    {", "    }", "}"],
         [(7, "void F()")]),
        ("a brace in a string or a comment does not count",
         ['void F()', '{', '    Log("{ not a block"); // }', "    char c = '{';", "}"], [(3, "void F()")]),
        ("a constructor with a brace member initializer: the body after it",
         ["Foo::Foo()", "    : a_{1}", "{", "    Init();", "}"], [(0, "Foo::Foo() : a_"), (2, "")]),
        ("a multi-line macro's braces are skipped",
         ["#define M(x) \\", "    { x; \\", "    }", "void F()", "{", "}"], [(1, "void F()")]),
        ("a BOM before the first #include: the namespace after it is still a scope",
         ['\ufeff#include "a.h"', "namespace {", "void F()", "{", "}", "}"], [(1, "void F()")]),
        ("a default argument '= {}' is the declaration's, not a block",
         ["void F(int a, Lod lod = {})", "{", "    G();", "}"], [(2, "void F(int a, Lod lod = {})")]),
        ("a lambda handed to a call inside a function is the function's",
         ["void F()", "{", "    Sort(v, [](int a) {", "        return a;", "    });", "}"], [(4, "void F()")]),
    ]
    failed = 0
    for name, lines, want in cases:
        got = [(n, text) for n, _, text in function_bodies(strip_comments(lines))]
        ok = got == want
        failed += not ok
        print(f"  {'ok  ' if ok else 'FAIL'} {name}" + ("" if ok else f": got {got}, want {want}"))
    print(f"functions selftest: {'PASS' if not failed else 'FAIL'} ({failed} failing)")
    return failed


def print_sizes(tree):
    section("4. Big files and functions (plan F2, F12)")
    for rel, lines in sorted(tree.files.items(), key=lambda x: -len(x[1]))[:15]:
        print(f"  {len(lines):6d}  {rel}")
    blocks = function_blocks(tree)
    print(f"  functions longer than 300 lines: {sum(1 for b in blocks if b[0] > 300)}; "
          f"longer than 750: {sum(1 for b in blocks if b[0] > 750)}")
    for n, rel, line, header in blocks[:15]:
        print(f"    {n:5d}  {rel}:{line}  {header}")
    print("  class surface (regex, an order of magnitude; plan F2):")
    for rel, cls in (("rendering/core/Renderer.h", "Renderer"), ("rendering/shadows/GpuScene.h", "GpuScene"),
                     ("rendering/shadows/VirtualShadowMap.h", "VirtualShadowMap"), ("app/scene/Scene.h", "Scene"),
                     ("rendering/renderables/RenderableObject.h", "RenderableObject"),
                     ("app/scene/SceneRenderer.h", "SceneRenderer"), ("editor/EditorController.h", "EditorController")):
        surface = class_surface(tree.files.get(rel, []), cls)
        if surface:
            print(f"    {cls:20s} {surface[0]:5d} lines  ~{surface[1]:3d} methods  ~{surface[2]:3d} fields  ({rel})")


def class_surface(lines, cls):
    """(body lines, ~methods, ~fields) of a class declared at column 0."""
    start = next((i for i, l in enumerate(lines) if re.match(r"^class\s+" + cls + r"\b", l) and ";" not in l), None)
    if start is None:
        return None
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("};")), len(lines))
    body = lines[start:end]
    method = re.compile(r"^\s{4}(virtual\s+|static\s+|inline\s+|const\s+|\[\[nodiscard\]\]\s+)*[\w:<>,\*&\s]+\s+\w+\s*\(")
    field = re.compile(r"^\s{4}[\w:<>,\*&\s]+\s+\w+_(\s*=\s*[^;]+|\{[^;]*\}|\[[^\]]*\](\s*=\s*\{[^;]*\}|\{[^;]*\})?)?;")
    methods = sum(1 for l in body if method.match(l)
                  and not l.strip().startswith(("//", "return", "if", "for", "while")))
    fields = sum(1 for l in body if field.match(l))
    return len(body), methods, fields


LITERAL_RE = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])+\'')


def function_range(code, name):
    """(first, last) line index of the body of the first definition of `name` (comment-stripped lines; braces
    counted outside string and character literals)."""
    header = re.compile(r"^\s*[\w:<>,\*&\s]*\b" + re.escape(name) + r"\s*\(")
    for i, line in enumerate(code):
        if not header.match(line):
            continue
        depth = 0
        opened = None
        for k in range(i, len(code)):
            text = LITERAL_RE.sub('""', code[k])
            if opened is None and ";" in text and "{" not in text:
                break  # a declaration
            for ch in text:
                if ch == "{":
                    depth += 1
                    if opened is None:
                        opened = k
                elif ch == "}":
                    depth -= 1
                    if opened is not None and depth == 0:
                        return opened, k
    return None


FUNCTION_HEAD_RE = re.compile(r"\)\s*((const|noexcept|override|final)\s*)*(->\s*[\w:<>,\*&\s]+)?$")
WRITE_AFTER_RE = re.compile(r"^\s*(\[[^\]]*\]\s*)*((\.|->)\w+\s*(\[[^\]]*\]\s*)*)*"
                            r"(=(?!=)|\+=|-=|\*=|/=|\|=|&=|\^=|<<=|>>=|\+\+|--|"
                            r"(\.|->)(push_back|emplace_back|emplace|clear|resize|reserve|assign|insert|erase|reset|Reset|"
                            r"fill|swap|pop_back|Attach|ReleaseAndGetAddressOf|GetAddressOf|Release)\s*\()")
WRITE_BEFORE_RE = re.compile(r"(\+\+|--|(?<![&\w)\]])&|std::swap\(|std::exchange\()\s*$")


def strip_nested(text, open_ch, close_ch):
    """`text` with every balanced open_ch..close_ch group removed, innermost first."""
    rx = re.compile(re.escape(open_ch) + r"[^" + re.escape(open_ch + close_ch) + r"]*" + re.escape(close_ch))
    while True:
        stripped = rx.sub(" ", text)
        if stripped == text:
            return text
        text = stripped


def class_fields(code, cls):
    """[(name, line index, access)] of the data members a class declares at column 0 directly (not its nested structs'
    and not static or constexpr ones)."""
    start = next((i for i, l in enumerate(code) if re.match(r"^class\s+" + cls + r"\b", l) and ";" not in l), None)
    if start is None:
        return []
    end = next((i for i in range(start + 1, len(code)) if code[i].startswith("};")), len(code) - 1)
    fields = []
    depth = 0
    stmt = ""
    stmt_line = start
    access = "private"
    for i in range(start, end + 1):
        for ch in LITERAL_RE.sub('""', code[i]):
            if ch == "{":
                depth += 1
                if depth >= 2:
                    stmt += ch
                continue
            if ch == "}":
                depth -= 1
                if depth >= 1:
                    stmt += ch
                if depth == 1 and FUNCTION_HEAD_RE.search(stmt[:stmt.find("{")].strip()):
                    stmt = ""  # an inline method's body ended
                continue
            if depth == 1 and ch == ";":
                fields += [(name, stmt_line, access) for name in declared_names(stmt)]
                stmt = ""
            elif depth == 1 and ch == ":" and stmt.strip() in ("public", "private", "protected"):
                access = stmt.strip()
                stmt = ""
            elif depth >= 1:
                if not stmt.strip():
                    stmt_line = i
                stmt += ch
        stmt += " "
    return fields


def declared_names(stmt):
    """The member names a class-scope declaration statement declares ([] for a method, a type, a static, a using)."""
    s = stmt.strip()
    if not s or re.match(r"(using|typedef|friend|static|template|struct|class|enum|union|constexpr|inline\s+static)\b", s):
        return []
    s = strip_nested(strip_nested(strip_nested(s, "<", ">"), "{", "}"), "[", "]")
    if "(" in s.split("=")[0]:
        return []  # a method
    s = strip_nested(s, "(", ")")  # an initialiser's call: `x_ = float3(0, 0, 0)` is one name
    names = []
    for part in s.split(","):
        part = re.sub(r":\s*\d+\s*$", "", part.split("=")[0]).strip()  # a bit-field's width, an initialiser
        m = re.search(r"(\w+)\s*$", part)
        if m and not m.group(1)[0].isdigit() and not re.fullmatch(r"(const|volatile|mutable|unsigned|signed|int|float|bool|char|long|short|double)", m.group(1)):
            names.append(m.group(1))
    return names


def method_at(code, cls):
    """[method name or None] per line: the `cls::method` whose definition a line lies in (approximate: a definition at
    column 0 runs until the next one)."""
    head = re.compile(r"^[^\s#/].*\b" + cls + r"::(~?\w+)\s*\(")
    other = re.compile(r"^[^\s#/}{]")
    owner = []
    current = None
    for line in code:
        m = head.match(line)
        if m:
            current = m.group(1)
        elif other.match(line) and not line.startswith(("namespace", "static_assert")):
            current = None if "(" in line and ";" not in line else current
        owner.append(current)
    return owner


def field_uses(tree, header_rel, cls):
    """(files, {file: short name}, [(field, declaration line, access, {file: (reads, writes, {method})})]) of a class
    declared in `header_rel`: the header and every .cpp defining one of its methods. A write is an assignment, ++/--,
    a mutating container call or the address taken (a regex: an order of magnitude)."""
    code = tree.code[header_rel]
    fields = class_fields(code, cls)
    defines = re.compile(r"^[^\s#/].*\b" + cls + r"::~?\w+\s*\(")  # a definition at column 0, not a call
    files = [header_rel] + sorted(rel for rel in tree.code if rel.endswith(".cpp")
                                  and any(defines.search(l) for l in tree.code[rel]))
    short = {rel: rel.split("/")[-1].replace(cls, "").replace(".cpp", "").strip("_") or "(main)" for rel in files}
    short[header_rel] = "(header)"
    owners = {rel: method_at(tree.code[rel], cls) for rel in files}
    rows = []
    for name, line, access in fields:
        rx = re.compile(r"(?<![\w.>:])" + re.escape(name) + r"\b")
        use = {}
        for rel in files:
            r = w = 0
            methods = set()
            for k, text in enumerate(tree.code[rel]):
                if rel == header_rel and k == line:
                    continue  # its declaration
                text = LITERAL_RE.sub('""', text)
                for m in rx.finditer(text):
                    if WRITE_AFTER_RE.match(text[m.end():]) or WRITE_BEFORE_RE.search(text[:m.start()]):
                        w += 1
                    else:
                        r += 1
                    methods.add(owners[rel][k] or "?")
            if r or w:
                use[rel] = (r, w, methods)
        rows.append((name, line, access, use))
    return files, short, rows


def print_fields(tree, header_rel, cls):
    """Architecture plan R19.0 / R20.0 (12.0, p. 6): every field of `cls`, the files that read and write it, and the
    methods there -- the boundary of the types a class is cut into."""
    if header_rel not in tree.code:
        print(f"arch_metrics: no {header_rel} under sources/")
        return 1
    files, short, rows = field_uses(tree, header_rel, cls)
    section(f"Fields of {cls} ({len(rows)}) by the files that read (r) and write (w) them")
    print("  files: " + ", ".join(f"{short[rel]} = {rel}" for rel in files))
    groups = collections.defaultdict(list)
    for row in rows:
        cpp = [rel for rel in row[3] if rel != header_rel]
        groups[len(cpp)].append(row)
    for n in sorted(groups):
        title = {0: "in no .cpp (the header's inline methods, or unused)", 1: "in one .cpp"}.get(n, f"in {n} .cpp files")
        print(f"\n  -- {title}: {len(groups[n])}")
        for name, line, access, use in sorted(groups[n], key=lambda r: ([short[x] for x in r[3]], r[0])):
            where = "  ".join(f"{short[rel]} r{r}w{w}" for rel, (r, w, _) in use.items())
            methods = sorted({m for rel, (_, _, ms) in use.items() if rel != header_rel for m in ms})
            note = "" if name.endswith("_") else "  (no trailing _: counts may hold other names)"
            print(f"    {name:34s} {access[:4]} :{line + 1:<5d} {where}{note}")
            if n >= 2:
                print(f"      methods: {', '.join(methods)}")
    return 0


def class_methods(code, cls):
    """{name: (access, [inline body text])} of the methods a class declares at column 0 directly (not its nested
    structs'), with the bodies written in the class."""
    start = next((i for i, l in enumerate(code) if re.match(r"^class\s+" + cls + r"\b", l) and ";" not in l), None)
    if start is None:
        return {}
    end = next((i for i in range(start + 1, len(code)) if code[i].startswith("};")), len(code) - 1)
    methods = {}
    depth = 0
    stmt = ""
    body = None  # [name, text] while an inline body is read
    access = "private"

    def name_of(head):
        m = re.search(r"(~?\w+)\s*\(", strip_nested(head, "<", ">"))
        return m.group(1) if m else None

    for i in range(start, end + 1):
        for ch in LITERAL_RE.sub('""', code[i]):
            if ch == "{":
                depth += 1
                if depth == 2 and FUNCTION_HEAD_RE.search(stmt.strip()):
                    name = name_of(stmt)
                    body = [name, ""] if name else None
                    if name:
                        methods.setdefault(name, (access, []))
                if depth >= 2:
                    if body is not None:
                        body[1] += ch
                    else:
                        stmt += ch
                continue
            if ch == "}":
                depth -= 1
                if depth >= 1:
                    if body is not None:
                        body[1] += ch
                    else:
                        stmt += ch
                if depth == 1 and body is not None:
                    methods[body[0]][1].append(body[1])
                    body = None
                    stmt = ""
                continue
            if body is not None:
                body[1] += ch
            elif depth == 1 and ch == ";":
                s = stmt.strip()
                if "(" in s.split("=")[0] and not re.match(r"(using|typedef|friend|struct|class|enum|union)\b", s):
                    name = name_of(s)
                    if name and name != cls:
                        methods.setdefault(name, (access, []))
                stmt = ""
            elif depth == 1 and ch == ":" and stmt.strip() in ("public", "private", "protected"):
                access = stmt.strip()
                stmt = ""
            elif depth >= 1:
                stmt += ch
        if body is not None:
            body[1] += "\n"
        else:
            stmt += " "
    methods.pop(cls, None)
    methods.pop("~" + cls, None)
    return methods


def out_of_line_bodies(tree, cls):
    """{method: [body text]} of the definitions `cls::method(` at column 0 in every .cpp."""
    head = re.compile(r"^[^\s#/].*\b" + cls + r"::(~?\w+)\s*\(")
    bodies = collections.defaultdict(list)
    for rel, code in tree.code.items():
        if not rel.endswith(".cpp"):
            continue
        for i, line in enumerate(code):
            m = head.match(line)
            if not m:
                continue
            depth = 0
            opened = None
            for k in range(i, len(code)):
                text = LITERAL_RE.sub('""', code[k])
                if opened is None and ";" in text and "{" not in text:
                    break  # a declaration or a call at column 0
                for ch in text:
                    if ch == "{":
                        depth += 1
                        opened = k if opened is None else opened
                    elif ch == "}":
                        depth -= 1
                if opened is not None and depth == 0:
                    bodies[m.group(1)].append("\n".join(code[opened:k + 1]))
                    break
    return bodies


OWN_STATE_RE = re.compile(r"^(std::|Microsoft::|ComPtr\b|ID3D12|D3D12_|DXGI_|UINT\b|HWND\b|bool\b|int\b|float\b|uint\w*\b|"
                          r"unsigned\b|Math::|robin_hood::|sl::|static\b|constexpr\b)")


def field_service(code, line, name):
    """The service a field stands for: its type (a std::unique_ptr's pointee), or "(state)" for a plain value."""
    text = code[line]
    m = re.search(r"^\s*(.*?)\s*\b" + re.escape(name) + r"\b", text)
    t = m.group(1).strip() if m else ""
    u = re.match(r"(?:std::unique_ptr|std::shared_ptr)<\s*([\w:]+)\s*>", t)
    if u:
        return u.group(1)
    if not t or OWN_STATE_RE.match(t) or not re.match(r"^[\w:]+$", t):
        return "(state)"
    return t


def print_calls(tree, header_rel, cls):
    """Architecture plan R23.0: every .cpp that reaches `header_rel`, the public methods of `cls` it calls and the
    services (the fields, by type) behind them -- which .cpp can take one service's header, or a `class X;`."""
    if header_rel not in tree.code:
        print(f"arch_metrics: no {header_rel} under sources/")
        return 1
    code = tree.code[header_rel]
    methods = class_methods(code, cls)
    fields = class_fields(code, cls)
    nested = set(re.findall(r"^[ \t]+(?:struct|class|enum class|enum)\s+(\w+)", "\n".join(code), re.M))
    service = {name: field_service(code, line, name) for name, line, _ in fields}
    service = {name: "(state)" if svc in nested else svc for name, svc in service.items()}
    bodies = out_of_line_bodies(tree, cls)
    field_rx = {name: re.compile(r"(?<![\w.>:])" + re.escape(name) + r"\b") for name in service}
    call_rx = {name: re.compile(r"(?<![\w.>:])" + re.escape(name) + r"\s*\(") for name in methods}

    def touched(texts):
        fs = {f for f, rx in field_rx.items() for t in texts if rx.search(t)}
        calls = {m for m, rx in call_rx.items() for t in texts if rx.search(t)}
        return fs, calls

    own = {}
    for name, (_, inline) in methods.items():
        own[name] = touched(inline + bodies.get(name, []))
    services_of = {}
    for name in methods:
        fs, calls = own[name]
        svc = {service[f] for f in fs}
        if not svc:  # a forwarder: the services of the methods it calls
            svc = {s for c in calls if c != name for s in {service[f] for f in own[c][0]}}
        services_of[name] = svc or {"(none)"}
    public = sorted(n for n, (a, _) in methods.items() if a == "public")
    section(f"R23.0: the calls of {cls} ({header_rel}) by the .cpp that reach it")
    by_service = collections.defaultdict(list)
    for name in public:
        by_service[", ".join(sorted(services_of[name]))].append(name)
    print(f"  {len(public)} public methods by the services (fields, by type) they reach:")
    for svc, names in sorted(by_service.items(), key=lambda x: (-len(x[1]), x[0])):
        print(f"    {svc}: {', '.join(names)}")
    receiver = r"(?:\brenderer_?|\br|\.renderer|\->renderer|GetRenderer\(\)|\b[sg]_\w*Renderer|\b\w*[rR]enderer\(\))"
    call_site = re.compile(receiver + r"\s*(?:\.|->)\s*(\w+)\s*\(|\b" + cls + r"::(\w+)\s*\(")

    def closure(start):
        seen = set()
        todo = [start]
        while todo:
            x = todo.pop()
            for t in tree.out.get(x, ()):
                if t not in seen:
                    seen.add(t)
                    todo.append(t)
        return seen

    rows = []
    for rel in sorted(tree.files):
        if not rel.endswith(".cpp") or header_rel not in closure(rel):
            continue
        direct = header_rel in tree.out.get(rel, ())
        defines = any(re.match(r"^[^\s#/].*\b" + cls + r"::~?\w+\s*\(", l) for l in tree.code[rel])
        calls = collections.Counter()
        for line in tree.code[rel]:
            for m in call_site.finditer(LITERAL_RE.sub('""', line)):
                name = m.group(1) or m.group(2)
                if name in methods and methods[name][0] == "public":
                    calls[name] += 1
        svc = sorted({s for n in calls for s in services_of[n]})
        rows.append((rel, direct, defines, calls, svc))
    print(f"\n  {len(rows)} .cpp reach it (D = includes it, H = through a header only; * defines {cls} methods):")
    for rel, direct, defines, calls, svc in sorted(rows, key=lambda r: (len(r[4]), r[0])):
        mark = ("D" if direct else "H") + ("*" if defines else " ")
        listed = ", ".join(f"{n}" + (f" x{k}" if k > 1 else "") for n, k in sorted(calls.items()))
        print(f"    {mark} {rel}: [{'; '.join(svc) or 'no call'}] {listed}")
    print("\n  summary:")
    plain = [r for r in rows if not r[2]]
    for label, pick in (("include it, call nothing (a `class X;` may do)", lambda r: r[1] and not r[3]),
                        ("reach it through a header only, call nothing", lambda r: not r[1] and not r[3]),
                        ("reach it through a header only, call it", lambda r: not r[1] and r[3])):
        print(f"    {label}: {sum(1 for r in plain if pick(r))}")
    one = collections.Counter(r[4][0] for r in plain if r[3] and len(r[4]) == 1)
    print(f"    call one service only: {sum(one.values())} ({', '.join(f'{s} {n}' for s, n in one.most_common())})")
    print(f"    call two or more: {sum(1 for r in plain if len(r[4]) >= 2)}")
    return 0


REACH_LIMITS = REPO / "tools" / "arch_reach_limits.txt"


def closure_of(tree, start):
    seen = set()
    todo = [start]
    while todo:
        x = todo.pop()
        for t in tree.out.get(x, ()):
            if t not in seen:
                seen.add(t)
                todo.append(t)
    return seen


def check_reach(tree, limits_path, update):
    """R23.4: the header reach ratchet. Each row of the limits file is a header with the most .cpp that may reach it and
    the most project headers it may drag, or `average` with the most project headers the average .cpp may include. A
    number past its limit is a finding (exit code = findings); --update lowers a header's limit to a number that fell
    and drops a row whose header is gone -- it never raises one: a raise is an edit by hand, its reason in the commit.
    The average is a ceiling (the plan's goal) that --update leaves: every new .cpp moves it."""
    cpps = [rel for rel in tree.files if rel.endswith(".cpp")]
    rebuild = collections.Counter()
    total = 0
    for cpp in cpps:
        seen = closure_of(tree, cpp)
        total += len(seen)
        rebuild.update(seen)
    average = total / len(cpps)
    lines = limits_path.read_text("utf-8").splitlines()
    out = []
    findings = 0
    lowered = 0
    for line in lines:
        fields = line.split()
        if not fields or line.lstrip().startswith("#"):
            out.append(line)
            continue
        if fields[0] == "average":
            limit = float(fields[1])
            now = average
            if now > limit:
                findings += 1
                print(f"  FAIL average .cpp closure {now:.1f} project headers > {limit:g}")
            out.append(line)  # a ceiling (the plan's goal), not lowered: every new .cpp moves the average
            print(f"  average .cpp closure {now:.1f} (limit {limit:g})")
            continue
        header, reach_limit, drags_limit = fields[0], int(fields[1]), int(fields[2])
        if header not in tree.files:
            if update:
                lowered += 1
                print(f"  {header}: gone, its row dropped")
                continue
            findings += 1
            print(f"  FAIL {header}: no such header (--update drops the row)")
            out.append(line)
            continue
        reach, drags = rebuild[header], len(closure_of(tree, header))
        for what, now, limit in (("is reached by", reach, reach_limit), ("drags", drags, drags_limit)):
            if now > limit:
                findings += 1
                print(f"  FAIL {header} {what} {now} > {limit}")
        if update:
            if reach < reach_limit or drags < drags_limit:
                lowered += 1
            reach_limit, drags_limit = min(reach_limit, reach), min(drags_limit, drags)
        print(f"  {header}: reached by {reach} .cpp (limit {reach_limit}), drags {drags} project headers "
              f"(limit {drags_limit})")
        out.append(f"{header} {reach_limit} {drags_limit}")
    if update:
        limits_path.write_text("\n".join(out) + "\n", "utf-8", newline="\n")
        print(f"  --update: {lowered} limit(s) lowered or dropped")
    print(f"check-reach: {findings} finding(s) ({limits_path.name})")
    return findings


def print_counters(tree):
    section("5. Counters of section 11 (the step that moves each)")
    rows = []

    def add(step, label, total, per, note=""):
        rows.append((step, label, total, per, note))

    not_app = lambda rel: not rel.startswith(("app/", "editor/"))
    t, per = tree.count(r"Systems::Get\w*\(", not_app)
    add("R1.3", "Systems::Get* outside app/ and editor/ (code)", t, per)
    t, per = tree.count(r"Systems::Get\w*\(", not_app, comments=True)
    add("R1.3", "  ... with commented-out lines", t, per)
    t, per = tree.count(r'^\s*#\s*include\s*"app/', lambda rel: rel.startswith("rendering/"), comments=True)
    add("R1.4-5", "#include \"app/...\" in rendering/", t, per)
    t, per = tree.count(r"^\s*extern\b", lambda rel: rel == "app/App.h")
    add("R3.1", "extern in app/App.h", t, per)
    t, per = tree.count(r'"(--[a-z0-9][a-z0-9-]*)', lambda rel: rel == "app/main.cpp", comments=True)
    switches_main = set()
    switches_all = set()
    rx = re.compile(r'L?"(--[a-z0-9][a-z0-9-]*)')
    for rel, lines in tree.files.items():
        for line in lines:
            for s in rx.findall(line):
                switches_all.add(s)
                if rel == "app/main.cpp":
                    switches_main.add(s)
    add("R3.2", "distinct --switches in main.cpp / in sources", len(switches_main), {}, f"{len(switches_all)} overall")
    main_lines = tree.code.get("app/main.cpp", [])
    winmain = function_range(main_lines, "WinMain")
    if winmain:
        add("R3.2", "WinMain length (lines)", winmain[1] - winmain[0], {})
    app_lines = tree.code.get("app/App.cpp", [])
    for fn, rx_name in (("ApplySweepValue", r'setting\s*==\s*"'), ("ReadSweepValue", r'name\s*==\s*"')):
        rng = function_range(app_lines, fn)
        if rng:
            body = tree.code["app/App.cpp"][rng[0]:rng[1]]
            n = sum(len(re.findall(rx_name, line)) for line in body)
            add("R2.0", f"{fn} name comparisons (App.cpp:{rng[0] + 1}-{rng[1] + 1})", n, {})
    names = set()
    for line in tree.code.get("app/App.cpp", []):
        names.update(re.findall(r'"([a-zA-Z]+\.[A-Za-z0-9_.]+)"', line))
    add("R2.0", "distinct \"ns.key\" literals in App.cpp", len(names), {})
    t, per = tree.count(r"::knob::Register\(", lambda rel: rel != "core/threading/Knob.h")
    add("R2.1", "knob registrations (KNOB twins)", t, per)
    t, per = tree.count(r"static_assert\s*\(\s*sizeof", comments=True)
    add("R5.3", "static_assert(sizeof ...)", t, per)
    t, per = tree.count(r"\bstruct\s+\w*(?:CB|Constants|CBData|Params)\b")
    add("R5.3", "C++ structs *CB / *Constants / *Params", t, per)
    t, per = tree.count(r"\bRaceRef\(\)")
    add("R6.2", "RaceRef() calls", t, per)
    as_names = r"As(?:RenderableObject|GBufferRenderable|TransparentStaticMesh|OceanRenderable|ParticleEmitter|" \
               r"InstancedDrawBatch|Instanceable)\(\)"
    t, per = tree.count(r"(?:->|\.)\s*" + as_names)
    t2, per2 = tree.count(r"\b" + as_names)
    add("R7.3", "As*() downcast calls (through -> or .)", t, per, f"{t2} occurrences with declarations")
    t, per = tree.count(r"\bWaitForPreviousFrame\s*\(")
    add("R16.10", "WaitForPreviousFrame( (code, with the definition)", t, per)
    t, per = tree.count(r"(?:\.|->)value\(")
    add("R9.6", "json value( calls", t, per)
    t, per = tree.count(r"\bjsonfield::Get\b")
    add("R9.6", "jsonfield::Get", t, per)
    t, per = tree.count(r"\bdrawPanel\s*\(", lambda rel: rel == "editor/EditorController.cpp")
    add("R10.1", "drawPanel( in EditorController.cpp", t, per)
    t, per = tree.count(r"^\s*#\s*(?:if|ifdef|ifndef|elif).*\bWITH_EDITOR\b", comments=True)
    by_mod = collections.Counter()
    for rel, k in per.items():
        by_mod[mod1(rel)] += k
    add("R11", "#if WITH_EDITOR", t, per, ", ".join(f"{m}={k}" for m, k in by_mod.most_common()))
    t, per = tree.count(r'(?:WasActionPressed|IsActionDown|GetActionAxis)\("')
    add("R12.1", "action names as string literals", t, per)
    t, per = tree.count(r"\btest[A-Z]\w*", comments=True)
    add("R12.3", "test* mentions", t, per)
    for step, label, total, per, note in rows:
        extra = f"  in {len(per)} files: {top(per)}" if per else ""
        note = f"  [{note}]" if note else ""
        print(f"  {step:7s} {label:58s} {total:5d}{note}{extra}")


def mechanic(commits):
    def subfolder(path):
        parts = path.split("/")
        if parts[0] != "sources":
            return parts[0] + "/"
        return mod2("/".join(parts[1:]))

    for commit in commits:
        subject = subprocess.run(["git", "-C", str(REPO), "log", "-1", "--format=%h %ad %s", "--date=short", commit],
                                 capture_output=True, text=True, encoding="utf-8", errors="replace").stdout.strip()
        numstat = subprocess.run(["git", "-C", str(REPO), "show", "--numstat", "--format=", commit],
                                 capture_output=True, text=True, encoding="utf-8", errors="replace").stdout
        by = collections.defaultdict(lambda: [0, 0, 0])
        for line in numstat.splitlines():
            parts = line.split("\t")
            if len(parts) != 3 or parts[0] == "-":
                continue
            added, deleted, path = int(parts[0]), int(parts[1]), parts[2]
            if not path.startswith(("sources/", "shaders/")):
                continue
            row = by[subfolder(path)]
            row[0] += 1
            row[1] += added
            row[2] += deleted
        print(subject[:150])
        print(f"  sources+shaders: {sum(v[0] for v in by.values())} files in {len(by)} subfolders, "
              f"+{sum(v[1] for v in by.values())} -{sum(v[2] for v in by.values())}")
        for name, (n, a, d) in sorted(by.items(), key=lambda x: -(x[1][1] + x[1][2])):
            print(f"    {name:28s} files={n:3d}  +{a:5d} -{d:4d}")


def main(argv):
    if argv and argv[0] == "--mechanic":
        mechanic(argv[1:])
        return 0
    if argv and argv[0] == "--fields":
        if len(argv) != 3:
            print("usage: arch_metrics.py --fields <header under sources/> <class>")
            return 2
        return print_fields(Tree(REPO), argv[1], argv[2])
    if argv and argv[0] == "--calls":
        if len(argv) != 3:
            print("usage: arch_metrics.py --calls <header under sources/> <class>")
            return 2
        return print_calls(Tree(REPO), argv[1], argv[2])
    if argv and argv[0] == "--functions-selftest":
        return functions_selftest()
    if argv and argv[0] == "--functions":
        minimum = int(argv[1]) if len(argv) > 1 else 300
        blocks = [b for b in function_blocks(Tree(REPO)) if b[0] > minimum]
        for n, rel, line, header in blocks:
            print(f"  {n:5d}  {rel}:{line}  {header}")
        print(f"functions longer than {minimum} lines: {len(blocks)}")
        return 0
    if argv and argv[0] == "--check-reach":
        limits = REACH_LIMITS
        if "--limits" in argv:
            limits = pathlib.Path(argv[argv.index("--limits") + 1]).resolve()
        root = REPO
        if "--root" in argv:
            root = pathlib.Path(argv[argv.index("--root") + 1]).resolve()
        return check_reach(Tree(root), limits, "--update" in argv)
    started = time.perf_counter()
    root = REPO
    if "--root" in argv:
        root = pathlib.Path(argv[argv.index("--root") + 1]).resolve()
    tree = Tree(root)
    print_map(tree)
    print_layers(tree)
    print_headers(tree)
    print_sizes(tree)
    print_counters(tree)
    print(f"\narch_metrics: {time.perf_counter() - started:.1f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
