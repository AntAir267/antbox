# xbox_nv2a — the frozen D3D11 push-buffer path

What is left here is the old reference-title path that translated captured
NV2A push buffers to D3D8/D3D11 calls:

| File | Purpose |
|------|---------|
| `nv2a_pgraph_d3d11.c/.h` | Kelvin methods to D3D8/D3D11 draws (frozen: kept compiling, no new work) |
| `nv2a_pb_replay.c` | replays the reference title's captured menu push buffers through it |
| `nv2a_kelvin_methods.h` | the Kelvin method offsets those two read (AntBox's own, checked against nxdk) |
| `menu_pb_*.h`, `menu_pushbuffer_data.h`, `font_atlas_data.h` | the captured data |
| `qemu_shim.h` | small host-type shim, still included by the APU code |

Nothing in the live runtime calls into this library. The NV2A as games see
it (PFIFO, PGRAPH, PTIMER, the push-buffer executor and the Vulkan renderer)
is in `src/kernel/nv2a_*` and `src/d3d/nv2a_pb_*`.

The xemu-derived register handlers (`nv2a_core.c`), state (`nv2a_state.h`)
and register file (`nv2a_regs.h`), LGPL, were removed on 2026-12-09 together
with the two files that only served them (`nv2a_mmio_hook.c/.h`, an MMIO
trap into that core, and `nv2a_pb_test.c`, a push-buffer generator that
dispatched into it). None of them was reachable.
