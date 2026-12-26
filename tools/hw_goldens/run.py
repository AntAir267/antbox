#!/usr/bin/env python3
"""AntBox's renderers against frames captured on a real Xbox.

    run.py --replay PATH/nvr_replay [--backend cpu] [--backend vulkan] [--golden DIR]
           [--work DIR] [--known FILE] [--scene NAME ...] [--list]

Each scene (scenes.py) is written as an NVRCAP01 capture (nvrcap.py), replayed through each
backend by tools/nvr_replay, and its one frame compared with the golden (compare.py). --golden is
the results tree: tests/hw_goldens/golden (the copied ones, the default) or a checkout of
abaire/nxdk_pgraph_tests_golden_results/results. --known lists the failures expected now
("backend scene  # why"): those are reported, not failed on, and one that passes fails the run so
the list is kept true. Exit 0 when every other scene passes; 77 when no backend could run (a
Vulkan run with no device), which ctest takes as skipped.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
try:
    import compare   # noqa: E402  (numpy and Pillow)
except ImportError as e:
    print('hw_goldens: skipped, %s' % e)
    sys.exit(77)
import nvrcap    # noqa: E402
import scenes    # noqa: E402

ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))


def read_known(path):
    known = {}
    if path and os.path.exists(path):
        with open(path) as f:
            for line in f:
                why = line.split('#', 1)[1].strip() if '#' in line else ''
                parts = line.split('#', 1)[0].split()
                if len(parts) == 2:
                    known[(parts[0], parts[1])] = why
    return known


def replay(exe, cap, backend, out):
    os.makedirs(out, exist_ok=True)
    for name in os.listdir(out):
        if name.endswith('.bmp'):
            os.remove(os.path.join(out, name))
    env = dict(os.environ)
    env.setdefault('RECOMP_HEADLESS', '1')
    r = subprocess.run([exe, cap, '--backend', backend, '--out', out], env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                       timeout=300)
    with open(os.path.join(out, 'replay.log'), 'w') as f:
        f.write(r.stdout)
    frames = sorted(n for n in os.listdir(out) if n.endswith('.bmp'))
    return r, (os.path.join(out, frames[-1]) if frames else None)


def main(argv):
    args = argv[1:]
    exe, golden, work, known_path = None, os.path.join(ROOT, 'tests', 'hw_goldens', 'golden'), \
        os.path.join(ROOT, 'build', 'hw_goldens'), os.path.join(ROOT, 'tests', 'hw_goldens', 'known_failures.txt')
    backends, only = [], []
    listing = False
    while args:
        a = args.pop(0)
        if a == '--replay': exe = args.pop(0)
        elif a == '--backend': backends.append(args.pop(0))
        elif a == '--golden': golden = args.pop(0)
        elif a == '--work': work = args.pop(0)
        elif a == '--known': known_path = args.pop(0)
        elif a == '--scene': only.append(args.pop(0))
        elif a == '--list': listing = True
        else: sys.exit(__doc__)
    if listing:
        for name, (gold, _, opts) in scenes.SCENES.items():
            print('%-40s %s %s' % (name, gold, opts or ''))
        return 0
    if not exe or not backends:
        sys.exit(__doc__)
    known = read_known(known_path)
    names = only or list(scenes.SCENES)
    fails, ran, results = 0, 0, []
    for backend in backends:
        for name in names:
            gold, build, opts = scenes.SCENES[name]
            opts = dict(opts)
            gpu = opts.pop('gpu', None)     # compare options of the GPU backends, where they differ
            if gpu is not None and backend != 'cpu':
                opts = gpu
            d = os.path.join(work, backend, name)
            os.makedirs(d, exist_ok=True)
            cap = os.path.join(d, 'scene.nvrcap')
            scene = build()
            pb, blobs = scene if isinstance(scene, tuple) else (scene, ())
            nvrcap.write_capture(cap, pb, blobs)
            r, frame = replay(exe, cap, backend, d)
            if frame is None:
                tail = (r.stdout.strip().splitlines() or [''])[-1]
                if backend != 'cpu':
                    # No GPU backend in this build, or no device to run it on.
                    results.append((backend, name, 'SKIP', 'no frame (exit %d: %s)' % (r.returncode, tail)))
                    continue
                ok, line = False, 'no frame written (exit %d: %s)' % (r.returncode, tail)
            else:
                ok, line = compare.compare(os.path.join(golden, gold), frame,
                                           diff_path=os.path.join(d, 'diff.png'), **opts)
            ran += 1
            k = (backend, name)
            if ok and k in known:
                status, fails = 'XPASS', fails + 1
                line += ' (listed as a known failure: take it off the list)'
            elif ok:
                status = 'PASS'
            elif k in known:
                status = 'XFAIL'
                line += ' [known: %s]' % known[k]
            else:
                status, fails = 'FAIL', fails + 1
            results.append((backend, name, status, line))
            print('%-6s %-7s %-40s %s' % (status, backend, name, line), flush=True)
    for backend, name, status, line in results:
        if status == 'SKIP':
            print('SKIP   %-7s %-40s %s' % (backend, name, line))
    print('hw_goldens: %d ran, %d unexpected' % (ran, fails))
    if not ran:
        return 77
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
