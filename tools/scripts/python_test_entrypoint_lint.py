#!/usr/bin/env python3
"""Ensure Python test entrypoints are the final top-level statement."""

from __future__ import annotations

import argparse
import ast
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def is_test_file(path: str) -> bool:
    name = Path(path).name
    return name.startswith("test_") or name.endswith("_test.py")


def _entrypoint_nodes(tree: ast.Module) -> list[ast.If]:
    nodes: list[ast.If] = []
    for node in tree.body:
        if not isinstance(node, ast.If):
            continue
        test = node.test
        if not isinstance(test, ast.Compare) or len(test.ops) != 1:
            continue
        if not isinstance(test.left, ast.Name) or test.left.id != "__name__":
            continue
        if not isinstance(test.ops[0], ast.Eq) or len(test.comparators) != 1:
            continue
        value = test.comparators[0]
        if isinstance(value, ast.Constant) and value.value == "__main__":
            nodes.append(node)
    return nodes


def entrypoint_nodes(source: str, filename: str = "<source>") -> list[ast.If]:
    return _entrypoint_nodes(ast.parse(source, filename=filename))


def violations(source: str, filename: str = "<source>") -> list[str]:
    tree = ast.parse(source, filename=filename)
    entrypoints = _entrypoint_nodes(tree)
    if not entrypoints:
        return []
    last = tree.body[-1] if tree.body else None
    return [
        f"{filename}:{node.lineno}: __main__ entrypoint must be the last top-level statement"
        for node in entrypoints
        if node is not last
    ]


def tracked_test_files(root: Path) -> list[str]:
    result = subprocess.run(
        ["git", "-C", str(root), "ls-files", "--", "*.py"],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    return [path for path in result.stdout.splitlines() if is_test_file(path)]


def scan(root: Path = ROOT) -> list[str]:
    findings: list[str] = []
    for relative in tracked_test_files(root):
        path = root / relative
        findings.extend(violations(path.read_text(encoding="utf-8"), relative))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    findings = scan(args.root)
    if findings:
        print("\n".join(findings), file=sys.stderr)
        return 1
    print("python test entrypoint lint: clean")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
