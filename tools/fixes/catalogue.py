#!/usr/bin/env python3
"""Write docs/FIXES-CATALOGUE.md from the rows in src/platform/recomp_fixes.h.

    python3 tools/fixes/catalogue.py           # write it
    python3 tools/fixes/catalogue.py --check   # exit 1 if it is stale

The header is the one place a fix is described; this page is how a game (or
another project) looks a symptom up.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HEADER = ROOT / "src/platform/recomp_fixes.h"
OUT = ROOT / "docs/FIXES-CATALOGUE.md"
FIELDS = ("id", "name", "kind", "games", "symptom", "cause", "evidence", "source")


def rows(text):
    body = text.split("#define RECOMP_FIXES(F)", 1)[1].split("/* end */", 1)[0]
    body = body.replace("\\\n", "\n")
    out = []
    for m in re.finditer(r"\bF\((.*?)\)\s*(?=\bF\(|$)", body, re.S):
        args, cur, i, s = [], "", 0, m.group(1)
        while i < len(s):
            c = s[i]
            if c == '"':
                j = i + 1
                while s[j] != '"':
                    j += 2 if s[j] == "\\" else 1
                cur += bytes(s[i + 1:j], "utf-8").decode("unicode_escape")
                i = j + 1
            elif c == ",":
                args.append(cur.strip()); cur = ""; i += 1
            elif c.isspace():
                i += 1
            else:
                cur += c; i += 1
        args.append(cur.strip())
        if len(args) != len(FIELDS):
            raise SystemExit(f"recomp_fixes.h: a row has {len(args)} fields, not {len(FIELDS)}: {args[:2]}")
        out.append(dict(zip(FIELDS, args)))
    return out


def render(rs):
    lines = [
        "# Per-game fixes",
        "",
        "Generated from `src/platform/recomp_fixes.h` by `tools/fixes/catalogue.py`; edit the header, not this page.",
        "",
        "A per-game fix is built into AntBox and off unless a game turns it on, from its main:",
        "`recomp_fixes_set(\"name,name\")`. `RECOMP_FIX=name,-name` changes the set for an A/B run;",
        "`RECOMP_FIX=help` prints this list. A fix shown hardware-correct that every game passes with",
        "moves into the core and leaves this page. A **workaround** makes a symptom go without a known",
        "cause, and waits for the real fix.",
        "",
        "Looking for a symptom? Search this page for what you see.",
        "",
    ]
    if not rs:
        lines.append("No per-game fixes yet.")
    for r in rs:
        kind = "workaround" if r["kind"] == "RFIX_WORKAROUND" else "measured"
        lines += [
            f"## `{r['name']}` ({kind})",
            "",
            f"- **Games verified on:** {r['games']}",
            f"- **Symptom:** {r['symptom']}",
            f"- **Cause:** {r['cause']}",
            f"- **Evidence:** {r['evidence']}",
            f"- **Source:** {r['source']}",
            "",
        ]
    return "\n".join(lines).rstrip() + "\n"


def main():
    page = render(rows(HEADER.read_text(encoding="utf-8")))
    if "--check" in sys.argv:
        if not OUT.exists() or OUT.read_text(encoding="utf-8") != page:
            print(f"{OUT.relative_to(ROOT)} is stale: run python3 tools/fixes/catalogue.py")
            return 1
        return 0
    OUT.write_text(page, encoding="utf-8")
    print(f"wrote {OUT.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
