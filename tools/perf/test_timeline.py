"""tools/perf/timeline.py: the nesting check passes nested and abutting
spans and names a crossing one; a missing thread_name and a missing
required span are problems too."""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import timeline  # noqa: E402


def meta(tid, name):
    return {"ph": "M", "name": "thread_name", "pid": 1, "tid": tid, "args": {"name": name}}


def span(tid, name, ts, dur):
    return {"ph": "X", "name": name, "pid": 1, "tid": tid, "ts": ts, "dur": dur}


def test_nested_and_abutting_pass():
    ev = [meta(1, "a"), span(1, "outer", 0, 100), span(1, "inner", 10, 20),
          span(1, "inner", 30, 70), span(1, "next", 100, 5),
          meta(2, "b"), span(2, "other", 50, 200)]
    assert timeline.check(ev, ["outer", "other"]) == []


def test_crossing_is_named():
    ev = [meta(1, "a"), span(1, "outer", 0, 100), span(1, "cross", 50, 100)]
    p = timeline.check(ev, [])
    assert len(p) == 1 and "'cross'" in p[0] and "'outer'" in p[0]


def test_rounding_tolerated():
    ev = [meta(1, "a"), span(1, "outer", 0.001, 99.999), span(1, "inner", 50.0, 50.001)]
    assert timeline.check(ev, []) == []


def test_unnamed_row_and_required():
    ev = [span(7, "x", 0, 1)]
    p = timeline.check(ev, ["walk"])
    assert any("no thread_name" in s for s in p)
    assert any("'walk'" in s for s in p)


def test_main_reads_a_file(tmp_path, capsys):
    f = tmp_path / "t.json"
    f.write_text(json.dumps({"traceEvents": [meta(1, "a"), span(1, "walk", 0, 10)]}))
    assert timeline.main([str(f), "--check", "--require", "walk"]) == 0
    assert timeline.main([str(f)]) == 0
    assert "walk" in capsys.readouterr().out
    f.write_text("{not json")
    assert timeline.main([str(f), "--check"]) == 1
