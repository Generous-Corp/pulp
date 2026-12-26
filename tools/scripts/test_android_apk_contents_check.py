#!/usr/bin/env python3
"""The APK check must work without `unzip`, which windows-latest does not have.

With `unzip` missing, the step said libpulp.so was not in the APK although it
had never read the APK. Each test runs the step's own script with a PATH that
holds only the programs it may use.
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile

import yaml

WORKFLOWS = pathlib.Path(__file__).resolve().parents[2] / ".github/workflows"
STEP = "Verify APK contains libpulp.so"
APK = "android/app/build/outputs/apk/debug/app-debug.apk"


def step_scripts() -> dict[str, str]:
    scripts = {}
    for name in ("android.yml", "cross-platform-check.yml"):
        workflow = yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))
        for job in workflow["jobs"].values():
            for step in job.get("steps", []):
                if step.get("name") == STEP:
                    scripts[name] = step["run"]
    return scripts


@unittest.skipIf(os.name == "nt", "builds its PATH from symlinks")
class ApkContentsCheck(unittest.TestCase):
    def run_step(self, script: str, members) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            programs = root / "bin"
            programs.mkdir()
            for program in ("cat", "grep"):
                (programs / program).symlink_to(shutil.which(program))
            (programs / "python3").symlink_to(sys.executable)
            apk = root / APK
            apk.parent.mkdir(parents=True)
            if members is None:
                apk.write_text("not an archive", encoding="utf-8")
            else:
                with zipfile.ZipFile(apk, "w") as archive:
                    for member in members:
                        archive.writestr(member, "x")
            # GitHub's own command line for `shell: bash`.
            return subprocess.run(
                [shutil.which("bash"), "--noprofile", "--norc", "-eo", "pipefail", "-c", script],
                cwd=root, env={"PATH": str(programs), "RUNNER_TEMP": temp},
                capture_output=True, text=True, encoding="utf-8")

    def test_both_workflows_have_the_step(self):
        self.assertEqual(set(step_scripts()), {"android.yml", "cross-platform-check.yml"})

    def test_library_present(self):
        for name, script in step_scripts().items():
            with self.subTest(name):
                done = self.run_step(script, ["lib/arm64-v8a/libpulp.so"])
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_library_missing(self):
        for name, script in step_scripts().items():
            with self.subTest(name):
                done = self.run_step(script, ["classes.dex"])
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("NOT found", done.stdout)

    def test_unreadable_apk_is_not_reported_as_a_missing_library(self):
        for name, script in step_scripts().items():
            with self.subTest(name):
                done = self.run_step(script, None)
                self.assertNotEqual(done.returncode, 0)
                self.assertNotIn("NOT found", done.stdout)


if __name__ == "__main__":
    unittest.main()
