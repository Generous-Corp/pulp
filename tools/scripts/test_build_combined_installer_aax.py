#!/usr/bin/env python3
"""Exercise the optional Fusion branch of the combined installer."""

from __future__ import annotations

import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/build_combined_installer.sh"


def aax_functions() -> str:
    text = SCRIPT.read_text(encoding="utf-8")
    match = re.search(
        r"verify_presigned_aax\(\) \{.*?\n\nplugin_dir\(\)", text, re.DOTALL
    )
    if not match:
        raise AssertionError("could not locate the AAX verification functions")
    return match.group(0).removesuffix("\n\nplugin_dir()")


class CombinedInstallerAaxTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tempdir = tempfile.TemporaryDirectory()
        self.root = Path(self.tempdir.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.bundle = self.root / "Example.aaxplugin"
        self.bundle.mkdir()
        self.validator = self.root / "validator.py"
        self.validator.write_text("", encoding="utf-8")
        self._write_command("codesign", "exit 0\n")
        self.wraptool = self.root / "wraptool"
        self._write_command("wraptool", 'echo "wraptool invoked" >&2\nexit 1\n', path=self.wraptool)
        self._write_command(
            "xattr",
            """\
target=${@: -1}
printf '%s\n' "$*" >> "$XATTR_LOG"
find "$target" -name .xattr-marker -delete
""",
        )

    def tearDown(self) -> None:
        self.tempdir.cleanup()

    def _write_command(self, name: str, body: str, *, path: Path | None = None) -> Path:
        command = path or self.bin / name
        command.write_text(f"#!/bin/bash\nset -e\n{body}", encoding="utf-8")
        command.chmod(command.stat().st_mode | stat.S_IXUSR)
        return command

    def _run_verify(self, allow: bool) -> subprocess.CompletedProcess[str]:
        harness = f"""#!/bin/bash
set -euo pipefail
VALIDATOR={self.validator}
ALLOW_UNVERIFIED_AAX_WRAP={1 if allow else 0}
{aax_functions()}
verify_presigned_aax "$1"
"""
        return subprocess.run(
            ["bash", "-c", harness, "verify", str(self.bundle)],
            env={
                **os.environ,
                "PATH": f"{self.bin}:{self.wraptool.parent}:{os.environ['PATH']}",
                "PULP_AAX_WRAPTOOL": str(self.wraptool),
            },
            text=True,
            encoding="utf-8",
            capture_output=True,
            check=False,
        )

    def test_failed_wraptool_verify_is_hard_failure_by_default(self) -> None:
        result = self._run_verify(False)
        self.assertEqual(result.returncode, 2)
        self.assertIn("fails wraptool verify", result.stderr)
        self.assertIn("wraptool invoked", result.stderr)

    def test_explicit_flag_does_not_run_wraptool(self) -> None:
        result = self._run_verify(True)
        self.assertEqual(result.returncode, 0)
        self.assertNotIn("wraptool invoked", result.stderr)
        self.assertIn("PACE wrap unverified", result.stderr)
        self.assertIn("--allow-unverified-aax-wrap", result.stderr)

    def test_xattrs_are_removed_from_source_and_staged_payload(self) -> None:
        source = self.bundle / ".xattr-marker"
        staged = self.root / "staged" / self.bundle.name
        staged.mkdir(parents=True)
        staged_marker = staged / ".xattr-marker"
        source.touch()
        staged_marker.touch()
        harness = f"""#!/bin/bash
set -euo pipefail
{aax_functions()}
clear_bundle_xattrs "$1"
clear_bundle_xattrs "$2"
"""
        log = self.root / "xattr.log"
        result = subprocess.run(
            ["bash", "-c", harness, "xattrs", str(self.bundle), str(staged)],
            env={**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}", "XATTR_LOG": str(log)},
            text=True,
            encoding="utf-8",
            capture_output=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(source.exists())
        self.assertFalse(staged_marker.exists())
        self.assertEqual(
            log.read_text(encoding="utf-8").splitlines(),
            ["-rc " + str(self.bundle), "-rc " + str(staged)],
        )

    def test_packaging_uses_cleanup_for_source_and_staged_payload(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('clear_bundle_xattrs "$p"', text)
        self.assertIn('clear_bundle_xattrs "$plugin_root"', text)


if __name__ == "__main__":
    unittest.main()
