#!/usr/bin/env python3
"""Read a RECOMP_TRACE=timeline file (src/platform/timeline_trace.h).

The file is Chrome trace-event JSON: open it in ui.perfetto.dev for the
picture. This prints what the picture would make you add up by hand, per
row and span name: count, total, mean and longest, and with --check it
verifies the file is one Perfetto will draw as recorded:

  - it parses as JSON with a traceEvents list;
  - every row an event is on has a thread_name;
  - complete spans ("X") on one row nest: each one either ends before the
    next starts or contains it whole (Perfetto drops or misdraws spans
    that cross, so a call site that records overlapping spans on one
    thread is a bug there, not here).

  timeline.py run.json                  summary
  timeline.py run.json --check          and exit 1 on a problem
  timeline.py run.json --row nv2a-ack   only rows whose name starts so
  timeline.py run.json --check --require walk --require hold
                                        and each named span must be there
"""
import argparse
import json
import sys
from collections import defaultdict

# Times are written to the nanosecond (3 decimals of a microsecond); a
# child's rounded end may pass its parent's by that much.
EPS_US = 0.002


def load(path):
    with open(path, "r", encoding="utf-8") as f:
        doc = json.load(f)
    if isinstance(doc, list):           # the format allows a bare array
        doc = {"traceEvents": doc}
    if not isinstance(doc, dict) or not isinstance(doc.get("traceEvents"), list):
        raise ValueError("no traceEvents list")
    return doc["traceEvents"]


def rows_of(events):
    names = {}
    for e in events:
        if e.get("ph") == "M" and e.get("name") == "thread_name":
            names[(e.get("pid"), e.get("tid"))] = e.get("args", {}).get("name", "?")
    return names


def check(events, require):
    """Problems found, as strings."""
    problems = []
    names = rows_of(events)
    spans = defaultdict(list)
    seen = set()
    for e in events:
        ph = e.get("ph")
        if ph in ("X", "i", "I", "B", "E"):
            key = (e.get("pid"), e.get("tid"))
            if key not in names:
                problems.append("event %r on tid %r with no thread_name" % (e.get("name"), key[1]))
                names[key] = "?"
            seen.add(e.get("name"))
        if ph == "X":
            try:
                ts, dur = float(e["ts"]), float(e["dur"])
            except (KeyError, TypeError, ValueError):
                problems.append("span %r without numeric ts/dur" % e.get("name"))
                continue
            if dur < 0:
                problems.append("span %r at %.3f has negative dur" % (e.get("name"), ts))
            spans[(e.get("pid"), e.get("tid"))].append((ts, dur, e.get("name")))
    for key, lst in spans.items():
        # Parents first at a shared start: the longer one.
        lst.sort(key=lambda s: (s[0], -s[1]))
        stack = []
        for ts, dur, name in lst:
            end = ts + dur
            while stack and ts >= stack[-1][1] - EPS_US:
                stack.pop()
            if stack and end > stack[-1][1] + EPS_US:
                p = stack[-1]
                problems.append("%s: %r [%.3f, %.3f] crosses %r [%.3f, %.3f]"
                                % (names.get(key, key), name, ts, end, p[2], p[0], p[1]))
                continue
            stack.append((ts, end, name))
    for r in require:
        if r not in seen:
            problems.append("no %r event" % r)
    return problems


def summary(events, row_prefix):
    names = rows_of(events)
    acc = defaultdict(lambda: [0, 0.0, 0.0])
    t_lo, t_hi = None, None
    for e in events:
        if e.get("ph") not in ("X", "i"):
            continue
        row = names.get((e.get("pid"), e.get("tid")), "?")
        if row_prefix and not row.startswith(row_prefix):
            continue
        ts = float(e.get("ts", 0.0))
        dur = float(e.get("dur", 0.0)) if e["ph"] == "X" else 0.0
        t_lo = ts if t_lo is None else min(t_lo, ts)
        t_hi = ts + dur if t_hi is None else max(t_hi, ts + dur)
        a = acc[(row, e.get("name"))]
        a[0] += 1
        a[1] += dur
        a[2] = max(a[2], dur)
    if t_lo is None:
        print("no events")
        return
    secs = (t_hi - t_lo) / 1e6
    print("%.3f s, %d rows" % (secs, len({k[0] for k in acc})))
    print("%-34s %-28s %8s %10s %9s %9s" % ("row", "span", "count", "total ms", "mean us", "max us"))
    for (row, name), (n, tot, mx) in sorted(acc.items(), key=lambda kv: (kv[0][0], -kv[1][1])):
        print("%-34s %-28s %8d %10.2f %9.1f %9.1f"
              % (row[:34], str(name)[:28], n, tot / 1e3, tot / n if n else 0.0, mx))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("file")
    ap.add_argument("--check", action="store_true", help="verify parse and nesting; exit 1 on a problem")
    ap.add_argument("--require", action="append", default=[], metavar="NAME",
                    help="with --check: a span or mark of this name must be present")
    ap.add_argument("--row", default="", help="summary: only rows whose name starts with this")
    args = ap.parse_args(argv)
    try:
        events = load(args.file)
    except (OSError, ValueError) as ex:
        print("%s: %s" % (args.file, ex), file=sys.stderr)
        return 1
    if args.check:
        problems = check(events, args.require)
        for p in problems[:50]:
            print("PROBLEM " + p)
        if len(problems) > 50:
            print("... %d more" % (len(problems) - 50))
        print("%d events, %d problems" % (len(events), len(problems)))
        return 1 if problems else 0
    summary(events, args.row)
    return 0


if __name__ == "__main__":
    sys.exit(main())
