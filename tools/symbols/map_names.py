"""
Recover function names from an MSVC linker MAP file.

Two modes:

  resolve   MAP + analysis.json -> {va: name} for the title the MAP belongs to.

  port      Carry XDK *library* names from a title that has a MAP onto a title
            that does not, by matching library code byte-for-byte.

            Donors do NOT have to share the target's XDK version. Measured:
            ATV3 (XDK 5849) named 504 functions in Burnout 3 (also 5849), and
            Starcraft Ghost (XDK 5659) named 657 in the same binary at the same
            precision. Where both named the same address they agreed 99.1% of
            the time (422/426), so XDK library code is stable enough across
            versions to port names between them. Prefer several donors over one
            and merge the results; the union beat either alone (735 vs 504).

            A signature found at several of the target's function starts
            (look-alike wrappers: the same opening bytes, different callees) is
            settled by spacing: the one candidate as far from a matched
            neighbour as the donor function is from that neighbour in the
            donor (library code keeps its order and spacing within an object).
            Repeated until nothing changes; --no-anchor turns it off. An
            anchored match says where, not what: HP3-Recompiled found one
            anchored "SetVolume" that was SetMixBinVolumes. So they are counted
            apart ("anchored") and listed with --anchored-out for checking.
            The rule is HP3-Recompiled's tools/xdk_port/match.py _anchor
            (Barthes-Recompiled/HP3-Recompiled ecd59ade, MIT, (c) 2026
            MiddleDucky and the barthes_recompiled contributors), adapted.

Why section:offset and not Rva+Base
-----------------------------------
A MAP's `Rva+Base` column is relative to the PE's preferred load address
(0x400000). imagebld discards that when it emits the XBE, and the XBE's section
layout is its own. The section:offset pair does survive: MAP section index N is
XBE section N-1, so

    xbe_va = xbe_sections[n - 1].virtual_addr + offset

Verified against ATV3 Lawless (XDK 5849), where the MAP's `entry point at
0001:0000d398` resolves to 0x0001E398 -- the XBE header's entry point -- and
all 11,189 publics land inside their claimed section.

Names are emitted raw (still MSVC-mangled). Sanitising to C identifiers is
tools/ghidra_naming/merge_names.py's job; this writes the same {addr: name}
shape it does, so the two are interchangeable downstream.
"""

import argparse
import json
import re
import sys
from pathlib import Path

# " 0001:00000000 00101896H .text                   CODE"
SEC_RE = re.compile(r"^\s*([0-9a-f]{4}):([0-9a-f]{8})\s+([0-9a-f]+)H\s+(\S+)\s+(\S+)\s*$", re.I)
# " 0001:00000000       ?foo@@YAXXZ   00400700 f i FOO.obj"
SYM_RE = re.compile(r"^\s*([0-9a-f]{4}):([0-9a-f]{8})\s+(\S+)\s+([0-9a-f]{8})\s", re.I)
ENTRY_RE = re.compile(r"entry point at\s+([0-9a-f]{4}):([0-9a-f]{8})", re.I)

# Sections holding statically-linked XDK library code, i.e. the code that is
# shared between titles built against the same XDK and so can be name-ported.
DEFAULT_XDK_SECTIONS = ["D3D", "D3DX", "DSOUND", "WMADEC", "XGRPH", "XPP",
                        "XONLINE", "XNET", "DOLBY", "XACTENG"]

# 12 bytes: long enough that ambiguous hits are rare, short enough to usually
# land before the first relocated operand. Tuned on ATV3 -> Burnout 3, where it
# gave the best precision at near-peak yield.
DEFAULT_SIG_LEN = 12


def load_sections(analysis_path):
    a = json.load(open(analysis_path))
    return [(s["name"], int(s["virtual_addr"], 16), s["virtual_size"],
             int(s["raw_addr"], 16), s["raw_size"]) for s in a["sections"]], a


def parse_map(map_path, sections):
    """MAP -> ({va: name}, entry_va or None). MAP section N is XBE section N-1."""
    lines = Path(map_path).read_text(errors="replace").splitlines()

    sec_va = {}
    for ln in lines:
        m = SEC_RE.match(ln)
        if m:
            idx = int(m.group(1), 16)
            if 0 < idx <= len(sections):
                sec_va.setdefault(idx, sections[idx - 1][1])

    syms = {}
    for ln in lines:
        m = SYM_RE.match(ln)
        if not m:
            continue
        idx, off, name = int(m.group(1), 16), int(m.group(2), 16), m.group(3)
        if idx in sec_va:
            syms[sec_va[idx] + off] = name

    entry = None
    for ln in lines:
        m = ENTRY_RE.search(ln)
        if m:
            idx, off = int(m.group(1), 16), int(m.group(2), 16)
            if idx in sec_va:
                entry = sec_va[idx] + off
            break
    return syms, entry


def check_entry(entry, xbe):
    """Does the MAP describe the build this XBE actually is?

    A MAP and an XBE sitting in the same drop are not necessarily the same
    build. Resolving the MAP's entry point and comparing it to the one in the
    XBE header is a cheap identity check: it agrees for a matched pair and
    diverges immediately for a mismatched one. Xyanide (2003-05-07) ships a MAP
    from 17:42 next to an XBE built 14 hours later, and without this it
    silently yields 20,642 wrong names at 10% recall.
    """
    if entry is None:
        print("note: no entry point in MAP; cannot verify it matches the XBE.")
        return True
    actual = int(xbe["entry_point"], 16)
    if entry == actual:
        print(f"entry point check: MATCH ({entry:#010x}) -- MAP describes this XBE")
        return True
    print(f"ERROR: entry point mismatch. MAP resolves to {entry:#010x}, "
          f"XBE header says {actual:#010x}.\n"
          f"       The MAP and XBE are different builds; the names would be "
          f"wrong. Find the XBE built alongside this MAP.", file=sys.stderr)
    return False


def va_to_off(sections, va):
    for _n, sva, vsz, ra, rsz in sections:
        if sva <= va < sva + vsz and (va - sva) < rsz:
            return ra + (va - sva)
    return None


def _find_all(blob, sig, limit=2):
    out, i = [], blob.find(sig)
    while i >= 0 and len(out) < limit:
        out.append(i)
        i = blob.find(sig, i + 1)
    return out


# how many places a signature is looked for, for the spacing rule
ANCHOR_CANDIDATES = 16


def anchor_by_spacing(ambiguous, matched):
    """Settle donor functions found at several target starts by their spacing
    to a matched neighbour (see the module docstring).

    ambiguous: {donor_va: [target candidate va, ...]}; matched: {donor_va:
    target_va}, extended in place. Returns the donor addresses settled.
    A candidate already matched to another donor function is never taken,
    and an anchored match can anchor further ones."""
    import bisect
    anchored = set()
    progress = True
    while progress:
        progress = False
        done = sorted(matched)
        taken = set(matched.values())
        for a in sorted(set(ambiguous) - anchored):
            i = bisect.bisect_left(done, a)
            deltas = {matched[n] - n for n in done[max(0, i - 1):i + 1]}
            fit = [c for c in ambiguous[a] if c - a in deltas and c not in taken]
            if len(fit) == 1:
                matched[a] = fit[0]
                taken.add(fit[0])
                anchored.add(a)
                bisect.insort(done, a)
                progress = True
    return anchored


def port_names(donor_raw, donor_secs, donor_syms, tgt_raw, tgt_secs,
               tgt_starts, xdk_sections, sig_len, anchor=True):
    """Match donor XDK code into the target. Keeps only unambiguous matches
    that land on a function the target's own detector already found; with
    anchor, also signatures found at several starts that one neighbour's
    spacing settles (stats["anchored"], stats["anchored_at"])."""
    ranges = {n: (va, va + vsz) for n, va, vsz, _ra, _rsz in donor_secs
              if n in xdk_sections}
    blobs = [(sva, tgt_raw[ra:ra + rsz]) for n, sva, _vsz, ra, rsz in tgt_secs
             if n in xdk_sections]

    names, stats = {}, {"unique": 0, "ambiguous": 0, "absent": 0,
                        "unusable": 0, "off_start": 0, "anchored": 0, "anchored_at": []}
    matched, ambiguous = {}, {}
    for va, name in donor_syms.items():
        if not any(lo <= va < hi for lo, hi in ranges.values()):
            continue
        off = va_to_off(donor_secs, va)
        if off is None:
            stats["unusable"] += 1
            continue
        sig = donor_raw[off:off + sig_len]
        # A mostly-zero opening is padding, not code: it matches everywhere.
        if len(sig) < sig_len or sig.count(0) > sig_len // 2:
            stats["unusable"] += 1
            continue

        found = []
        for sva, blob in blobs:
            for p in _find_all(blob, sig, ANCHOR_CANDIDATES if anchor else 2):
                found.append(sva + p)
            if len(found) > 1 and not anchor:
                break
        if not found:
            stats["absent"] += 1
        elif len(found) > 1:
            stats["ambiguous"] += 1
            at = [f for f in found if f in tgt_starts]
            if at:
                ambiguous[va] = (at, name)
        else:
            stats["unique"] += 1
            # The check that makes this trustworthy: agree with the target's
            # own analysis, or drop it.
            if found[0] in tgt_starts:
                names[found[0]] = name
                matched[va] = found[0]
            else:
                stats["off_start"] += 1
    if anchor and ambiguous:
        # one target address named by two donor names: neither (as below)
        settled = anchor_by_spacing({a: c for a, (c, _) in ambiguous.items()}, matched)
        for a in sorted(settled):
            t = matched[a]
            if t in names:
                continue
            names[t] = ambiguous[a][1]
            stats["anchored"] += 1
            stats["anchored_at"].append(t)
    return names, stats


def _load_starts(functions_json):
    f = json.load(open(functions_json))
    if isinstance(f, dict):
        f = f.get("functions", list(f.values())[0])
    return {int(x["start"], 16) for x in f}


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[1],
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="mode", required=True)

    r = sub.add_parser("resolve", help="MAP + analysis.json -> {va: name}")
    r.add_argument("map_file")
    r.add_argument("analysis_json")
    r.add_argument("-o", "--output", required=True)

    t = sub.add_parser("port", help="carry XDK names onto a title with no MAP")
    t.add_argument("--donor-map", required=True)
    t.add_argument("--donor-xbe", required=True)
    t.add_argument("--donor-analysis", required=True)
    t.add_argument("--target-xbe", required=True)
    t.add_argument("--target-analysis", required=True)
    t.add_argument("--target-functions", required=True,
                   help="functions.json from tools.disasm. Run it WITHOUT "
                        "--text-only or the XDK sections have no functions to "
                        "match against and nearly everything is discarded.")
    t.add_argument("--sig-len", type=int, default=DEFAULT_SIG_LEN)
    t.add_argument("--sections", default=",".join(DEFAULT_XDK_SECTIONS))
    t.add_argument("--no-anchor", action="store_true",
                   help="drop every signature found at several function starts, as "
                        "before (no spacing rule)")
    t.add_argument("--anchored-out", metavar="JSON",
                   help="also write the names placed by spacing alone, to check by hand")
    t.add_argument("-o", "--output", required=True)

    a = p.parse_args()

    if a.mode == "resolve":
        secs, xbe = load_sections(a.analysis_json)
        syms, entry = parse_map(a.map_file, secs)
        print(f"resolved {len(syms)} symbols")
        if not check_entry(entry, xbe):
            sys.exit(2)
        json.dump({f"{v:#010x}": n for v, n in sorted(syms.items())},
                  open(a.output, "w"), indent=1)
        print(f"wrote {a.output}")
        return

    donor_secs, donor_a = load_sections(a.donor_analysis)
    tgt_secs, tgt_a = load_sections(a.target_analysis)

    dv, tv = donor_a.get("xdk_version"), tgt_a.get("xdk_version")
    if dv != tv:
        # Not a problem in practice: a 5659 donor named MORE of Burnout 3
        # (5849) than a 5849 donor did, at the same precision. Worth printing
        # only so a wildly mismatched pairing is visible.
        print(f"note: donor is XDK {dv}, target is XDK {tv}. Library code is "
              f"largely stable across versions; mismatched donors still work.")
    else:
        print(f"both titles are XDK {dv}")

    donor_syms, donor_entry = parse_map(a.donor_map, donor_secs)
    # The donor's MAP must describe the donor's XBE, or every signature is
    # taken from the wrong bytes.
    if not check_entry(donor_entry, donor_a):
        sys.exit(2)
    names, stats = port_names(
        Path(a.donor_xbe).read_bytes(), donor_secs, donor_syms,
        Path(a.target_xbe).read_bytes(), tgt_secs, _load_starts(a.target_functions),
        [s.strip() for s in a.sections.split(",")], a.sig_len, anchor=not a.no_anchor)

    kept = len(names) - stats["anchored"]
    print(f"  unique matches:  {stats['unique']}")
    print(f"  ambiguous:       {stats['ambiguous']} ({stats['anchored']} settled by spacing)")
    print(f"  absent:          {stats['absent']}")
    print(f"  unusable sig:    {stats['unusable']}")
    print(f"  dropped (not a detected function start): {stats['off_start']}")
    if stats["unique"]:
        print(f"  kept {kept} names ({100*kept/stats['unique']:.1f}% of unique matches)"
              + (f", and {stats['anchored']} by spacing" if stats["anchored"] else ""))
    json.dump({f"{v:#010x}": n for v, n in sorted(names.items())},
              open(a.output, "w"), indent=1)
    print(f"wrote {a.output}")
    if a.anchored_out:
        json.dump({f"{v:#010x}": names[v] for v in sorted(stats["anchored_at"])},
                  open(a.anchored_out, "w"), indent=1)
        print(f"wrote {a.anchored_out} (placed by spacing: where, not what)")


if __name__ == "__main__":
    main()
