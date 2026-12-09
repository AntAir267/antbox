#!/usr/bin/env python3
"""A capture's push-buffer methods, one line each, in nv2a-trace's text form.

  methodlog.py CAPTURE [--kicks] [--range A-B] [--out FILE]

Reads an NVRCAP01 capture (RECOMP_NVR_CAPTURE, src/nvr/nvr_capture.h),
keeps the guest memory it records page by page, and walks each kick's
push buffer the way the executor's walker does (src/kernel/nv2a_pb_scan.c:
jumps old and new, one level of call and return, a method's parameters
running on into the next kick), printing every method with its parameter
the way XboxDev's nv2a-trace (NV2ALog.py, MIT) logs hardware:

  nv2a_pgraph_method <subch>: 0x<class> -> 0x<method> 0x<DATA>

with `<NO_DATA>` for a header of no parameters and a `Flip (stall) <n>`
line and a blank one before each Kelvin FLIP_STALL, as nv2a-trace's flip
hook writes them. So a capture can be diffed with a hardware trace of the
same scene (skip both files' first two lines, the headers):

  diff <(tail -n +3 hw/nv2a_log.txt) <(methodlog.py run.nvrcap | tail -n +3)

The class is the one bound to the method's subchannel: SET_OBJECT's handle
looked up in RAMHT in the captured NV2A register space, as the executor
does (nv2a_pb_exec.c, object_class). Before a subchannel's SET_OBJECT the
executor's defaults stand (0: Kelvin 0x97, 2: image blit 0x9f, 3: surfaces
2D 0x62). nv2a-trace prints PGRAPH's CTX_SWITCH1 class instead, read before
the method runs: the two differ only on the first method after a switch
between subchannels of different classes, where nv2a-trace shows the old.

A software method (Kelvin NO_OPERATION, 0x100) runs the title's dispatcher,
which may patch the push buffer the walk reads next (Wreckless's method 3);
the capture holds what it wrote just before an NVRCAP_SWM record, and that
is applied there, as nvr_replay does.

--kicks adds a `# kick <n>: 0x<from> -> 0x<to>` line before each kick (not
in nv2a-trace's form; grep it out to diff). --range A-B prints kicks A..B
only (counted from 0), still walking the others for the state they set.
"""
import argparse
import struct
import sys

NVRCAP_SPACE, NVRCAP_PAGE, NVRCAP_KICK, NVRCAP_END = 1, 2, 3, 4
NVRCAP_STATE, NVRCAP_GAMMA, NVRCAP_STATE2, NVRCAP_SWM = 5, 6, 7, 8
NVRCAP_ENV, NVRCAP_HUD = 9, 10
PAGE = 4096
WORD_LIMIT = 0x100000           # the walker's: a walk that never reaches PUT

KELVIN, IMAGE_BLIT, SURFACES_2D = 0x97, 0x9F, 0x62
NV097_NO_OPERATION, NV097_FLIP_STALL = 0x100, 0x130
NV2A_RAMHT, NV2A_PRAMIN = 0x002210, 0x700000


class Capture:
    def __init__(self, f, out, show_kicks=False, lo=0, hi=None):
        self.f = f
        self.out = out
        self.show_kicks = show_kicks
        self.lo, self.hi = lo, hi
        self.spaces = {}            # space -> [guest base, bytearray]
        self.kicks = 0
        self.flips = 0
        self.swm_missing = 0
        # The walker's state, kept across kicks as the executor keeps it.
        self.left = 0
        self.subch = 0
        self.method = 0
        self.noninc = False
        self.in_call = False
        self.ret_va = 0
        self.cls = [KELVIN, 0, IMAGE_BLIT, SURFACES_2D, 0, 0, 0, 0]

    # ── the file ────────────────────────────────────────────────────────

    def rd(self, n):
        b = self.f.read(n)
        if len(b) != n:
            raise EOFError
        return b

    def record(self, in_swm=False):
        """Read and apply one record; returns its type. A KICK met inside a
        software method's records is not read (the caller rewinds)."""
        t, = struct.unpack("<I", self.rd(4))
        if t == NVRCAP_SPACE:
            sp, guest, size = struct.unpack("<IIQ", self.rd(16))
            # Only the contiguous window (the push buffer) and the NV2A
            # registers (RAMHT, PRAMIN) are read here; RAM is skipped.
            if sp in (1, 2):
                self.spaces[sp] = [guest, bytearray(size)]
        elif t == NVRCAP_PAGE:
            sp, off = struct.unpack("<II", self.rd(8))
            data = self.rd(PAGE)
            s = self.spaces.get(sp)
            if s and off + PAGE <= len(s[1]):
                s[1][off:off + PAGE] = data
        elif t == NVRCAP_KICK:
            if in_swm:
                return t
            frm, to = struct.unpack("<II", self.rd(8))
            self.kick(frm, to)
        elif t == NVRCAP_STATE:
            self.rd(12)
        elif t == NVRCAP_STATE2:
            self.rd(16)
        elif t == NVRCAP_GAMMA:
            self.rd(768)
        elif t == NVRCAP_SWM:
            self.rd(4)
        elif t == NVRCAP_ENV:
            n, = struct.unpack("<I", self.rd(4))
            self.rd(n)
        elif t == NVRCAP_HUD:
            self.rd(8)
        elif t != NVRCAP_END:
            raise ValueError("unknown record %u at %d" % (t, self.f.tell() - 4))
        return t

    def software_method(self):
        """The dispatcher's writes, up to its SWM record; nothing (and the
        file where it was) when the capture has none before the next kick."""
        at = self.f.tell()
        try:
            while True:
                t = self.record(in_swm=True)
                if t == NVRCAP_SWM:
                    return
                if t in (NVRCAP_KICK, NVRCAP_END):
                    break
        except EOFError:
            pass
        self.f.seek(at)
        self.swm_missing += 1

    # ── memory ──────────────────────────────────────────────────────────

    def contig(self):
        s = self.spaces.get(1)
        if not s:
            raise ValueError("no contiguous space (1) in the capture")
        return s

    def nv2a_u32(self, off):
        s = self.spaces.get(2)
        if not s or off + 4 > len(s[1]):
            return 0
        return struct.unpack_from("<I", s[1], off)[0]

    def object_class(self, handle):
        """RAMHT -> instance -> class, as nv2a_pb_exec.c's object_class."""
        ramht = self.nv2a_u32(NV2A_RAMHT)
        table = ((ramht >> 4) & 0x1F) << 12
        size = 1 << (((ramht >> 16) & 3) + 12)
        for i in range(0, size - 7, 8):
            if self.nv2a_u32(NV2A_PRAMIN + table + i) == handle:
                ctx = self.nv2a_u32(NV2A_PRAMIN + table + i + 4)
                if ctx & 0x80000000:
                    inst = (ctx & 0xFFFF) << 4
                    if inst and inst + 12 <= 0x100000:
                        return self.nv2a_u32(NV2A_PRAMIN + inst) & 0xFF
                    return 0
        return 0

    # ── the walk ────────────────────────────────────────────────────────

    def emit(self, line):
        if self.lo <= self.kicks and (self.hi is None or self.kicks <= self.hi):
            self.out.write(line)

    def method_line(self, subch, method, data):
        if subch == 0 and method == NV097_FLIP_STALL and self.cls[0] == KELVIN:
            self.flips += 1
            self.emit("Flip (stall) %d\n\n" % self.flips)
        self.emit("nv2a_pgraph_method %d: 0x%x -> 0x%x %s\n"
                  % (subch, self.cls[subch], method,
                     "<NO_DATA>" if data is None else "0x%X" % data))

    def stop(self, why, at, w):
        sys.stderr.write("methodlog: kick %d stopped at 0x%08X (word 0x%08X): %s\n"
                         % (self.kicks, at, w, why))
        self.left = 0
        self.in_call = False

    def kick(self, frm, to):
        base, mem = self.contig()
        size = len(mem)
        if self.show_kicks:
            self.emit("# kick %d: 0x%08X -> 0x%08X\n" % (self.kicks, frm, to))
        va, words = frm, 0
        while va != to:
            if words >= WORD_LIMIT:
                self.stop("word limit", va, 0)
                break
            off = va - base
            if not 0 <= off <= size - 4:
                self.stop("outside the contiguous window", va, 0)
                break
            w = struct.unpack_from("<I", mem, off)[0]
            at = va
            va += 4
            words += 1
            if self.left:                           # a parameter
                subch, method = self.subch, self.method
                if subch == 0 and method == 0:
                    self.cls[0] = self.object_class(w) or self.cls[0]
                elif method == 0:
                    self.cls[subch] = self.object_class(w)
                self.method_line(subch, method, w)
                if subch == 0 and method == NV097_NO_OPERATION:
                    self.software_method()
                if not self.noninc:
                    self.method += 4
                self.left -= 1
                continue
            if (w & 3) == 1 or (w & 0xE0000003) == 0x20000000:
                tgt = w & ~3 if (w & 3) == 1 else w & 0x1FFFFFFC
                if tgt >= size:
                    self.stop("jump outside the window", at, w)
                    break
                va = base | tgt
                continue
            if (w & 3) == 2:                        # call
                tgt = w & ~3
                if self.in_call:
                    self.stop("call inside a call", at, w)
                    break
                if tgt >= size:
                    self.stop("call outside the window", at, w)
                    break
                self.ret_va = va
                self.in_call = True
                va = base | tgt
                continue
            if w == 0x00020000:                     # return
                if not self.in_call:
                    self.stop("return outside a call", at, w)
                    break
                va = self.ret_va
                self.in_call = False
                continue
            if (w & 0xE0030003) == 0 or (w & 0xE0030003) == 0x40000000:
                self.left = (w >> 18) & 0x7FF
                self.subch = (w >> 13) & 7
                self.method = w & 0x1FFC
                self.noninc = (w & 0xE0000000) == 0x40000000
                if not self.left:
                    self.method_line(self.subch, self.method, None)
                continue
            self.stop("unknown word", at, w)
            break
        self.kicks += 1

    def run(self):
        if self.f.read(8) != b"NVRCAP01":
            raise ValueError("not an NVRCAP01 capture")
        try:
            while self.record() != NVRCAP_END:
                if self.hi is not None and self.kicks > self.hi:
                    break
        except EOFError:
            pass                    # a capture cut short: what it has


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("capture")
    ap.add_argument("--kicks", action="store_true", help="a comment line before each kick")
    ap.add_argument("--range", default=None, metavar="A-B", help="only kicks A..B")
    ap.add_argument("--out", default=None, help="write here instead of stdout")
    args = ap.parse_args(argv)
    lo, hi = 0, None
    if args.range:
        a, _, b = args.range.partition("-")
        lo, hi = int(a), int(b) if b else int(a)
    out = open(args.out, "w", encoding="utf-8") if args.out else sys.stdout
    try:
        out.write("pgraph method log from methodlog.py (%s)\n\n" % args.capture)
        with open(args.capture, "rb") as f:
            cap = Capture(f, out, args.kicks, lo, hi)
            cap.run()
    except (OSError, ValueError) as ex:
        sys.stderr.write("methodlog: %s\n" % ex)
        return 1
    finally:
        if args.out:
            out.close()
    if cap.swm_missing:
        sys.stderr.write("methodlog: %d software methods had no NVRCAP_SWM record\n"
                         % cap.swm_missing)
    return 0


if __name__ == "__main__":
    sys.exit(main())
