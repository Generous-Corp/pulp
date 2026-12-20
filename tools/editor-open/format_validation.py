#!/usr/bin/env python3
"""Run the repository's installed format validators and emit one verdict JSON."""
from __future__ import annotations
import argparse, json, shutil, subprocess, sys
from pathlib import Path


def check(plugin: Path, auval_id: str | None) -> dict:
    suffix = plugin.suffix.lower()
    if suffix == ".clap":
        tool = shutil.which("clap-validator")
        command = [tool, "validate", str(plugin)] if tool else None
    elif suffix == ".vst3":
        tool = shutil.which("pluginval")
        command = [tool, "--strictness-level", "5", str(plugin)] if tool else None
    elif suffix in {".component", ".audiocomponent"}:
        tool = shutil.which("auval")
        if not auval_id:
            return {"plugin": str(plugin), "tool": "auval", "pass": False, "reason": "--auval-id is required"}
        parts = auval_id.split()
        command = [tool, "-v", *parts] if tool else None
    else:
        return {"plugin": str(plugin), "pass": False, "reason": f"unsupported format: {suffix}"}
    if not command or not command[0]:
        return {"plugin": str(plugin), "tool": command[0] if command else "unknown", "pass": False, "reason": "validator not installed"}
    completed = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
    return {"plugin": str(plugin), "tool": Path(command[0]).name, "command": command,
            "pass": completed.returncode == 0, "exit": completed.returncode,
            "output": (completed.stdout + completed.stderr)[-4000:]}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("plugins", nargs="+", type=Path)
    ap.add_argument("--auval-id", help="auval type and manufacturer, for example aufx Pulp")
    ap.add_argument("--verdict", required=True)
    args = ap.parse_args()
    checks = [check(p, args.auval_id) for p in args.plugins]
    result = {"schema": 1, "kind": "format-validation", "pass": all(c["pass"] for c in checks),
              "checks": checks, "reasons": [f'{c["plugin"]}: {c["reason"]}' for c in checks if not c["pass"] and "reason" in c]}
    Path(args.verdict).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(result, sort_keys=True))
    return 0 if result["pass"] else 1

if __name__ == "__main__":
    raise SystemExit(main())
