#!/usr/bin/env python3
"""Architecture plan R18.0: two digests of docs/architecture_review_plan.md. Read-only; prints to stdout.

    python tools/plan_status.py findings               # the numbered findings of section 10 and who refers to them
    python tools/plan_status.py findings --before=12   # ... counting only references made before section 12
    python tools/plan_status.py findings "--before=#### Сверка выполнения плана"   # ... before that line (a prefix)
    python tools/plan_status.py tails [lo] [hi]        # sentences of section 11 that leave something undone (lines)

findings: every numbered item of 10.1 .. 10.N with the plan lines that refer to it -- "(10.8, п. 2)", "10.1, п. 1-2,
9-10" anywhere from section 10 on, and "10.2.5" in sections 11 and 12 (in section 10 the dotted form would be the item
itself). An item nobody refers to is tagged [NO-REF]: no step claims it. That is a question, not a verdict -- a later
step may have closed it without naming it; R18.0 answers each one with an anchor in the code. R18.0's list is the one
before the reconciliation of 2026-11-30 (the second form above): what waves 0-3 left unclaimed. The reconciliation and
section 12 name those items themselves, so without the switch most of them count as claimed.

tails: sentences holding «не покрыто», «осталось», «ждёт» and their kin, with the step they stand under -- what a
reconciliation gathers (plan section 12.0, item 3: a "not covered" names the step that will cover it).
"""
import io
import pathlib
import re
import sys

PLAN = pathlib.Path(__file__).resolve().parent.parent / "docs" / "architecture_review_plan.md"

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")

with io.open(PLAN, "r", encoding="utf-8", newline="") as f:
    lines = [l.rstrip("\r\n") for l in f.read().split("\n")]


def find(prefix):
    for i, l in enumerate(lines):
        if l.startswith(prefix):
            return i
    raise SystemExit("no line " + prefix)


s10 = find("## 10. ")
s11 = find("## 11. ")
s113 = find("### 11.3 ")

mode = sys.argv[1] if len(sys.argv) > 1 else "findings"

if mode == "tails":
    marks = re.compile(
        r"(?i)не покрыт|не сделан|не проверен|не запускал|не воспроизв|открыто|открыт владел|ждёт|ждет|"
        r"осталось|остаётся|остается за|отдельный шаг|отдельным шагом|отложен|оставлен[оаы]? |позже|"
        r"следующ(ие|ая|ей) порци|частично|не закрыт|не сравнен|не мерил|не измерен|не доказан")
    step_re = re.compile(r"\*\*((?:M\d+|R\d+(?:\.\d+[a-zа-я]?\d?)?)[^*]{0,60}?)\*\*")
    lo = int(sys.argv[2]) if len(sys.argv) > 2 else s11 + 1
    hi = int(sys.argv[3]) if len(sys.argv) > 3 else s113
    cur = "-"
    para = []
    para_start = 0

    def flush():
        global para
        if not para:
            return
        text = " ".join(p.strip() for p in para)
        sents = re.split(r"(?<=[.;!?])\s+(?=[А-ЯA-Z(«`*])", text)
        for s in sents:
            if marks.search(s):
                out = s if len(s) <= 520 else s[:520] + " ..."
                print("%d [%s] %s" % (para_start, cur, out))
        para = []

    for i in range(lo - 1, hi):
        l = lines[i]
        m = step_re.search(l)
        if m and (l.lstrip().startswith("- **") or l.lstrip().startswith("**")):
            flush()
            cur = m.group(1).strip()[:40]
        if not l.strip():
            flush()
            continue
        if not para:
            para_start = i + 1
        para.append(l)
    flush()

elif mode == "findings":
    ref_re = re.compile(r"10\.(\d+),?\s*п\.\s*([\d,\s\-–и]+)")
    dotted_re = re.compile(r"(?<![\d.])10\.(\d+)\.(\d+)(?![\d.])")
    refs = {}
    until = len(lines)
    for arg in sys.argv[2:]:
        if arg.startswith("--before="):
            mark = arg.split("=", 1)[1]
            until = find("## %s. " % mark if mark.isdigit() else mark)
    for i in range(s10, until):
        for m in ref_re.finditer(lines[i]):
            sec = int(m.group(1))
            for part in re.split(r"[,и]", m.group(2)):
                part = part.strip()
                if not part:
                    continue
                r = re.split(r"[-–]", part)
                try:
                    a = int(r[0])
                    b = int(r[-1])
                except ValueError:
                    continue
                for k in range(a, b + 1):
                    refs.setdefault((sec, k), []).append(i + 1)
        if i >= s11:
            for m in dotted_re.finditer(lines[i]):
                refs.setdefault((int(m.group(1)), int(m.group(2))), []).append(i + 1)
    sec = None
    sec_re = re.compile(r"^### 10\.(\d+) ")
    item_re = re.compile(r"^(\d+)\. (.*)")
    total = 0
    unreferenced = 0
    for i in range(s10, s11):
        l = lines[i]
        m = sec_re.match(l)
        if m:
            sec = int(m.group(1))
            print("\n== 10.%d %s" % (sec, l[4:]))
            continue
        m = item_re.match(l)
        if m and sec is not None:
            k = int(m.group(1))
            body = m.group(2)
            j = i + 1
            while len(body) < 230 and j < s11 and lines[j].startswith("   "):
                body += " " + lines[j].strip()
                j += 1
            where = refs.get((sec, k), [])
            own = [w for w in where if not (i + 1 <= w <= j + 12)]
            tag = "ref@" + ",".join(str(w) for w in sorted(set(own))[:6]) if own else "NO-REF"
            total += 1
            unreferenced += 0 if own else 1
            print("%d 10.%d.%d [%s] %s" % (i + 1, sec, k, tag, body[:230]))
    print("\n%d findings, %d without a reference" % (total, unreferenced))

else:
    raise SystemExit(__doc__)
