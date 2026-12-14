#!/usr/bin/env python3
"""pick_yaml_python.sh prefers an interpreter that imports yaml and never fails."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "pick_yaml_python.sh"


def fake(directory: Path, name: str, has_yaml: bool, old: bool = False) -> str:
    """A shell stand-in for python: it fails the way the real one would for the
    command text it is given (no yaml module; a version check against 3.11)."""
    path = directory / name
    lines = ["#!/bin/sh", 'code="$2"']
    if not has_yaml:
        lines.append('case "$code" in *yaml*) exit 1;; esac')
    if old:
        lines.append('case "$code" in *"(3, 11)"*) exit 1;; esac')
    lines.append("exit 0")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    path.chmod(0o755)
    return str(path)


def pick(candidates: list[str]) -> str:
    env = dict(os.environ, PULP_PYTHON_CANDIDATES=" ".join(candidates))
    done = subprocess.run(
        ["/bin/bash", "-c", f'source "{SCRIPT}"; pulp_pick_yaml_python'],
        capture_output=True, text=True, encoding="utf-8", env=env, check=True,
    )
    return done.stdout.strip()


class PickYamlPython(unittest.TestCase):
    def test_a_yaml_less_interpreter_listed_first_is_skipped(self):
        with tempfile.TemporaryDirectory() as tmp:
            bare = fake(Path(tmp), "bare", False)
            good = fake(Path(tmp), "good", True)
            self.assertEqual(pick([bare, good]), good)

    def test_an_interpreter_below_python_3_11_is_skipped_even_with_yaml(self):
        with tempfile.TemporaryDirectory() as tmp:
            old = fake(Path(tmp), "old", True, old=True)
            good = fake(Path(tmp), "good", True)
            self.assertEqual(pick([old, good]), good)

    def test_the_first_interpreter_is_kept_when_it_has_yaml(self):
        with tempfile.TemporaryDirectory() as tmp:
            one = fake(Path(tmp), "one", True)
            two = fake(Path(tmp), "two", True)
            self.assertEqual(pick([one, two]), one)

    def test_no_interpreter_with_yaml_falls_back_to_the_first_usable_one(self):
        with tempfile.TemporaryDirectory() as tmp:
            bare = fake(Path(tmp), "bare", False)
            other = fake(Path(tmp), "other", False)
            self.assertEqual(pick([str(Path(tmp) / "missing"), bare, other]), bare)

    def test_nothing_usable_prints_python3(self):
        self.assertEqual(pick(["/nonexistent/python3"]), "python3")

    def test_gates_and_the_hook_use_it_only_when_python_is_unset(self):
        gates = (HERE / "gates.sh").read_text(encoding="utf-8")
        hook = (HERE.parents[1] / ".githooks" / "pre-push").read_text(encoding="utf-8")
        self.assertIn('[ -z "${PYTHON:-}" ] && [ -f "$ROOT/tools/scripts/pick_yaml_python.sh" ]', gates)
        self.assertIn("pulp_pick_yaml_python", gates)
        self.assertIn("pulp_pick_yaml_python", hook)


if __name__ == "__main__":
    unittest.main()
