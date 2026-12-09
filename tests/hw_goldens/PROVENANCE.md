# Hardware goldens: where they come from

`golden/` holds 13 frames copied unchanged from
[abaire/nxdk_pgraph_tests_golden_results](https://github.com/abaire/nxdk_pgraph_tests_golden_results)
at commit 5325854dcbaa9b251dc53a28433c7f6e08d76bdc (fetched 2026-12-01), `results/<Suite>/<name>.png`, same paths here.
Licence: CC0 1.0 Universal (the repository's LICENSE); captured by abaire on XBOX 1.0 hardware.

Only the frames are taken. The program that drew them (abaire/nxdk_pgraph_tests) has no licence:
it is not fetched, read or copied. The scenes that reproduce these frames
(tools/hw_goldens/scenes.py) are AntBox's own, written from the file names and the pixels of the
frames, with the NV2A semantics they rely on checked in xemu (cited in scenes.py).

Copy only the goldens a scene uses; keep the set small.
