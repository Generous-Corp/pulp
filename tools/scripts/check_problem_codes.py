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
IMPLEMENTATION = ROOT / "core" / "runtime" / "src" / "problem.cpp"
CODE_RE = re.compile(r"^[a-z][a-z0-9]*(?:-[a-z0-9]+)*$")
CPP_TABLE_RE = re.compile(
    r"constexpr\s+std::array<ProblemCode,\s*(\d+)>\s+kProblemCodes\{\{(.*?)\}\};",
    re.DOTALL,
)
CPP_ENTRY_RE = re.compile(
    r'\{\s*"(?P<code>(?:\\.|[^"\\])*)"\s*,\s*'
    r'"(?P<sentence>(?:\\.|[^"\\])*)"\s*,\s*'
    r'(?P<retryable>true|false)\s*,\s*'
    r'"(?P<next_action>(?:\\.|[^"\\])*)"\s*\}',
    re.DOTALL,
)


def _decode_cpp_string(value: str) -> str:
    return json.loads(f'"{value}"')


def _read_yaml_rows(path: Path) -> tuple[list[dict[str, object]], list[str]]:
    errors: list[str] = []
    try:
        document = yaml.safe_load(path.read_text(encoding="utf-8"))
    except (OSError, yaml.YAMLError) as exc:
        return [], [f"{path}: cannot read YAML: {exc}"]
    rows = document.get("codes") if isinstance(document, dict) else None
    if not isinstance(rows, list) or not rows:
        return [], [f"{path}: codes must be a non-empty list"]
    for index, row in enumerate(rows):
        where = f"{path}: codes[{index}]"
        if not isinstance(row, dict):
            errors.append(f"{where}: entry must be a mapping")
            continue
        code = row.get("code")
        if not isinstance(code, str) or not CODE_RE.fullmatch(code):
            errors.append(f"{where}: code must be a unique kebab-case string")
        for field in ("sentence", "next_action"):
            if not isinstance(row.get(field), str) or not row[field].strip():
                errors.append(f"{where}: {field} must be non-empty")
        if not isinstance(row.get("retryable"), bool):
            errors.append(f"{where}: retryable must be boolean")
    codes = [row.get("code") for row in rows if isinstance(row, dict)]
    duplicates = {code for code in codes if isinstance(code, str) and codes.count(code) > 1}
    errors.extend(f"{path}: duplicate code {code}" for code in sorted(duplicates))
    return rows, errors


def _read_cpp_rows(path: Path) -> tuple[list[tuple[str, str, bool, str]], list[str]]:
    try:
        source = path.read_text(encoding="utf-8")
    except OSError as exc:
        return [], [f"{path}: cannot read C++ implementation: {exc}"]
    table = CPP_TABLE_RE.search(source)
    if table is None:
        return [], [f"{path}: kProblemCodes table not found"]
    declared, body = int(table.group(1)), table.group(2)
    rows = [
        (
            _decode_cpp_string(match.group("code")),
            _decode_cpp_string(match.group("sentence")),
            match.group("retryable") == "true",
            _decode_cpp_string(match.group("next_action")),
        )
        for match in CPP_ENTRY_RE.finditer(body)
    ]
    if not rows:
        return [], [f"{path}: kProblemCodes table has no parseable entries"]
    if declared != len(rows):
        return [], [
            f"{path}: kProblemCodes declares {declared} entries but {len(rows)} were parsed"
        ]
    return rows, []


def validate_files(registry: Path = REGISTRY, implementation: Path = IMPLEMENTATION) -> list[str]:
    yaml_rows, errors = _read_yaml_rows(registry)
    cpp_rows, cpp_errors = _read_cpp_rows(implementation)
    errors.extend(cpp_errors)
    if errors:
        return errors
    yaml_values = [
        (row["code"], row["sentence"], row["retryable"], row["next_action"])
        for row in yaml_rows
    ]
    if yaml_values != cpp_rows:
        errors.append(
            f"{registry}: YAML and {implementation} kProblemCodes entries differ "
            "in order, code, sentence, retryable, or next_action"
        )
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--registry", type=Path, default=REGISTRY)
    parser.add_argument("--implementation", type=Path, default=IMPLEMENTATION)
    args = parser.parse_args(argv)
    errors = validate_files(args.registry, args.implementation)
    yaml_rows, _ = _read_yaml_rows(args.registry)
    payload = {"ok": not errors, "codes": len(yaml_rows), "errors": errors}
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    elif errors:
        print("problem-code check failed:")
        print("\n".join(f"- {item}" for item in errors))
    else:
        print(f"problem-code check passed: {len(yaml_rows)} codes")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
