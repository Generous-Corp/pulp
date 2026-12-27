#!/usr/bin/env python3
"""Test the copy-first AAX PACE-signing workflow with fake macOS tools."""

from pathlib import Path
import os
import stat
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/sign_aax.sh"


class SignAaxTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.input = self.root / "Input.aaxplugin"
        (self.input / "Contents/MacOS").mkdir(parents=True)
        (self.input / "Contents/Frameworks/Helper.framework").mkdir(parents=True)
        (self.input / "Contents/MacOS/plugin").touch()
        (self.input / "Contents/MacOS/lib.dylib").touch()
        (self.input / "Contents/Frameworks/Helper.framework/Helper").touch()
        self.log = self.root / "calls.log"
        self._tool("codesign", 'printf "codesign %s\\n" "$*" >> "$CALLS"\n')
        self._tool("security", 'case "$1" in\n  find-identity) echo "  1) ABC \"Developer ID Application: Test\"";;\n  find-generic-password) echo "CUSTOMER-SECRET";;\nesac\n')
        self.wraptool = self.root / "wraptool"
        self.wraptool.write_text(
            "#!/bin/bash\nprintf 'wraptool %s\\n' \"$*\" >> \"$CALLS\"\n"
            "if [[ \"$1\" == verify ]]; then echo 'The binary was signed, but not wrapped.'; fi\n",
            encoding="utf-8",
        )
        self.wraptool.chmod(self.wraptool.stat().st_mode | stat.S_IXUSR)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _tool(self, name: str, body: str) -> None:
        path = self.bin / name
        path.write_text(f"#!/bin/bash\nset -e\n{body}", encoding="utf-8")
        path.chmod(path.stat().st_mode | stat.S_IXUSR)

    def run_sign(self, *extra: str, output: Path | None = None) -> subprocess.CompletedProcess[str]:
        output = output or self.root / "Output.aaxplugin"
        return subprocess.run(
            [str(SCRIPT), str(self.input), str(output), "--company", "Test Company", *extra],
            env={**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}",
                 "PULP_AAX_WRAPTOOL": str(self.wraptool), "CALLS": str(self.log)},
            text=True, encoding="utf-8", capture_output=True, check=False,
        )

    def test_success_signs_nested_code_then_outer_and_hides_number(self) -> None:
        result = self.run_sign()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "Output.aaxplugin").is_dir())
        output = result.stdout + result.stderr
        self.assertNotIn("CUSTOMER-SECRET", output)
        calls = self.log.read_text(encoding="utf-8").splitlines()
        sign_index = next(i for i, line in enumerate(calls) if "wraptool sign" in line)
        verify_index = next(i for i, line in enumerate(calls) if "wraptool verify" in line)
        self.assertLess(sign_index, verify_index)
        self.assertLess(calls.index(next(line for line in calls if "lib.dylib" in line)),
                        calls.index(next(line for line in calls if line.endswith("/Input.aaxplugin"))))

    def test_failures_leave_no_output_and_do_not_wrap_after_codesign_failure(self) -> None:
        self._tool("codesign", 'printf "codesign %s\\n" "$*" >> "$CALLS"\nexit 1\n')
        output = self.root / "Failed.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())
        self.assertNotIn("wraptool", self.log.read_text(encoding="utf-8"))

    def test_verify_failure_leaves_no_output(self) -> None:
        self.wraptool.write_text("#!/bin/bash\nexit 1\n", encoding="utf-8")
        self.wraptool.chmod(self.wraptool.stat().st_mode | stat.S_IXUSR)
        output = self.root / "Failed.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())

    def test_missing_customer_number_is_noninteractive_and_leaves_no_output(self) -> None:
        self._tool("security", 'exit 1\n')
        output = self.root / "Missing.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())
        self.assertNotIn("CUSTOMER-SECRET", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
