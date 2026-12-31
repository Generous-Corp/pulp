#!/usr/bin/env python3
"""Check that every registered problem code has an actionable next step."""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = ROOT / "docs" / "status" / "problem-codes.yaml"
CODE_RE = re.compile(r"^[a-z][a-z0-9]*(?:-[a-z0-9]+)*$")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    errors: list[str] = []
    try:
        document = yaml.safe_load(REGISTRY.read_text(encoding="utf-8"))
    except (OSError, yaml.YAMLError) as exc:
        errors.append(f"{REGISTRY}: cannot read YAML: {exc}")
        document = {}
    rows = document.get("codes") if isinstance(document, dict) else None
    if not isinstance(rows, list) or not rows:
        errors.append(f"{REGISTRY}: codes must be a non-empty list")
        rows = []
    seen: set[str] = set()
    for index, row in enumerate(rows):
        where = f"{REGISTRY}: codes[{index}]"
        if not isinstance(row, dict):
            errors.append(f"{where}: entry must be a mapping")
            continue
        code = row.get("code")
        if not isinstance(code, str) or not CODE_RE.fullmatch(code):
            errors.append(f"{where}: code must be a unique kebab-case string")
        elif code in seen:
            errors.append(f"{where}: duplicate code {code}")
        else:
            seen.add(code)
        for field in ("sentence", "next_action"):
            if not isinstance(row.get(field), str) or not row[field].strip():
                errors.append(f"{where}: {field} must be non-empty")
        if not isinstance(row.get("retryable"), bool):
            errors.append(f"{where}: retryable must be boolean")
    payload = {"ok": not errors, "codes": len(rows), "errors": errors}
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    elif errors:
        print("problem-code check failed:")
        print("\n".join(f"- {item}" for item in errors))
    else:
        print(f"problem-code check passed: {len(rows)} codes")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
