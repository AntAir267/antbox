#!/usr/bin/env python3
"""Copy what the scenes take from an nxdk_pgraph_tests checkout into tools/hw_goldens/pgraph_tests.

    import_pgraph.py PATH/nxdk_pgraph_tests

abaire/nxdk_pgraph_tests is MIT (its LICENSE is copied beside the files). Taken: the vertex-shader
sources the ported scenes assemble (vsh.py) and the table of exceptional-value records the
"Vertex shader exceptional" suites draw (src/tests/vertex_shader_exceptional_value_tests_generated.cpp,
itself generated from a hardware log), as JSON. Run it again to follow an upstream change; the
commit it was taken at is in tests/hw_goldens/PROVENANCE.md.
"""
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, 'pgraph_tests')

SHADERS = [
    'passthrough.vsh',                     # pbkitplusplus's, the same text (see PROVENANCE)
    'vertex_shader_rounding_add.vsh', 'vertex_shader_rounding_dp4.vsh',
    'vertex_shader_rounding_dp4_sum3.vsh', 'vertex_shader_rounding_dp4_sum_ab.vsh',
    'vertex_shader_rounding_dp4_sum_ac.vsh', 'vertex_shader_rounding_mad.vsh',
    'vertex_shader_rounding_mad_exact_product.vsh', 'vertex_shader_rounding_mul.vsh',
    'vertex_shader_mac_independence_tests.vsh', 'projection_vertex_shader_no_lighting.vsh',
    'fog_infinite_fogc_test.vsh',
]


def parse_exceptional(path):
    src = open(path).read()
    shaders = dict(re.findall(r'static const uint32_t (k\w+Shader)\[\] = \{\s*#include "([^"]+)\.vshinc"', src))
    records = {}
    for name, body in re.findall(r'static constexpr VshExcRecord (k\w+)\[\] = \{(.*?)\n\};', src, re.S):
        rows = []
        for m in re.finditer(r'\{"((?:[^"\\]|\\.)*)", \{([^}]*)\}, \{([^}]*)\}, \{([^}]*)\}, (\d+), (0x[0-9A-Fa-f]+)\}',
                             body):
            vec = lambda s: [int(v, 0) for v in s.split(',')]
            rows.append({'label': m.group(1), 'a': vec(m.group(2)), 'b': vec(m.group(3)),
                         'c': vec(m.group(4)), 'lane': int(m.group(5)), 'hw': int(m.group(6), 0)})
        records[name] = rows
    arl = {}
    for name, body in re.findall(r'static constexpr VshExcArlRecord (k\w+)\[\] = \{(.*?)\n\};', src, re.S):
        arl[name] = [{'label': m.group(1), 'a': [int(v, 0) for v in m.group(2).split(',')],
                      'reads_zero': m.group(3) == 'true', 'index': int(m.group(4))}
                     for m in re.finditer(r'\{"([^"]*)", \{([^}]*)\}, (true|false), (\d+)\}', body)]
    suites = {}
    for suite, body in re.findall(r'static constexpr VshExcTestCase k(\w+)Tests\[\] = \{(.*?)\n\};', src, re.S):
        suites[suite] = [{'name': m.group(1), 'shader': shaders[m.group(2)], 'records': records[m.group(3)]}
                         for m in re.finditer(r'\{"(\w+)", "[^"]*", (k\w+), sizeof\(\w+\), (k\w+),', body)]
    for suite, body in re.findall(r'static constexpr VshExcArlTestCase k(\w+)ArlTests\[\] = \{(.*?)\n\};', src, re.S):
        for m in re.finditer(r'\{"(\w+)", (k\w+),', body):
            suites.setdefault(suite, []).append({'name': m.group(1), 'arl': arl[m.group(2)]})
    return suites, sorted(set(shaders.values()))


def main(argv):
    if len(argv) != 2:
        sys.exit(__doc__)
    root = argv[1]
    os.makedirs(os.path.join(OUT, 'shaders', 'vertex_shader_exceptional'), exist_ok=True)
    shutil.copy(os.path.join(root, 'LICENSE'), os.path.join(OUT, 'LICENSE'))
    suites, exc_shaders = parse_exceptional(
        os.path.join(root, 'src', 'tests', 'vertex_shader_exceptional_value_tests_generated.cpp'))
    exc_shaders += ['vertex_shader_exceptional/' + n for n in ('ref', 'mac_sge', 'arl', 'color')]
    for rel in SHADERS + [s + '.vsh' if not s.endswith('.vsh') else s for s in exc_shaders]:
        shutil.copy(os.path.join(root, 'src', 'shaders', rel), os.path.join(OUT, 'shaders', rel))
    with open(os.path.join(OUT, 'vsh_exceptional.json'), 'w') as f:
        json.dump(suites, f, indent=0, sort_keys=True)
        f.write('\n')
    print('%d suites, %d tests' % (len(suites), sum(len(v) for v in suites.values())))


if __name__ == '__main__':
    main(sys.argv)
