#!/usr/bin/env python3
"""Check the Python modules required by the local gates."""

from __future__ import annotations

import importlib
import re
import sys
import os
from pathlib import Path

HERE = Path(__file__).resolve().parent
REQUIREMENTS = Path(os.environ.get("PULP_GATE_PYTHON_REQUIREMENTS", HERE / "gate_python_requirements.txt"))


def modules(path: Path = REQUIREMENTS) -> list[str]:
    result = []
    for line in path.read_text(encoding="utf-8").splitlines():
        item = line.split("#", 1)[0].strip()
        if not item:
            continue
        package = re.split(r"[<>=!~;\[]", item, maxsplit=1)[0].strip()
        result.append("yaml" if package.lower() == "pyyaml" else package.replace("-", "_"))
    return result


def missing(path: Path = REQUIREMENTS) -> list[str]:
    absent = []
    for name in modules(path):
        try:
            importlib.import_module(name)
        except ImportError:
            absent.append(name)
    return absent


def main(argv: list[str]) -> int:
    absent = missing()
    if not absent:
        return 0
    print(
        f"gate Python dependencies missing for {sys.executable}: {', '.join(absent)}. "
        "Fix: tools/scripts/gates.sh --bootstrap origin/main",
        file=sys.stderr,
    )
    return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
