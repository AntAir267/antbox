"""
CLI entry point for the function identification tool.

Usage:
    py -3 -m tools.func_id "Burnout 3 Takedown/default.xbe" [-v]
    py -3 -m tools.func_id path/to/default.xbe --functions path/to/functions.json -v
    py -3 -m tools.func_id default.xbe --xdk-sigs          (seed with XDK names, xdk_seeds.py)
    py -3 -m tools.func_id default.xbe --xdk-names xdk.json
    py -3 -m tools.func_id default.xbe --rw-sigs            (seed with RenderWare names, tools/rw)
    py -3 -m tools.func_id default.xbe --rw-names rw.json   (a saved tools.rw scan --json)
"""

import argparse
import sys

from .identify import run


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Identify RenderWare, CRT, and game functions in an Xbox XBE"
    )
    parser.add_argument(
        "xbe_path",
        help="Path to default.xbe"
    )
    parser.add_argument(
        "--functions",
        help="Path to functions.json (default: tools/disasm/output/functions.json)"
    )
    parser.add_argument(
        "--strings",
        help="Path to strings.json (default: tools/disasm/output/strings.json)"
    )
    parser.add_argument(
        "--xrefs",
        help="Path to xrefs.json (default: tools/disasm/output/xrefs.json)"
    )
    parser.add_argument(
        "--output", "-o",
        help="Output directory (default: tools/func_id/output)"
    )
    parser.add_argument(
        "--verbose", "-v",
        action="store_true",
        help="Print detailed progress"
    )
    parser.add_argument(
        "--xdk-sigs",
        action="store_true",
        help="Seed with the XDK library names the signature tables and OOVPAs "
             "find in the XBE (tools/xdk; the disassembler's --xdk-sigs pass), "
             "before any stage of our own"
    )
    parser.add_argument(
        "--xdk-build", type=int, default=None,
        help="With --xdk-sigs: use this build's tables instead of the image's own"
    )
    parser.add_argument(
        "--xdk-names", metavar="JSON",
        help="Seed with saved XDK names instead: tools.xdk.match --json or "
             "tools.xdk.oovpa_match --json output, or a {\"0xVA\": \"name\"} map"
    )
    parser.add_argument(
        "--xdk-min-confidence", choices=("high", "medium", "low"), default="high",
        help="Lowest matcher confidence taken as a seed (default high: whole-body "
             "byte matches and .XTLID)"
    )

    parser.add_argument(
        "--rw-sigs", action="store_true",
        help="Seed with the RenderWare names the RW catalogue finds (tools/rw scan; "
             "category rw_named), at --xdk-min-confidence or better"
    )
    parser.add_argument(
        "--rw-names", metavar="JSON",
        help="Seed with a saved tools.rw scan --json instead"
    )

    args = parser.parse_args(argv)

    try:
        # Derive address ranges from the XBE being analyzed so classification
        # is per-title, not tied to the reference fallback layout.
        from . import config
        config.configure_from_xbe(args.xbe_path)

        from . import xdk_seeds
        xdk_names = None
        floor = xdk_seeds.LEVELS[args.xdk_min_confidence]
        if args.xdk_names:
            xdk_names = xdk_seeds.load(args.xdk_names, floor)
        elif args.xdk_sigs:
            with open(args.xbe_path, "rb") as f:
                xdk_names = xdk_seeds.run_matcher(f.read(), args.xdk_build, floor)

        rw_names = None
        if args.rw_names:
            rw_names = xdk_seeds.load(args.rw_names, floor)
        elif args.rw_sigs:
            rw_names = xdk_seeds.run_rw(args.xbe_path, floor)
        if rw_names:
            # XDK names win where both name an address
            merged = dict(rw_names)
            merged.update(xdk_names or {})
            xdk_names = merged

        summary = run(
            xbe_path=args.xbe_path,
            functions_path=args.functions,
            strings_path=args.strings,
            xrefs_path=args.xrefs,
            output_dir=args.output,
            verbose=args.verbose,
            xdk_names=xdk_names,
        )
    except FileNotFoundError as e:
        print(f"Error: {e}", file=sys.stderr)
        sys.exit(1)
    except Exception as e:
        print(f"Error: {e}", file=sys.stderr)
        raise


if __name__ == "__main__":
    main()
