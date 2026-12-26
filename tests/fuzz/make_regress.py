#!/usr/bin/env python3
"""Hand-made regression inputs for the bugs fuzzing found, written into
tests/fuzz/regress/<harness>/ beside the minimised crash files. Synthetic:
each is built here from make_seeds.py's builders, as small as the bug needs.

    python3 tests/fuzz/make_regress.py
"""
import io
import os
import struct
import sys
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_seeds import xbe, u32  # noqa: E402

HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "regress")


def put(h, name, data):
    d = os.path.join(HERE, h)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


def patch(b, off, v):
    b = bytearray(b)
    struct.pack_into("<I", b, off, v)
    return bytes(b)


def main():
    one = [(".data", 0x11000, 0x100, 0x3, bytes(16))]
    base = xbe(one)
    put("fuzz_xbe_load", "empty_image", b"")
    put("fuzz_xbe_load", "short_header", b"XBEH" + bytes(0x100))
    # a section whose virtual size wraps va + size past 4 GB
    put("fuzz_xbe_load", "vsize_wrap", patch(base, 0x200 + 8, 0xFFFFF000))
    # raw offset + size wrapping below the image's size
    put("fuzz_xbe_load", "raw_wrap", patch(base, 0x200 + 12, 0xFFFFFFF8))
    # section table offset wrapping (headers "at" 0x10000 - 56)
    put("fuzz_xbe_load", "table_wrap", patch(patch(base, 0x120, 0x10000 - 56), 0x11C, 2))
    # certificate address below the base: offset near 4 GB
    put("fuzz_xbe_load", "cert_wrap", patch(base, 0x118, 0x10000 - 8))
    # a section name that runs to the end of the image without a NUL
    nm = bytearray(base)
    end = len(nm)
    nm += b"A" * 8
    put("fuzz_xbe_load", "name_unterminated", patch(bytes(nm), 0x200 + 20, 0x10000 + end))
    # TLS directory past RAM, and one whose data and zero fill overrun the block
    tls_far = xbe(one, tls=(0, 0, 0, 0, 0, 0))
    put("fuzz_xbe_load", "tls_dir_past_ram", patch(tls_far, 0x12C, 0x7FFF0000))
    put("fuzz_xbe_load", "tls_huge", xbe([(".tls", 0x11000, 0x100, 0x3, bytes(64))],
                                         tls=(0x11000, 0x11040, 0x11080, 0x11090, 0x200000, 0)))
    # kernel thunk table at the last dword of RAM, all non-zero up to it
    put("fuzz_xbe_load", "thunk_at_ram_end", patch(base, 0x158, (0x04000000 - 4) ^ 0x5B6D40B6))

    put("fuzz_path", "root_longer_than_buffer", b"D:\\default.xbe")

    # zip: a central directory entry whose local header offset is 0xFFFFFFF0
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_STORED) as z:
        z.writestr("a/save.bin", b"x" * 16)
    z = bytearray(b.getvalue())
    cd = z.find(b"PK\x01\x02")
    struct.pack_into("<I", z, cd + 42, 0xFFFFFFF0)
    put("fuzz_save_import", "zip_lho_wrap", bytes([0]) + bytes(z))
    # pushbuffers: [flags] then words; each sets the state it needs itself
    def pb(*pairs):
        w = []
        for m, *params in pairs:
            w.append(len(params) << 18 | m)
            w.extend(params)
        return bytes([0]) + u32(*w)
    put("fuzz_pb", "semaphore_unmapped", pb((0x0000, 0x97), (0x1D6C, 0x7FFFFFF0), (0x1D70, 1)))
    put("fuzz_pb", "const_load_past_c", pb((0x0000, 0x97), (0x1EA4, 0x4E4E4E4E),
                                           (0x0B80, 1, 2, 3, 4, 5, 6, 7, 8)))
    put("fuzz_pb", "clear_unmapped", pb((0x0000, 0x97), (0x0200, 640 << 16), (0x0204, 480 << 16),
                                        (0x0208, 0x00000128), (0x020C, 0x0A00 | 0x0A00 << 16),
                                        (0x0210, 0x7FF00000), (0x1D90, 0xFF00FF00), (0x1D94, 0xF0)))
    attrs = [(0x1760 + 4 * j, 0x2) for j in range(1, 16)]
    put("fuzz_pb", "vertex_array_unmapped", pb((0x0000, 0x97), (0x1720, 0x7FFFFFF0), (0x1760, 0x2 | 3 << 4 | 12 << 8),
                                               *attrs, (0x17FC, 5), (0x1808, 0, 1, 2), (0x17FC, 0)))
    print("regress inputs in", HERE)


if __name__ == "__main__":
    main()
