#!/usr/bin/env python3
"""The iOS host app template typechecks for the systems it supports.

What the host app and the editor do at run time is proved by
test_ios_auv3_vellum_simulator.py.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("xcrun"), "needs Xcode")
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
                if ("sandbox_apply: Operation not permitted" in result.stderr
                        or ("swift-plugin-server" in result.stderr and "malformed response" in result.stderr)):
                    self.skipTest(f"{sdk}: the Swift macro server is unavailable in this sandbox")
                self.assertEqual(result.returncode, 0,
                                 f"{sdk} typecheck failed:\n{result.stdout}\n{result.stderr}")


if __name__ == "__main__":
    unittest.main()
