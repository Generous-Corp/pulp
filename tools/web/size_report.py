#!/usr/bin/env python3
"""Measure browser Wasm and glue artifacts and enforce a JSON budget.

The report is deterministic and needs only the Python standard library. An
artifact is any ``.wasm`` file or a web glue module named ``wam-*.js`` or
``wam-*.mjs`` below the supplied build root. ``--check`` compares each measured
artifact with the matching budget entry (or the default limits) and exits 1 on
an overage.
"""

from __future__ import annotations

import argparse
import gzip
import json
import sys
from pathlib import Path


GLUE_NAMES = {"wam-dsp.js", "wam-processor.js", "wam-runtime.mjs", "wclap-processor.js"}


def is_artifact(path: Path) -> bool:
    return path.suffix == ".wasm" or path.name in GLUE_NAMES


def measure(path: Path, root: Path) -> dict[str, int | str]:
    data = path.read_bytes()
    return {
        "path": path.relative_to(root).as_posix(),
        "rawBytes": len(data),
        "gzipBytes": len(gzip.compress(data, mtime=0)),
    }


def report(root: Path) -> dict:
    artifacts = [measure(path, root) for path in sorted(root.rglob("*"))
                 if path.is_file() and is_artifact(path)]
    # Keep the JSON portable between checkouts; artifact paths are already
    # relative to the supplied root.
    return {"schemaVersion": 1, "root": ".", "artifacts": artifacts}


def check_budget(result: dict, budget: dict) -> list[str]:
    errors: list[str] = []
    defaults = budget.get("defaults", {})
    entries = budget.get("artifacts", {})
    for artifact in result["artifacts"]:
        limits = {**defaults, **entries.get(artifact["path"], {})}
        for field in ("rawBytes", "gzipBytes"):
            limit = limits.get(field)
            if limit is not None and artifact[field] > limit:
                errors.append(f"{artifact['path']}: {field} {artifact[field]} > budget {limit}")
    return errors


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="built web directory to inspect")
    parser.add_argument("--output", type=Path, help="write the measured report JSON")
    parser.add_argument("--budget", type=Path, help="budget JSON used by --check")
    parser.add_argument("--check", action="store_true", help="fail if any artifact exceeds its budget")
    args = parser.parse_args(argv)
    root = args.root.resolve()
    if not root.is_dir():
        parser.error(f"root is not a directory: {root}")
    result = report(root)
    encoded = json.dumps(result, indent=2, sort_keys=True) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(encoded, encoding="utf-8")
    else:
        print(encoded, end="")
    if args.check:
        if not args.budget:
            parser.error("--check requires --budget")
        budget = json.loads(args.budget.read_text(encoding="utf-8"))
        errors = check_budget(result, budget)
        if errors:
            for error in errors:
                print(f"size budget exceeded: {error}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
