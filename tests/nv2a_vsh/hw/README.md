# NV2A vertex-shader results measured on a real Xbox

`expectations.json` is copied unmodified from abaire/nv2a_vsh_cpu
(https://github.com/abaire/nv2a_vsh_cpu, commit d0005c7,
`test/exceptional_values/expectations.json`), released into the public domain
under the Unlicense. Its 1309 records were measured on Xbox hardware by the
`VSH Exceptional *` tests of abaire/nxdk_low_level_nv2a_tests (Unlicense,
revision c5e9319 per the file's `source` field): op, input bits, component,
and the hardware's output bits (or, for ARL, the constant register read).

`gen_expectations.py` turns it into `expectations.h`, the table
`../nv2a_vsh_hw_test.c` runs through the interpreter:

    python3 tests/nv2a_vsh/hw/gen_expectations.py
