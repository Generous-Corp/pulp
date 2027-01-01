#!/usr/bin/env python3
"""The iOS host app template typechecks for the systems it supports.

What the host app and the editor do at run time is proved by
test_ios_auv3_vellum_simulator.py.
"""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(sys.platform == "darwin", "needs the Apple SDKs")
class IOSHostAppTemplateTests(unittest.TestCase):
    def test_host_typechecks_for_macos_and_ios(self) -> None:
        for sdk, target in (("macosx", "arm64-apple-macosx12.0"),
                            ("iphonesimulator", "arm64-apple-ios16.4-simulator")):
            with self.subTest(sdk=sdk), tempfile.TemporaryDirectory() as module_cache:
                sdk_path = subprocess.check_output(
                    ["xcrun", "--sdk", sdk, "--show-sdk-path"], text=True, encoding="utf-8").strip()
                result = subprocess.run(
                    ["xcrun", "swiftc", "-typecheck", "-sdk", sdk_path, "-target", target,
                     "-module-cache-path", module_cache,
                     str(ROOT / "templates/ios-auv3/HostApp/ContentView.swift")],
                    text=True, encoding="utf-8", capture_output=True)
                # Source text can appear in diagnostics. Only the exit status decides success.
                self.assertEqual(result.returncode, 0,
                                 f"{sdk} typecheck failed:\n{result.stdout}\n{result.stderr}")

    def test_source_diagnostics_cannot_skip_a_failed_typecheck(self) -> None:
        for diagnostic in ("sandbox_apply: Operation not permitted", "swift-plugin-server: malformed response"):
            with self.subTest(diagnostic=diagnostic):
                failure = subprocess.CompletedProcess(
                    ["swiftc"], 1, "", f"ContentView.swift:1: error: {diagnostic}\nerror: cannot find 'host' in scope")
                with mock.patch.object(subprocess, "check_output", return_value="/sdk"), \
                        mock.patch.object(subprocess, "run", return_value=failure):
                    result = unittest.TestResult()
                    IOSHostAppTemplateTests("test_host_typechecks_for_macos_and_ios").run(result)
                self.assertFalse(result.skipped)
                self.assertEqual(len(result.failures), 2)
                for _, message in result.failures:
                    self.assertIn(diagnostic, message)
                    self.assertIn("cannot find 'host'", message)


if __name__ == "__main__":
    unittest.main()
