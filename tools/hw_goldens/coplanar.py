#!/usr/bin/env python3
"""Coplanar triangles: does a decal fight the surface under it?

    coplanar.py --replay PATH/nvr_replay [--backend cpu ...] [--work DIR] [--limits FILE] [--zeta]

A rectangle is drawn as two triangles (the surface), then the same plane again from other vertices
(four triangles round an inner point, reaching past the rectangle), in each of the six orders a
triangle's vertices can come in: z- and W-buffered, on a few planes, polygon offset off, on both,
or on the second only (a decal, pulled towards the eye). No golden: a pixel is counted when the
second pass, which covers the surface at the same depth, does not pass the depth test there.

  equal   offset off, EQUAL: the two depths are not the same number
  lequal  offset off, LEQUAL: the second pass is lost (what a game sees as flicker)
  both    LEQUAL, the same offset on both
  decal   LEQUAL, a negative offset on the second pass only: none may be lost

--limits: "backend buffer shader test max" lines, the most lost pixels a line's cases may have in
all; more fails the run, and lines not listed are not run. --zeta prints a hash of the depth each
offset-off scene leaves on the rectangle, to compare two builds. Exit 0, 1 on a limit passed, 77 when no backend ran.
"""
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
try:
    import numpy as np
    from PIL import Image
    import run          # noqa: E402
except ImportError as e:
    print('coplanar: skipped, %s' % e)
    sys.exit(77)
import nvrcap           # noqa: E402
import pgraph           # noqa: E402
from filter_scenes import show_zeta     # noqa: E402
from pgraph import Host, W, H           # noqa: E402
from pgraph_scenes import shader        # noqa: E402

RECT = (40.0, 30.0, 600.0, 450.0)
ORDERS = ((0, 1, 2), (1, 2, 0), (2, 0, 1), (0, 2, 1), (2, 1, 0), (1, 0, 2))
# (value at (0, 0), change per pixel in x, in y): z in Z24 units, exact in float at every vertex (so
# what is counted is the interpolation, not the vertices), or 1 / w
# (w is rounded in the vertices: the last plane has a row where it is a whole number to within that)
PLANES = {
    'z': ((4.0e6, 1000.0, 7000.0), (9.0e6, -3776.0, 9104.0), (15.0e6, 16.0, 1696.0)),
    'w': ((1 / 4000.0, 1.7e-6, 2.1e-5), (1 / 900.0, -1.1e-6, 3.3e-6), (1 / 60000.0, 0.0, 1.0e-6),
          (1 / 40000.0, 0.0, 1.0e-8)),
}
FUNC = {'equal': 0x202, 'lequal': 0x203, 'both': 0x203, 'decal': 0x203, 'always': 0x207}


def meshes():
    x0, y0, x1, y1 = RECT
    a = [((x0, y0), (x1, y0), (x1, y1)), ((x0, y0), (x1, y1), (x0, y1))]
    x0, y0, x1, y1 = x0 - 17.25, y0 - 11.5, x1 + 23.0625, y1 + 19.75
    m, c = (287.3125, 201.6875), ((x0, y0), (x1, y0), (x1, y1), (x0, y1))
    return a, [(c[i], c[(i + 1) % 4], m) for i in range(4)]


def scene(buf, plane, order, test, basic, zeta=False):
    host = Host('z24s8')
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    x0, y0, x1, y1 = (int(v) for v in RECT)
    host.prepare_draw(0xFF000000)
    host.m(pgraph.WINDOW_CLIP_H, (x1 - 1) << 16 | x0)       # the second pass reaches past it
    host.m(pgraph.WINDOW_CLIP_V, (y1 - 1) << 16 | y0)
    host.m(pgraph.CULL_FACE_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 1)
    host.m(pgraph.DEPTH_MASK, 1)
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    host.m(pgraph.ZMIN_MAX_CONTROL, 0x10)
    host.mf(pgraph.CLIP_MIN, 0.0)
    host.mf(pgraph.CLIP_MAX, 16777215.0)
    host.m(pgraph.CONTROL0, 0x100000 | (1 << 16 if buf == 'w' else 0))
    host.set_blend(False)
    host.shader_stage_program()
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    if basic:                                                # no combiners: the backends' own shader
        host.m(pgraph.COMBINER_CONTROL, 0)
    p0, px, py = PLANES[buf][plane]
    for n, mesh in enumerate(meshes()):
        on = test == 'both' or (test == 'decal' and n == 1)
        s = -1.0 if test == 'decal' else 1.0
        host.mf(pgraph.POLYGON_OFFSET_SCALE_FACTOR, 2.0 * s if on else 0.0)
        host.mf(pgraph.POLYGON_OFFSET_BIAS, 4.0 * s if on else 0.0)
        host.m(pgraph.POLY_OFFSET_FILL_ENABLE, int(on))
        host.m(pgraph.DEPTH_FUNC, FUNC[test] if n else 0x207)
        host.set_diffuse_f(0.0, 1.0, 0.0) if n else host.set_diffuse_f(1.0, 0.0, 0.0)
        host.begin(pgraph.TRIANGLES)
        for tri in mesh:
            for k in (ORDERS[order] if n else ORDERS[0]):
                x, y = tri[k]
                v = p0 + px * x + py * y
                # W-buffered, z is a perspective projection's (near 1), which is not to be stored
                host.set_vertex(x, y, *((v, 1.0) if buf == 'z' else (16777215.0 * (1.0 - v), 1.0 / v)))
        host.end()
    if zeta:
        show_zeta(host)
    return host.finish()


def main(argv):
    args, exe, backends, zeta = argv[1:], None, [], False
    work, limits = os.path.join(run.ROOT, 'build', 'coplanar'), {}
    while args:
        a = args.pop(0)
        if a == '--replay': exe = args.pop(0)
        elif a == '--backend': backends.append(args.pop(0))
        elif a == '--work': work = args.pop(0)
        elif a == '--zeta': zeta = True
        elif a == '--limits':
            for line in open(args.pop(0)):
                p = line.split('#', 1)[0].split()
                if len(p) == 5:
                    limits[tuple(p[:4])] = int(p[4])
        else: sys.exit(__doc__)
    if not exe or not backends:
        sys.exit(__doc__)

    def shot(backend, *a, **kw):
        d = os.path.join(work, backend)
        os.makedirs(d, exist_ok=True)
        s = scene(*a, **kw)
        pb, blobs = s if isinstance(s, tuple) else (s, ())
        nvrcap.write_capture(os.path.join(d, 'scene.nvrcap'), pb, blobs)
        _, frame = run.replay(exe, os.path.join(d, 'scene.nvrcap'), backend, d)
        return None if frame is None else np.asarray(Image.open(frame).convert('RGB')).copy()

    bad = ran = 0
    x0, y0, x1, y1 = (int(v) for v in RECT)
    for backend in backends:
        if shot(backend, 'z', 0, 0, 'always', False) is None:
            print('SKIP   %s: no frame' % backend)
            continue
        ran += 1
        if zeta:
            for buf in 'zw':
                for plane in range(len(PLANES[buf])):
                    for order in range(6):
                        f = shot(backend, buf, plane, order, 'always', False, zeta=True)
                        print('ZETA %s %s plane%d order%d %s' % (
                            backend, buf, plane, order,
                            hashlib.sha1(f[y0:y1, x0:x1].tobytes()).hexdigest()[:16]))
            continue
        for buf in 'zw':
            for basic in (False, True):
                every = shot(backend, buf, 0, 0, 'always', basic)[..., 1] > 128
                if every.sum() != (x1 - x0) * (y1 - y0) or not every[y0:y1, x0:x1].all():
                    print('FAIL  %s %s: the surface does not cover its rectangle' % (backend, buf))
                    bad += 1
                for test in ('equal', 'lequal', 'both', 'decal'):
                    if limits and (backend, buf, 'basic' if basic else 'comb', test) not in limits:
                        continue
                    lost = [int((every & (shot(backend, buf, p, o, test, basic)[..., 1] <= 128)).sum())
                            for p in range(len(PLANES[buf])) for o in range(6)]
                    key = (backend, buf, 'basic' if basic else 'comb', test)
                    lim = limits.get(key)
                    over = lim is not None and sum(lost) > lim
                    bad += over
                    print('%-5s %-7s %s %-5s %-7s lost %8d of %d x %d%s; by plane %s' % (
                        ('FAIL' if over else 'ok',) + key + (sum(lost), int(every.sum()), len(lost),
                        '' if lim is None else ', at most %d' % lim, ' '.join(str(lost[i:i + 6]) for i in range(0, len(lost), 6)))), flush=True)
    if not ran:
        return 77
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
