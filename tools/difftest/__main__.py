"""python -m tools.difftest: differential testing of tools/recomp against
Unicorn.

  python -m tools.difftest                      # quick: every form, 8 states
  python -m tools.difftest --long               # 64 states per form, -O2 and -O0
  python -m tools.difftest -k 'shl|shr' -n 200  # some forms, many states
  python -m tools.difftest --group x87 -v
  python -m tools.difftest --list               # the forms, by group
  python -m tools.difftest funcs XBE FUNCTIONS_JSON [-n N] [--max N]   # function level
"""
import argparse
import os
import sys
import time
from collections import Counter


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "census":
        from . import census
        return census.main(argv[1:])
    if argv and argv[0] in ("seq", "seq-report", "seq-replay"):
        from . import seq
        return {"seq": seq.main, "seq-report": seq.report,
                "seq-replay": seq.replay}[argv[0]](argv[1:])
    if argv and argv[0] == "cover":
        from . import cover
        return cover.main(argv[1:])
    if argv and argv[0] == "funcs":
        from . import funcs
        return funcs.main(argv[1:])
    ap = argparse.ArgumentParser(prog="python -m tools.difftest")
    ap.add_argument("-k", dest="pattern", help="regex on form names")
    ap.add_argument("-x", dest="exclude", help="regex of form names to leave out")
    ap.add_argument("--group", action="append", help="form group (repeatable)")
    ap.add_argument("-n", "--states", type=int, default=None, help="states per form")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--long", action="store_true", help="64 states per form, -O2 and -O0")
    ap.add_argument("--opt", default="-O2", help="compiler optimisation for the lifted C")
    ap.add_argument("--no-fuse", action="store_true", help="skip the cmp+jcc fused variants")
    ap.add_argument("--no-reg-locals", action="store_true")
    ap.add_argument("--join-flags", action="store_true")
    ap.add_argument("--fp-locals", action="store_true", help="the x87 state in locals (recomp --fp-locals)")
    ap.add_argument("-j", "--jobs", type=int, default=int(os.environ.get("CI_JOBS", "4")))
    ap.add_argument("--workdir", help="keep the generated C and binaries here")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args(argv)

    from . import runner
    try:
        import unicorn  # noqa: F401
    except ImportError:
        print("difftest: unicorn is not installed (pip install unicorn)", file=sys.stderr)
        return 2
    forms = runner.select(a.pattern, a.group, a.exclude)
    if a.list:
        by = Counter(f.group for f in forms)
        for f in forms:
            print(f"{f.group:10s} {f.name:48s} {f.code.hex()}")
        print(", ".join(f"{g} {n}" for g, n in sorted(by.items())), f"total {len(forms)}")
        return 0
    n = a.states or (64 if a.long else 8)
    opts = [a.opt] + (["-O0"] if a.long and a.opt != "-O0" else [])
    worst = 0
    for opt in opts:
        print(f"== {len(forms)} forms, {n} states each, seed {a.seed}, {opt}"
              f"{' (no reg locals)' if a.no_reg_locals else ''}"
              f"{' (fp locals)' if a.fp_locals else ''}", flush=True)
        stats, timing = runner.run(forms, states_per_form=n, seed=a.seed,
                                   fuse=not a.no_fuse, workdir=a.workdir, opt=opt,
                                   jobs=a.jobs, reg_locals=not a.no_reg_locals,
                                   join_flags=a.join_flags, keep=bool(a.workdir),
                                   fp_locals=a.fp_locals or None)
        bad = runner.report(stats, timing, verbose=a.verbose)
        notes = Counter()
        for s in stats:
            notes.update(s.notes)
        for k, v in sorted(notes.items()):
            print(f"  masked: {k}: {v} runs")
        worst = max(worst, bad)
    return 1 if worst else 0


if __name__ == "__main__":
    sys.exit(main())
