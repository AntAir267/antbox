#!/usr/bin/env python3
"""Compile-check every C and C++ file under src/ for Windows, from CMake compile databases.

    check_compile.py [--jobs N] [--root DIR] BUILD_DIR [BUILD_DIR ...]

Each BUILD_DIR is a configured Windows build (compile_commands.json): the SDL2 + Vulkan host and
the older GDI + Direct3D 11 one, which compile different files and different halves of the same
file. Each distinct command for a file of src/ is run unoptimised and without debug info into a
throwaway object, several times faster than the build (zig cc has no -fsyntax-only). An error, or a
file under src/ that no build compiles and NOT_WINDOWS does not name, is a failure: exit 1.
(third_party/ is compiled by the full build.)
"""
import argparse
import concurrent.futures
import json
import os
import shlex
import subprocess
import sys
import tempfile

# C and C++ files of src/ that no Windows build compiles, and why.
NOT_WINDOWS = {
    'src/d3d/d3d8_gl.c': 'desktop OpenGL through libepoxy: POSIX',
    'src/input/android_vibration.c': 'Android',
    'src/overlay/xbox_update_http_none.c': 'hosts without an HTTP client; Windows has xbox_update_http_win.c',
    'src/overlay/xbox_update_http_posix.c': 'POSIX',
    'src/platform/android_host.c': 'Android',
    'src/platform/win32_compat.c': 'the Win32 calls for POSIX hosts',
    'src/video/android_perf.c': 'Android',
    'src/video/android_vsync.c': 'Android',
}


def quick(argv):
    """The compile command `argv` without its outputs, optimisation and debug info."""
    out, skip = [], False
    for a in argv:
        if skip:
            skip = False
        elif a in ('-o', '-MF', '-MT', '-MQ'):
            skip = True
        elif a not in ('-MD', '-MMD', '-g', '-O1', '-O2', '-O3', '-Os'):
            out.append(a)
    return out + ['-O0', '-g0']


def load(build_dirs, root):
    """{(file relative to root, command without outputs, working directory)}."""
    jobs = set()
    for b in build_dirs:
        with open(os.path.join(b, 'compile_commands.json')) as f:
            db = json.load(f)
        for e in db:
            path = os.path.normpath(os.path.join(e['directory'], e['file']))
            rel = os.path.relpath(path, root)
            if not rel.startswith('src' + os.sep):
                continue
            argv = e.get('arguments') or shlex.split(e['command'])
            jobs.add((rel, tuple(quick(argv)), e['directory']))
    return jobs


def uncovered(root, jobs):
    """C and C++ files under src/ no job compiles and NOT_WINDOWS does not excuse; stale excuses too."""
    have = {rel for rel, _, _ in jobs}
    files = set()
    for d, _, names in os.walk(os.path.join(root, 'src')):
        files |= {os.path.relpath(os.path.join(d, n), root) for n in names if n.endswith(('.c', '.cc', '.cpp', '.cxx'))}
    return sorted(files - have - set(NOT_WINDOWS)), sorted(set(NOT_WINDOWS) & have | set(NOT_WINDOWS) - files)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--root', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
    ap.add_argument('build', nargs='+')
    a = ap.parse_args(argv)
    root = os.path.realpath(a.root)
    jobs = load(a.build, root)

    def run(item):
        n, (rel, cmd, cwd) = item
        r = subprocess.run([*cmd, '-o', os.path.join(tmp, '%d.o' % n)], cwd=cwd,
                           capture_output=True, text=True, errors='replace')
        return rel, r.returncode, r.stderr
    bad = 0
    with tempfile.TemporaryDirectory() as tmp, \
            concurrent.futures.ThreadPoolExecutor(max(1, a.jobs)) as pool:
        for rel, rc, err in pool.map(run, enumerate(sorted(jobs))):
            if rc:
                bad += 1
                lines = [x for x in err.splitlines() if 'error: ' in x] or err.splitlines()[-5:]
                print('FAIL %s' % rel)
                print('\n'.join('  ' + x for x in lines[:8]))
    missed, stale = uncovered(root, jobs)
    for rel in missed:
        print('FAIL %s: no Windows build compiles it (add it to one, or to NOT_WINDOWS with why)' % rel)
    for rel in stale:
        print('FAIL %s: in NOT_WINDOWS, but compiled for Windows or gone' % rel)
    ok = bool(jobs) and not (bad or missed or stale)
    print('check_compile: %s: %d compiles of %d files, %d failed; %d files not for Windows'
          % ('PASS' if ok else 'FAIL', len(jobs), len({r for r, _, _ in jobs}), bad, len(NOT_WINDOWS)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
