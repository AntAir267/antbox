#!/usr/bin/env python3
"""Synthetic seed inputs for tests/fuzz, one folder per harness.

Every seed is built here from the formats' public descriptions (the XBE and
XDVDFS layouts on xboxdevwiki, the NV2A method headers, zip/deflate) and
AntBox's own structs; nothing comes from a game. No seed is named *.xbe.

    python3 tests/fuzz/make_seeds.py OUT_DIR
"""
import os
import random
import struct
import sys
import zipfile
import zlib
import io

R = random.Random(20261212)


def u32(*v):
    return struct.pack("<%dI" % len(v), *v)


def u16(*v):
    return struct.pack("<%dH" % len(v), *v)


# ---- XBE ---------------------------------------------------------------

def xbe(sections=(), tls=None, title="FUZZ TITLE", hdr_size=0x1000, img_extra=0):
    """A small image: header at 0, certificate at 0x180, section headers at
    0x200, names at 0x400, TLS directory at 0x500, section data from 0x1000."""
    base = 0x10000
    data_off = 0x1000
    raw = bytearray(0x1000)
    raw[0:4] = b"XBEH"
    struct.pack_into("<I", raw, 0x104, base)
    struct.pack_into("<I", raw, 0x108, hdr_size)
    struct.pack_into("<I", raw, 0x10C, 0)                 # size of image (unused)
    struct.pack_into("<I", raw, 0x118, base + 0x180)      # certificate
    struct.pack_into("<I", raw, 0x11C, len(sections))
    struct.pack_into("<I", raw, 0x120, base + 0x200)
    struct.pack_into("<I", raw, 0x124, 0x5)               # init flags
    struct.pack_into("<I", raw, 0x12C, base + 0x500 if tls else 0)
    t = title.encode("utf-16-le")[:80]
    raw[0x180 + 0x0C:0x180 + 0x0C + len(t)] = t
    struct.pack_into("<I", raw, 0x180 + 8, 0x4D530004)   # a made-up title id
    blobs = bytearray()
    name_at = 0x400
    thunk_va = 0
    for i, (name, va, vsize, flags, payload) in enumerate(sections):
        off = data_off + len(blobs)
        nm = name.encode() + b"\0"
        raw[name_at:name_at + len(nm)] = nm
        struct.pack_into("<6I", raw, 0x200 + i * 56, flags, va, vsize, off, len(payload),
                         base + name_at)
        name_at += (len(nm) + 3) & ~3
        blobs += payload
        blobs += b"\0" * ((-len(blobs)) % 16)
        if name == ".rdata":
            thunk_va = va
    if tls:
        struct.pack_into("<6I", raw, 0x500, *tls)
    struct.pack_into("<I", raw, 0x158, (thunk_va or 0x11000) ^ 0x5B6D40B6)
    return bytes(raw + blobs + b"\0" * img_extra)


def xbe_seeds():
    text = bytes.fromhex("558bec8b450803450c5dc3") * 8
    rdata = u32(0x80000001, 0x80000002, 0x80000010, 0) + b"\0" * 48
    data = bytes(range(64))
    yield "min", xbe()
    yield "three", xbe([(".text", 0x11000, 0x1000, 0x6, text),
                        (".rdata", 0x12000, 0x100, 0x2, rdata),
                        (".data", 0x13000, 0x2000, 0x3, data)])
    yield "tls", xbe([(".text", 0x11000, 0x100, 0x6, text),
                      (".tls", 0x12000, 0x100, 0x3, bytes(32)),
                      (".data", 0x13000, 0x100, 0x3, data)],
                     tls=(0x12000, 0x12020, 0x13010, 0x13020, 0x40, 0))
    yield "bss", xbe([(".bss", 0x14000, 0x8000, 0x3, b"")])
    yield "short", xbe([(".text", 0x11000, 0x1000, 0x6, text)])[:0x1010]


# ---- XDVDFS --------------------------------------------------------------

def dirent(left, right, sector, size, attr, name):
    nm = name.encode("latin-1")
    e = u16(left, right) + u32(sector, size) + bytes([attr, len(nm)]) + nm
    return e + b"\xff" * ((-len(e)) % 4)


def xdvdfs_seeds():
    # Sector 33 holds the root table, 34 a sub folder's, 35.. file data.
    sub = dirent(0, 0, 36, 5, 0x20, "inner.bin")
    e1 = dirent(0, 0, 35, 11, 0x20, "default.xbe")
    e2 = dirent(0, 0, 34, len(sub), 0x10, "media")
    root = bytearray(e1)
    off2 = len(root)
    root += e2
    root[0:2] = u16(0)
    root[2:4] = u16(off2 // 4)      # right child: media
    table = bytes(root) + b"\xff" * (2048 - len(root))
    body = table + sub + b"\xff" * (2048 - len(sub)) + b"hello world".ljust(2048, b"\0") + b"abcde"
    yield "tree", u32(33, len(root), 2) + bytes([0]) + body
    yield "base1", u32(33, len(root), 2) + bytes([1]) + body
    yield "empty", u32(33, 0, 0) + bytes([0])
    one = dirent(0, 0, 34, 3, 0x20, "a")
    yield "one", u32(33, len(one), 1) + bytes([0]) + one + b"\xff" * (2048 - len(one)) + b"xyz"


# ---- textures --------------------------------------------------------------

def stage(fmt_color, log_u, log_v, levels, dims=2, log_p=0, pitch=0, w=0, h=0, pal=0,
          border_src=1, filt=0x01012000):
    """A stage's 16 registers (SET_TEXTURE_OFFSET .. + 0x3C): offset, format,
    address, control0 (enable), control1 (pitch), filter, image rect,
    palette, border colour."""
    fmt = (dims << 4) | (fmt_color << 8) | (levels << 16) | (log_u << 20) | (log_v << 24) \
        | (log_p << 28) | (border_src << 3)
    r = [0] * 16
    r[0] = 0x00100000                # offset (resolved to the buffer)
    r[1] = fmt
    r[2] = 0x00010101
    r[3] = (1 << 30) | (0xFFF << 6)  # enable, max lod
    r[4] = pitch << 16
    r[5] = filt
    r[7] = (w << 16) | h
    r[8] = pal
    return r


def tex_seeds():
    def stage_input(regs, tex, flags=7, n=0, prog=0x1):
        return bytes([0, n, flags]) + u32(prog) + u32(*regs) + bytes([1] * 16) + tex
    yield "argb_swz", stage_input(stage(0x06, 4, 4, 2), bytes(R.getrandbits(8) for _ in range(1400)))
    yield "dxt1", stage_input(stage(0x0C, 5, 5, 3), bytes(R.getrandbits(8) for _ in range(700)))
    yield "dxt5", stage_input(stage(0x0F, 4, 3, 1), bytes(R.getrandbits(8) for _ in range(256)))
    yield "lin", stage_input(stage(0x12, 0, 0, 1, pitch=64, w=16, h=8), bytes(range(256)) * 2)
    yield "p8", stage_input(stage(0x0B, 3, 3, 1, pal=0x00200000 | (2 << 2)),
                            bytes(range(64)) + bytes(R.getrandbits(8) for _ in range(256)))
    yield "vol", stage_input(stage(0x06, 2, 2, 1, dims=3, log_p=2), bytes(1024))
    yield "zeta", bytes([1]) + u32(0x00000121, 0, 64 << 16) + u16(64, 16, 8) + bytes(1024)
    yield "swz", bytes([2, 4, 3, 2, 1, 0]) + bytes(range(256)) * 2
    yield "swz_box", bytes([2, 2, 2, 2, 2, 1]) + bytes(range(256))


# ---- shaders ---------------------------------------------------------------

def vsh_seeds():
    for i in range(4):
        n = 2 + i * 3
        words = []
        for k in range(n):
            w = [R.getrandbits(32) for _ in range(4)]
            w[0] = 0
            w[3] = w[3] & ~1 | (1 if k == n - 1 else 0)
            words += w
        yield "prog%d" % i, bytes([0, n, i, i & 1]) + u32(*words)
    yield "zeros", bytes([0, 1, 0, 0]) + bytes(16)


def combiner_seeds():
    yield "zeros", bytes(4 * 45)
    # stage 0: A = tex0, B = 1 (as D3D's MODULATE-ish defaults), final = spare0
    w = [0] * 45
    for n in range(8):
        w[n * 4 + 0] = 0x08200000
        w[n * 4 + 1] = 0x18300000
        w[n * 4 + 2] = 0x00000C00
        w[n * 4 + 3] = 0x00000C00
    w[32] = 0x00000001
    w[33] = 0x0000000C
    w[34] = 0x00001C80
    w[35] = 0x00000001
    yield "modulate", u32(*w)
    yield "random", bytes(R.getrandbits(8) for _ in range(180))


# ---- audio -----------------------------------------------------------------

def adpcm_seeds():
    yield "mono", bytes([0]) + u16(0x1234) + bytes([10, 0]) + bytes(R.getrandbits(8) for _ in range(32))
    yield "stereo", bytes([1]) + u16(0, ) + bytes([88, 8]) + u16(0xFFFF) + bytes([0, 0]) + \
        bytes(R.getrandbits(8) for _ in range(64))


def dsp_seeds():
    for i in range(3):
        words = [R.getrandbits(24) for _ in range(16 + i * 8)] + [0]
        yield "prog%d" % i, u16(0, len(words) - 1) + bytes([i & 1]) + u16(8) + u32(*words) + \
            u32(*[R.getrandbits(24) for _ in range(8)])
    yield "nops", u16(0, 7) + bytes([0]) + u16(0) + u32(*([0] * 8))


def gp_seeds():
    yield "eq", bytes([1, 3, 1, 0, 2, 10, 0, 2, 3, 0, 20, 0, 3, 4, 0, 0, 0, 2, 0, 0, 0, 1, 1]) + \
        bytes([3]) + u32(0, 0x100, 64) + bytes(4096)
    yield "prog", bytes([1, 1, 4, 0, 0, 0, 0, 0x40, 0, 16, 0, 0, 2, 1]) + bytes([3]) + u32(0, 0x100, 32) + \
        bytes(2048) + u32(*([0] * 64)) + u32(*[R.getrandbits(24) for _ in range(64)])


# ---- saves -----------------------------------------------------------------

def save_seeds():
    for method in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
        b = io.BytesIO()
        with zipfile.ZipFile(b, "w", method) as z:
            z.writestr("UDATA/4d530004/TitleMeta.xbx", "fuzz title\n" * 4)
            z.writestr("UDATA/4d530004/000000000000/SaveMeta.xbx", "slot\n")
            z.writestr("UDATA/4d530004/000000000000/data", bytes(range(256)) * 4)
        yield "zip%d" % method, bytes([0]) + b.getvalue()
    for i, text in enumerate([b"x" * 100, bytes(range(256)), b"abcabcabcabc" * 20]):
        c = zlib.compressobj(9, zlib.DEFLATED, -15)
        d = c.compress(text) + c.flush()
        yield "inflate%d" % i, bytes([1]) + u32(len(text)) + d
    yield "stored", bytes([1]) + u32(5) + bytes([1, 5, 0, 0xFA, 0xFF]) + b"hello"
    yield "ps2_small", bytes([2]) + bytes(R.getrandbits(8) for _ in range(512))
    yield "ps2_data", bytes([2]) + bytes(61772)


# ---- config, paths --------------------------------------------------------

def cfg_seeds():
    yield "basic", b'# settings\nwidescreen = true\nscale = 2\nname = "player"\nbias = -0.5\n' \
        b'list = [1, 2, 3]\nnames = ["a", "b"]\n[video]\nfps = 60\nmode = "auto"\n'
    yield "nested", b'[a]\nx = 1\n[b]\ny = [1.5, -2e3, inf, nan]\nz = "s\\"q\\n"\n'
    yield "empty", b""


def path_seeds():
    for i, p in enumerate([r"D:\default.xbe", r"D:\media\fonts\a.xpr", r"\Device\Harddisk0\Partition1\TDATA\4d530004\x.dat",
              r"T:\save.dat", r"U:\4d530004\000000000000\SaveMeta.xbx", r"E:\UDATA\4d530004\TitleMeta.xbx",
              r"Z:\cache\a", r"\??\D:\x", r"\Device\CdRom0\media\x", r"C:\xboxdash.xbe",
              r"\Device\Harddisk0\Partition2", r"D:\..\..\x", "D:\\" + "a\\" * 120]):
        yield "p%02d" % i, p.encode()


# ---- pushbuffer -------------------------------------------------------------

def hdr(method, count, subch=0, noninc=False):
    return (0x40000000 if noninc else 0) | count << 18 | subch << 13 | method


def pb_seeds():
    w = []
    def m(method, *params, subch=0):
        w.append(hdr(method, len(params), subch))
        w.extend(params)
    m(0x0000, 0x97)                                  # SET_OBJECT (Kelvin) on subch 0
    m(0x1760, 0x2 | 3 << 4)                          # vertex array 0: float3
    for j in range(1, 16):
        m(0x1760 + 4 * j, 0x2)
    m(0x17FC, 5)                                     # BEGIN triangles
    w.append(hdr(0x1818, 9, noninc=True))            # INLINE_ARRAY
    w.extend(struct.unpack("<9I", struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 1, 0)))
    m(0x17FC, 0)
    m(0x1D94, 0xF0)                                  # CLEAR_SURFACE
    yield "tri", bytes([0]) + u32(*w)
    w2 = [hdr(0x17FC, 1), 6, hdr(0x1800, 2, noninc=True), 0x00010000, 0x00030002, hdr(0x17FC, 1), 0]
    yield "ae16", bytes([0]) + u32(*w2)
    yield "nops", bytes([0]) + u32(*([0] * 16))
    yield "jump", bytes([0]) + u32(hdr(0x0100, 1), 0, 0x20000001 | 0x01800000, 0)


SETS = {
    "fuzz_xbe_load": xbe_seeds, "fuzz_xdvdfs": xdvdfs_seeds, "fuzz_tex": tex_seeds,
    "fuzz_vsh": vsh_seeds, "fuzz_combiners": combiner_seeds, "fuzz_adpcm": adpcm_seeds,
    "fuzz_dsp56k": dsp_seeds, "fuzz_apu_gp": gp_seeds, "fuzz_save_import": save_seeds,
    "fuzz_cfg": cfg_seeds, "fuzz_path": path_seeds, "fuzz_pb": pb_seeds,
}


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "seeds"
    for name, fn in SETS.items():
        d = os.path.join(out, name)
        os.makedirs(d, exist_ok=True)
        for seed, data in fn():
            with open(os.path.join(d, "seed_" + seed), "wb") as f:
                f.write(data)
    print("seeds in", out)


if __name__ == "__main__":
    main()
