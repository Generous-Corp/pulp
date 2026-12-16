#!/usr/bin/env python3
"""Tests for toolchain_guard.py."""

from __future__ import annotations

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("toolchain_guard", HERE / "toolchain_guard.py")
guard = importlib.util.module_from_spec(spec)
assert spec.loader is not None
spec.loader.exec_module(guard)


def findings(text: str) -> list[tuple[int, str, str]]:
    with tempfile.NamedTemporaryFile("w", suffix=".md", delete=False) as handle:
        handle.write(text)
        path = Path(handle.name)
    try:
        return guard.scan_file(path)
    finally:
        path.unlink()


class ToolchainGuardTest(unittest.TestCase):
    def test_absolute_homebrew_path(self):
        self.assertEqual(len(findings("Run /opt/homebrew/bin/python3\n")), 1)

    def test_absolute_path_with_an_at_sign_component(self):
        # Homebrew's versioned formulae, such as llvm@21, carry an '@'.
        self.assertEqual(len(findings("-DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm@21/bin/clang\n")), 1)
        self.assertEqual(len(findings("Run ~/.local/opt/node@22/bin/node\n")), 1)
        # A path built from a variable is not an absolute path.
        self.assertEqual(findings('-DCMAKE_C_COMPILER="$LLVM_PREFIX/bin/clang"\n'), [])

    def test_an_unreadable_surface_is_an_error_not_a_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # A directory cannot be read as text.
            with self.assertRaises(OSError):
                guard.scan_file(root)
            broken = root / "broken.md"
            broken.symlink_to(root / "missing.md")
            self.assertEqual(guard.main(["toolchain_guard.py", str(broken)]), 2)
            unreadable = root / "unreadable.md"
            unreadable.write_text("Run /usr/local/bin/cmake\n", encoding="utf-8")
            unreadable.chmod(0)
            try:
                if os.access(unreadable, os.R_OK):
                    self.skipTest("the file stays readable (running as root)")
                self.assertEqual(guard.main(["toolchain_guard.py", str(unreadable)]), 2)
            finally:
                unreadable.chmod(0o600)

    def test_absolute_usr_path(self):
        self.assertEqual(len(findings("Run /usr/local/bin/cmake\n")), 1)

    def test_system_python_path_is_rejected(self):
        self.assertEqual(findings("Run /usr/bin/python3\n")[0][2], "banned-path")

    def test_cargo_home_path(self):
        self.assertEqual(len(findings("Run ~/.cargo/bin/cargo\n")), 1)

    def test_nvm_path(self):
        self.assertEqual(len(findings("Run /Users/alice/.nvm/versions/node/v22.1.0/bin/node\n")), 1)

    def test_versioned_interpreter(self):
        self.assertEqual(len(findings("Run python3.12\n")), 1)

    def test_skip_requires_reason(self):
        self.assertEqual(findings("Run /usr/bin/python3 toolchain-guard: skip\n")[0][2], "skip-without-reason")

    def test_skip_with_reason_waives_one_line(self):
        self.assertEqual(findings("Run /usr/bin/python3 toolchain-guard: skip bootstrap compatibility\n"), [])

    def test_default_targets_are_instruction_docs(self):
        targets = guard.iter_default_targets()
        self.assertTrue(targets)
        for path in targets:
            rel = path.relative_to(guard.REPO_ROOT)
            self.assertTrue(rel.name in {"CLAUDE.md", "AGENTS.md"} or rel.parts[:2] == (".agents", "skills"), rel)
            self.assertEqual(path.suffix, ".md")

    def test_clean_file(self):
        self.assertEqual(findings("Run mise exec -- python3\n"), [])


if __name__ == "__main__":
    unittest.main()
