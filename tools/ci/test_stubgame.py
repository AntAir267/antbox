"""The stub game's expectations, checked without building or running it (tests/stubgame).

- expected_result.txt is recomputed here from what stub.asm does, so it is an oracle and not
  merely what one run of the runtime printed;
- mkxbe.py writes the same bytes twice, and tools/xbe_parser reads its entry point and kernel
  thunk table back (skipped without nasm);
- check.py's frame reference passes a frame drawn from itself and fails one drawn 48 px over.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

import pytest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
STUB = os.path.join(ROOT, 'tests', 'stubgame')
sys.path.insert(0, STUB)
import check  # noqa: E402

M = 0xFFFFFFFF


def f32(v):
    return struct.unpack('<I', struct.pack('<f', v))[0]


def oracle():
    """stub.asm's result lines, computed in Python (the comments name the routine)."""
    out = [('main_ctx1', 0x1234), ('main_ctx2', 0x5678)]
    x = 0x12345678                                      # int_maths
    for _ in range(1000):
        x = (x * 1103515245 + 12345) & M
        x ^= x >> 16
        x = ((x << 3) | (x >> 29)) & M
    out.append(('int_lcg', x))
    p = 0xDEADBEEF * 0x9E3779B9
    lo = (p & M) + 0xF0000000
    out += [('int_mul64_lo', lo & M), ('int_mul64_hi', ((p >> 32) + 1 + (lo >> 32)) & M)]
    q = int(-1000003 / 7)                               # idiv truncates
    out += [('int_idiv_q', q & M), ('int_idiv_r', (-1000003 - 7 * q) & M)]
    out += [('int_sar', (-0x12345 >> 5) & M), ('int_bsr', (0x00F00000).bit_length() - 1)]
    out.append(('x87_sqrt2_f32', f32(2 ** 0.5)))        # x87_maths
    third = struct.unpack('<II', struct.pack('<d', 1 / 3))
    out += [('x87_third_f64_lo', third[0]), ('x87_third_f64_hi', third[1])]
    out += [('x87_pi_x1000', round(3.141592653589793 * 1000)), ('x87_fcomip_above', 1)]
    madd = 1.5 * 2.25 + 2.5                             # sse_maths (exact in float)
    out += [('sse_mul_add', f32(madd)), ('sse_sqrt_div', f32(struct.unpack('<f', struct.pack(
        '<f', madd / 1.5))[0])), ('sse_cvttss2si', int(madd / 1.5))]
    v = 0
    for a, b in zip((1.5, -2.0, 0.25, 1024.0), (3.0, 0.5, -8.0, 0.125)):
        v ^= f32(a * b)
    out.append(('sse_mulps_xor', v))
    cases = {0: 0x100, 1: 0x211, 2: 0x322, 3: 0x433, 4: 0x433, 5: 0x544}
    s = 0                                               # switch_test
    for i in range(8):
        s = (s * 31 + cases.get(i, 0xBAD)) & M
    out.append(('switch_table', s))
    ops = (lambda a, b: a + b, lambda a, b: a * b, lambda a, b: a - b)
    s = 0                                               # fnptr_test
    for i, op in enumerate(ops):
        s = (s * 1000 + op(100 + i, 7)) & M
    out.append(('fn_pointers', (s + 12 * 12) & M))
    out += [('thread_create_status', 0), ('thread_wait_status', 0),
            ('thread_worker_sum', 7000 * 7001 // 2)]    # thread_test
    setup = 2 + 17 + 2 * 12 + 17 + 2 * 3                # gpu_test: pb_setup's words
    tris = 2 + 1 + 6 * 5 + 2                            # pb_triangles
    flip = 2 + 2
    out += [('gpu_contiguous_alloc', 1), ('gpu_physical_address', 1), ('gpu_kicks_consumed', 1),
            ('gpu_pushbuffer_words', 2 * (setup + tris + flip))]
    # seh_test: the inner filter passes the raise on (0), the global unwind runs the inner
    # __finally once, the outer filter takes 0xE0005EED and its block returns 9, and fs:[0]
    # is back where it was
    out += [('seh_except_block', 9), ('seh_finally_ran', 1), ('seh_chain_restored', 1)]
    out += [('perf_counter_advanced', 1), ('tick_count_not_backwards', 1)]
    return 'antbox stub game 1\n' + ''.join('%s 0x%08x\n' % kv for kv in out) + 'end\n'


def test_expected_result_is_the_oracle():
    with open(os.path.join(STUB, 'expected_result.txt')) as f:
        assert f.read() == oracle()


@pytest.mark.skipif(not shutil.which('nasm'), reason='no nasm')
def test_mkxbe_is_reproducible_and_parses():
    sys.path.insert(0, ROOT)
    from tools.xbe_parser.xbe_parser import XBEParser
    with tempfile.TemporaryDirectory() as tmp:
        a, b = os.path.join(tmp, 'a.xbe'), os.path.join(tmp, 'b.xbe')
        for out in (a, b):
            subprocess.run([sys.executable, os.path.join(STUB, 'mkxbe.py'), out], check=True,
                           stdout=subprocess.DEVNULL)
        assert open(a, 'rb').read() == open(b, 'rb').read()
        xbe = XBEParser(a).parse()
        assert xbe.header.entry_point == 0x00011000
        assert xbe.header.kernel_thunk_addr == 0x00018000
        assert len(xbe.kernel_imports) == 15
        assert [s.name for s in xbe.sections] == ['.text', '.rdata', '.data']


def write_bmp(path, w, h, pixel):
    stride = (w * 3 + 3) & ~3
    rows = []
    for y in range(h - 1, -1, -1):
        row = bytearray()
        for x in range(w):
            c = pixel(x + 0.5, y + 0.5)
            r, g, b = (int(round(v)) for v in c)
            row += bytes((b, g, r))
        rows.append(bytes(row) + b'\0' * (stride - w * 3))
    data = b''.join(rows)
    hdr = struct.pack('<2sIHHI', b'BM', 54 + len(data), 0, 0, 54)
    hdr += struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, len(data), 0, 0, 0, 0)
    with open(path, 'wb') as f:
        f.write(hdr + data)


def test_check_frame_reference():
    verts, clear, step = check.read_asm(os.path.join(STUB, 'stub.asm'))
    ref0 = check.reference(verts, clear, 0)
    ref1 = check.reference(verts, clear, step)
    # the reference with no edge exclusion, to draw from
    exclude, check.EDGE_PX = check.EDGE_PX, -1
    try:
        draw0 = check.reference(verts, clear, 0)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, 'f.bmp')
            write_bmp(path, 640, 480, draw0)
            check.EDGE_PX = exclude
            bad, n, _ = check.compare(path, ref0)
            assert n > 50000 and bad == 0
            bad, n, _ = check.compare(path, ref1)
            assert bad > check.BAD_FRACTION * n
    finally:
        check.EDGE_PX = exclude
