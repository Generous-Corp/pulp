#!/usr/bin/env python3
"""A job that runs only on Linux keeps a Linux selector and drops any other.

Run with:
    python3 tools/scripts/test_resolve_runs_on_linux_only.py
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import unittest
from pathlib import Path

SCRIPT = Path(__file__).parent / "resolve_runs_on.py"
WORKFLOW = Path(__file__).resolve().parents[2] / ".github" / "workflows" / "sanitizers.yml"
SETTING = "PULP_SANITIZER_RTSAN_RUNS_ON_JSON"


def resolve(variable: str = "", dispatch: str = "") -> tuple[object, str]:
    env = dict(os.environ, RTSAN_RUNS_ON_JSON=variable, DISPATCH=dispatch,
               GITHUB_EVENT_NAME="workflow_dispatch")
    proc = subprocess.run(
        [sys.executable, str(SCRIPT), "--target-name", "RealtimeSanitizer (Linux x86_64)",
         "--mode", "default", "--explicit-env", "DISPATCH",
         "--override-env", "RTSAN_RUNS_ON_JSON", "--default-label", "ubuntu-24.04",
         "--require-linux", SETTING],
        env=env, capture_output=True, text=True, encoding="utf-8", check=True)
    return json.loads(proc.stdout), proc.stderr


class LinuxOnly(unittest.TestCase):
    def test_a_linux_selector_is_used_without_a_warning(self):
        for raw, want in (('"ubuntu-22.04"', "ubuntu-22.04"),
                          ("ubuntu-24.04-arm", "ubuntu-24.04-arm"),
                          ('["self-hosted","Linux","X64"]', ["self-hosted", "Linux", "X64"]),
                          ('"namespace-profile-linux-x64"', "namespace-profile-linux-x64")):
            with self.subTest(raw=raw):
                self.assertEqual(resolve(variable=raw), (want, ""))

    def test_any_other_selector_falls_back_and_names_the_variable(self):
        for raw in ('"macos-15"', "macos-15", '["self-hosted","macOS"]', '"windows-latest"',
                    '["self-hosted"]', '["self-hosted", 7, "linux"]', '"my-linuxish-runner"',
                    "ubuntu-24.04.", "ubuntu-24.04-unknown", "ubuntu-99.99",
                    "{not json", "[\n"):
            with self.subTest(raw=raw):
                selector, err = resolve(variable=raw)
                self.assertEqual(selector, "ubuntu-24.04")
                self.assertIn("::warning::", err)
                self.assertIn(SETTING, err)

    def test_a_wrong_dispatch_input_is_named_as_the_input(self):
        selector, err = resolve(variable='"ubuntu-22.04"', dispatch='"macos-15"')
        self.assertEqual(selector, "ubuntu-24.04")
        self.assertIn("workflow_dispatch runner selector input", err)

    def test_nothing_set_is_the_default(self):
        self.assertEqual(resolve(), ("ubuntu-24.04", ""))

    def assert_linux_resolver_call(self, text: str) -> None:
        lines = re.sub(r"\\[ \t]*\n[ \t]*", " ", text).splitlines()
        commands = [" ".join(re.split(r"(?<!\S)#", line, maxsplit=1)[0].split())
                    for line in lines]
        self.assertIn(
            'rtsan=$(resolve "RealtimeSanitizer (Linux x86_64)" '
            'EXPLICIT_RTSAN_RUNNER_SELECTOR_JSON RTSAN_RUNS_ON_JSON '
            'ubuntu-24.04 "" PULP_SANITIZER_RTSAN_RUNS_ON_JSON)',
            commands,
        )
        self.assertTrue(any(
            line.startswith("python3 tools/scripts/resolve_runs_on.py ")
            and line.endswith(' ${6:+--require-linux "$6"}')
            for line in commands
        ))

    def test_the_sanitizer_workflow_asks_for_linux(self):
        self.assert_linux_resolver_call(WORKFLOW.read_text(encoding="utf-8"))

    def test_a_commented_resolver_call_does_not_count(self):
        text = WORKFLOW.read_text(encoding="utf-8")
        for executable in ('rtsan=$(resolve', '${6:+--require-linux "$6"}'):
            with self.subTest(executable=executable):
                commented = text.replace(executable, "# " + executable)
                self.assertNotEqual(text, commented)
                with self.assertRaises(AssertionError):
                    self.assert_linux_resolver_call(commented)


if __name__ == "__main__":
    unittest.main()
