#!/usr/bin/env python3
"""Tests for probe_guard_lint.py."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import probe_guard_lint as lint  # noqa: E402

GUARDED = '#include "pulp_probe_guard.h"\nint main(int argc, char** argv) {\n    PULP_PROBE_GUARD();\n    return 0;\n}\n'
UNGUARDED = "#include <stdio.h>\nint main(int argc, char** argv) {\n    return 0;\n}\n"
LIBRARY = "#include <stdio.h>\nint probe_helper(void) { return 0; }\n"


class Classification(unittest.TestCase):
    def test_probe_by_name_or_directory(self):
        self.assertTrue(lint.is_probe("tools/x/dlprobe2.mm", UNGUARDED))
        self.assertTrue(lint.is_probe("tools/editor-open/new_tool.mm", UNGUARDED))
        self.assertTrue(lint.is_probe("tools/audio/host-probe/au_thing.cpp", UNGUARDED))

    def test_not_a_probe(self):
        self.assertFalse(lint.is_probe("tools/x/probe_cache.cpp", LIBRARY))  # no main()
        self.assertFalse(lint.is_probe("tools/cli/main.cpp", UNGUARDED))  # not a probe name
        self.assertFalse(lint.is_probe("test/my_probe.cpp", UNGUARDED))  # outside tools/
        self.assertFalse(lint.is_probe("tools/x/probe.py", UNGUARDED))  # not a C family source


class Problems(unittest.TestCase):
    def test_unguarded_probe_is_reported(self):
        found = lint.problems_for("tools/x/dlprobe2.mm", UNGUARDED)
        self.assertEqual(len(found), 2, found)

    def test_guard_before_main_does_not_count(self):
        text = '#include "pulp_probe_guard.h"\nstatic void f(void) { PULP_PROBE_GUARD(); }\nint main(void) { return 0; }\n'
        found = lint.problems_for("tools/x/dlprobe2.c", text)
        self.assertEqual(found, ["tools/x/dlprobe2.c: PULP_PROBE_GUARD(); is not the first statement of main()"])

    def test_guarded_probe_passes(self):
        self.assertEqual(lint.problems_for("tools/x/dlprobe2.mm", GUARDED), [])

    def test_exempt_directory_passes_with_reason(self):
        path = "tools/validation/sdk-smoke/unit_delay_probe.cpp"
        self.assertEqual(lint.problems_for(path, UNGUARDED), [])
        self.assertTrue(lint.exempt_reason(path))


class FirstStatement(unittest.TestCase):
    """The guard must be the first executable statement of main()."""

    PATH = "tools/x/a_probe.mm"
    HEAD = '#include "pulp_probe_guard.h"\n'

    def _problems(self, body: str) -> list[str]:
        return lint.problems_for(self.PATH, self.HEAD + body)

    def test_guard_named_in_a_line_comment_fails(self):
        self.assertTrue(self._problems("int main(void) {\n    // PULP_PROBE_GUARD();\n    return 0;\n}\n"))

    def test_guard_named_in_a_block_comment_fails(self):
        self.assertTrue(self._problems("int main(void) { /* PULP_PROBE_GUARD(); */ return 0; }\n"))

    def test_guard_named_in_a_string_fails(self):
        self.assertTrue(self._problems('int main(void) {\n    puts("PULP_PROBE_GUARD();");\n}\n'))

    def test_side_effect_before_the_guard_fails(self):
        self.assertTrue(self._problems("int main(void) {\n    open_volume();\n    PULP_PROBE_GUARD();\n}\n"))

    def test_include_only_in_a_comment_fails(self):
        text = '// #include "pulp_probe_guard.h"\nint main(void) { PULP_PROBE_GUARD(); }\n'
        self.assertEqual(lint.problems_for(self.PATH, text),
                         [f'{self.PATH}: does not include "pulp_probe_guard.h"'])

    def test_guard_first_passes_with_comments_and_objc_blocks(self):
        self.assertEqual(self._problems("int main(int argc, char** argv) {\n    // guard first\n    PULP_PROBE_GUARD();\n}\n"), [])
        self.assertEqual(self._problems("int main(int argc, char** argv) { PULP_PROBE_GUARD(); @autoreleasepool { return 0; } }\n"), [])

    def test_scan_root_covers_the_whole_tools_tree(self):
        # The recorded script input and the scanned tree are the same root.
        self.assertEqual(lint.SCAN_ROOT, "tools")
        self.assertTrue(lint.is_probe("tools/clap_param_probe.c", "int main(void) { return 0; }\n"))
        self.assertTrue(lint.is_probe("tools/testing/cursor-proof/hover_probe.m", "int main(void) { return 0; }\n"))


class DebuggerLaunch(unittest.TestCase):
    """Scripts must not launch a program under lldb or xctrace --launch."""

    def test_launch_forms_are_flagged(self):
        for line in (
            "timeout 180 lldb -b -o run -- ./probe --plugin x",
            "lldb -- \"$PROBE\"",
            "xcrun xctrace record --template 'Time Profiler' --launch -- ./probe",
            'subprocess.run(["lldb", "-b", "--", probe])',
            'cmd = ["xcrun", "xctrace", "record", "--launch", "--", probe]',
        ):
            self.assertTrue(lint.launch_problems("tools/x/run.sh", line + "\n"), line)

    def test_attach_forms_without_a_devtools_check_are_flagged(self):
        # Attaching asks for Developer Tools authorization with Developer Mode off.
        for line in (
            "lldb -p \"$PID\"",
            "lldb --attach-pid 123",
            "xcrun xctrace record --template 'Time Profiler' --attach \"$PID\"",
            'subprocess.run(["lldb", "-p", str(pid)])',
            'cmd = ["xcrun", "xctrace", "record", "--attach", str(pid)]',
        ):
            self.assertTrue(lint.launch_problems("tools/x/run.sh", line + "\n"), line)

    def test_attach_after_a_devtools_check_passes(self):
        shell = ('DevToolsSecurity -status | grep -q enabled || exit 3\n'
                 'xcrun xctrace record --attach "$PID"\n'
                 'lldb -p "$PID"\n')
        self.assertEqual(lint.launch_problems("tools/x/profile.sh", shell), [])
        python = ('if "enabled" not in subprocess.run(["DevToolsSecurity", "-status"], '
                  'capture_output=True, text=True).stdout:\n    sys.exit(3)\n'
                  'subprocess.run(["xcrun", "xctrace", "record", "--attach", str(pid)])\n')
        self.assertEqual(lint.launch_problems("tools/x/profile.py", python), [])

    def test_a_devtools_check_does_not_allow_launching(self):
        text = 'DevToolsSecurity -status | grep -q enabled || exit 3\nlldb -- ./probe\n'
        self.assertTrue(lint.launch_problems("tools/x/run.sh", text))

    def test_unrelated_mentions_pass(self):
        for line in (
            'debugger = debugger_command or "lldb"',
            'which_fn("lldb")',
            "xcrun xctrace list devices",
            "footprint -p \"$PID\"",
        ):
            self.assertEqual(lint.launch_problems("tools/x/run.sh", line + "\n"), [], line)

    def test_only_scripts_under_tools_and_test_are_scanned(self):
        line = "lldb -- ./probe\n"
        self.assertEqual(lint.launch_problems("docs/guide.md", line), [])
        self.assertEqual(lint.launch_problems(".agents/skills/x/SKILL.md", line), [])
        self.assertTrue(lint.launch_problems("test/cmake/run_probe.cmake", line))

    def test_repository_with_a_launching_script_fails(self):
        root = Repository._repo(self, {
            "tools/a/ok_probe.mm": GUARDED,
            "tools/b/profile.sh": "xcrun xctrace record --launch -- ./probe\n",
        })
        self.assertEqual(lint.main(["--repo", str(root)]), 1)


class Repository(unittest.TestCase):
    def _repo(self, files: dict[str, str]) -> Path:
        root = Path(tempfile.mkdtemp(prefix="probe-guard-lint-"))
        subprocess.run(["git", "init", "-q", str(root)], check=True)
        for rel, text in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
        return root

    def test_new_unguarded_probe_fails(self):
        root = self._repo({"tools/a/ok_probe.mm": GUARDED, "tools/b/dlprobe2.mm": UNGUARDED})
        self.assertEqual(lint.main(["--repo", str(root)]), 1)

    def test_all_guarded_passes(self):
        root = self._repo({"tools/a/ok_probe.mm": GUARDED})
        self.assertEqual(lint.main(["--repo", str(root)]), 0)

    def test_no_probes_is_not_ok(self):
        root = self._repo({"tools/cli/main.cpp": UNGUARDED})
        self.assertEqual(lint.main(["--repo", str(root)]), 2)

    def test_self_responsible_override_is_flagged(self):
        root = self._repo({
            "tools/a/ok_probe.mm": GUARDED,
            "tools/b/run.sh": "PULP_PROBE_ALLOW_SELF_RESPONSIBLE=1 ./probe\n",
        })
        self.assertEqual(lint.main(["--repo", str(root)]), 1)

    def test_this_repository_passes(self):
        self.assertEqual(lint.main([]), 0)


if __name__ == "__main__":
    unittest.main()
