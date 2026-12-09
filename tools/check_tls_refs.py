#!/usr/bin/env python3
"""Fail a MinGW build whose code reads a thread-local variable through its plain global address.

On MinGW a thread-local variable's symbol sits in .tls: that is the template each thread's copy starts from. Code must
reach the copy through the TLS slot (gs:0x58 + _tls_index). A `.refptr.<name>` access to such a symbol reads the
template instead, which never changes. MinGW GCC 16 emitted that at -O3 in HP3-Recompiled for the lifted x87 stack
g_fp_stack, hoisting its address out of a loop, and the lifted x87 code read zeros. AntBox's generated code keeps the
same variables thread-local (g_fp_stack, g_eax ..., RECOMP_TLS in templates/runtime/recomp_types.h), so a port built
with MinGW GCC is exposed to the same thing.

This lists every .refptr use of a .tls symbol in the linked executable (a PE: objdump and nm that read pei-x86-64,
either the MinGW cross binutils or a host binutils built with PE support). Exit 1 when there is one, 0 otherwise,
including for an image without a .tls section (an ELF or Mach-O build has nothing to check). Run from the build by
xboxrecomp_check_tls_refs(<target>) (cmake/check_tls_refs.cmake), or by hand:

    python3 tools/check_tls_refs.py [--objdump x86_64-w64-mingw32-objdump] [--nm x86_64-w64-mingw32-nm] game.exe

Adapted from HP3-Recompiled's port/tools/check_tls_refs.py (Barthes-Recompiled/HP3-Recompiled ecd59ade,
Copyright (c) 2026 MiddleDucky and barthes_recompiled contributors, MIT licence; see NOTICE). Changed here: the
disassembly is streamed rather than held in memory (a port's executable disassembles to gigabytes), and a run with
nothing to check says so.
"""
import argparse
import re
import subprocess
import sys

REFPTR = re.compile(r"<\.refptr\.([A-Za-z0-9_$.@?]+)>")


def tls_range(objdump, exe):
    """(start, end) VMAs of the .tls section, or None."""
    out = subprocess.run([objdump, "-h", exe], capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 4 and f[1] == ".tls":
            lo = int(f[3], 16)
            return lo, lo + int(f[2], 16)
    return None


def tls_symbols(nm, exe, lo, hi):
    """Names of the data symbols that lie inside [lo, hi)."""
    names = set()
    out = subprocess.run([nm, exe], capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        f = line.split()
        if len(f) == 3 and f[1] in ("d", "D", "b", "B") and lo <= int(f[0], 16) < hi:
            names.add(f[2])
    return names


def refptr_reads(lines, tls):
    """'function: instruction' for each line that names .refptr.<a .tls symbol>."""
    func, bad = "?", []
    for line in lines:
        line = line.rstrip("\n")
        if line.endswith(">:"):
            func = line.split("<", 1)[1][:-2]
            continue
        m = REFPTR.search(line)
        if m and m.group(1) in tls:
            bad.append(f"{func}: {line.strip()}")
    return bad


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--objdump", default="objdump")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("exe")
    a = ap.parse_args(argv)

    rng = tls_range(a.objdump, a.exe)
    if rng is None:
        print(f"check_tls_refs: {a.exe} has no .tls section; nothing to check")
        return 0
    tls = tls_symbols(a.nm, a.exe, *rng)

    with subprocess.Popen([a.objdump, "-d", "--no-show-raw-insn", a.exe], stdout=subprocess.PIPE,
                          text=True) as p:
        bad = refptr_reads(p.stdout, tls)
    if p.returncode:
        raise subprocess.CalledProcessError(p.returncode, a.objdump)

    if bad:
        print(f"check_tls_refs: {len(bad)} read(s) of thread-local variables through their global address "
              f"(the .tls template, not the thread's copy):", file=sys.stderr)
        for b in bad[:50]:
            print("  " + b, file=sys.stderr)
        if len(bad) > 50:
            print(f"  ... and {len(bad) - 50} more", file=sys.stderr)
        print("check_tls_refs: build the generated code at -O2, or find what made GCC take the address",
              file=sys.stderr)
        return 1
    print(f"check_tls_refs: {len(tls)} thread-local variables, no global address reads")
    return 0


if __name__ == "__main__":
    sys.exit(main())
