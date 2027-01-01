#!/usr/bin/env python3
"""Check or regenerate the player's browser glue from the canonical WAM copy."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path


REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "core/format/src/wasm"
VENDORED = REPO / "packages/pulp-web-player/src/vendor/pulp-wasm"
FILES = ("wam-plugin.js", "wam-processor.js", "wam-runtime.mjs")


def mismatches() -> list[str]:
    errors: list[str] = []
    for name in FILES:
        source = (SOURCE / name).read_bytes()
        vendored = (VENDORED / name).read_bytes()
        if source != vendored:
            offset = next((i for i, pair in enumerate(zip(source, vendored))
                           if pair[0] != pair[1]), min(len(source), len(vendored)))
            expected = f"0x{source[offset]:02x}" if offset < len(source) else "EOF"
            actual = f"0x{vendored[offset]:02x}" if offset < len(vendored) else "EOF"
            errors.append(
                f"{name}: first differing byte at offset {offset} "
                f"(canonical {expected}, vendored {actual}; "
                f"lengths {len(source)} and {len(vendored)} bytes)"
            )
    return errors


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true", help="replace vendored files from the source copy")
    args = parser.parse_args(argv)
    if args.write:
        for name in FILES:
            (VENDORED / name).write_bytes((SOURCE / name).read_bytes())
    errors = mismatches()
    if errors:
        print("browser glue is out of sync; run python3 tools/web/sync_glue.py --write "
              "to restore the canonical bytes", file=sys.stderr)
        for error in errors:
            print(error, file=sys.stderr)
        return 1
    print(f"browser glue in sync ({len(FILES)} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
