#!/usr/bin/env python3
"""Small deterministic and budget-failure checks for size_report.py."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "size_report.py"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(SCRIPT), *args], text=True,
                          capture_output=True, check=False, encoding="utf-8")


with tempfile.TemporaryDirectory() as td:
    root = Path(td) / "build"
    root.mkdir()
    (root / "plugin.wasm").write_bytes(b"wasm-payload")
    (root / "wam-processor.js").write_text("export const x = 1;\n", encoding="utf-8")
    report = Path(td) / "report.json"
    result = run(str(root), "--output", str(report))
    assert result.returncode == 0, result.stderr
    data = json.loads(report.read_text(encoding="utf-8"))
    assert data["root"] == "."
    assert [a["path"] for a in data["artifacts"]] == ["plugin.wasm", "wam-processor.js"]
    assert all(a["rawBytes"] > 0 and a["gzipBytes"] > 0 for a in data["artifacts"])

    budget = Path(td) / "budget.json"
    budget.write_text(json.dumps({"schemaVersion": 1,
                                  "defaults": {"rawBytes": 1, "gzipBytes": 1},
                                  "artifacts": {}}), encoding="utf-8")
    result = run(str(root), "--budget", str(budget), "--check")
    assert result.returncode == 1
    assert "size budget exceeded" in result.stderr

print("size_report.py checks passed")
