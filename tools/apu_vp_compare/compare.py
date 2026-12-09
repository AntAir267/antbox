"""Old against new voice processor output (tools/apu_vp_compare/harness.c).

    python3 compare.py old.bin new.bin

Per scenario: the largest and mean absolute difference over every bin and
sample, over all frames and over the frames after the first (a voice's first
frame fades in on the new code, V2), and the frame and bin of the largest.
Values are in full-scale units (1.0 = 0 dBFS); x 32768 for 16-bit steps.
AntBox's own file (MIT).
"""
import struct
import sys

import numpy as np

BINS, SAMPLES = 32, 32


def read(path):
    out = {}
    order = []
    with open(path, 'rb') as f:
        while True:
            hdr = f.read(32)
            if len(hdr) < 32:
                break
            name = hdr.split(b'\0', 1)[0].decode()
            (frames,) = struct.unpack('<i', f.read(4))
            data = np.frombuffer(f.read(frames * BINS * SAMPLES * 4), dtype='<f4')
            out[name] = data.reshape(frames, BINS, SAMPLES).astype(np.float64)
            order.append(name)
    return order, out


def main(argv):
    order, old = read(argv[1])
    _, new = read(argv[2])
    print(f"{'scenario':22} {'max':>10} {'mean':>10} {'max f>0':>10} {'mean f>0':>10}"
          f" {'rms old':>9} {'rms new':>9}  where (frame, bin)")
    for name in order:
        a, b = old[name], new[name]
        d = np.abs(a - b)
        rest = d[1:]
        f, k, _ = np.unravel_index(np.argmax(d), d.shape)
        print(f"{name:22} {d.max():10.3g} {d.mean():10.3g} {rest.max():10.3g} {rest.mean():10.3g}"
              f" {np.sqrt((a ** 2).mean()):9.4f} {np.sqrt((b ** 2).mean()):9.4f}  ({f}, {k})")


if __name__ == '__main__':
    main(sys.argv)
