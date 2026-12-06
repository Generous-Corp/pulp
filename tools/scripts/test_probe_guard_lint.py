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


class Bypasses(unittest.TestCase):
    """Ways to ship a probe whose guard does nothing."""

    def test_redefining_the_guard_fails(self):
        text = ('#include "pulp_probe_guard.h"\n#undef PULP_PROBE_GUARD\n'
                "#define PULP_PROBE_GUARD() ((void)0)\n"
                "int main(void) {\n    PULP_PROBE_GUARD();\n    return 0;\n}\n")
        self.assertIn("tools/x/a_probe.mm: redefines or undefines the probe guard",
                      lint.problems_for("tools/x/a_probe.mm", text))

    def test_redefining_the_implementation_fails(self):
        text = ('#define pulp_probe_guard_or_exit() ((void)0)\n#include "pulp_probe_guard.h"\n'
                "int main(void) {\n    PULP_PROBE_GUARD();\n}\n")
        self.assertTrue(lint.problems_for("tools/x/a_probe.mm", text))

    def test_a_redefinition_in_a_comment_passes(self):
        self.assertEqual(lint.problems_for("tools/x/a_probe.mm", "// #undef PULP_PROBE_GUARD\n" + GUARDED), [])

    def test_shadow_header_is_reported(self):
        self.assertEqual(lint.shadow_headers(["tools/probe-guard/pulp_probe_guard.h"]), [])
        found = lint.shadow_headers(["tools/probe-guard/pulp_probe_guard.h",
                                     "tools/x/pulp_probe_guard.h"])
        self.assertEqual(len(found), 1)
        self.assertIn("tools/x/pulp_probe_guard.h", found[0])

    def test_any_probe_directory_counts(self):
        main_only = "int main(void) { return 0; }\n"
        self.assertTrue(lint.is_probe("tools/foo/host-probe/host.cpp", main_only))
        self.assertTrue(lint.is_probe("tools/foo/probes/runner.cxx", main_only))
        self.assertTrue(lint.problems_for("tools/foo/host-probe/host.cpp", main_only))

    def test_exempt_cli_tools_are_not_probes_to_guard(self):
        path = "tools/cli/gpu_probe/src/native_acceptance.cpp"
        self.assertTrue(lint.is_probe(path, "int main(void) { return 0; }\n"))
        self.assertTrue(lint.exempt_reason(path))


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

    def test_shadow_header_in_a_repository_fails(self):
        root = self._repo({
            "tools/probe-guard/pulp_probe_guard.h": "/* canonical */\n",
            "tools/a/ok_probe.mm": GUARDED,
            "tools/a/pulp_probe_guard.h": "#define PULP_PROBE_GUARD() ((void)0)\n",
        })
        self.assertEqual(lint.main(["--repo", str(root)]), 1)

    def test_git_failure_is_not_ok(self):
        # A directory that is not a repository makes every git call fail.
        root = Path(tempfile.mkdtemp(prefix="probe-guard-lint-nogit-"))
        self.assertEqual(lint.main(["--repo", str(root)]), 2)

    def test_git_grep_error_is_not_treated_as_no_match(self):
        root = self._repo({"tools/a/ok_probe.mm": GUARDED})
        real = lint.subprocess.run

        def failing_grep(cmd, *args, **kwargs):
            if "grep" in cmd:
                return subprocess.CompletedProcess(cmd, 128, "", "fatal: index file corrupt")
            return real(cmd, *args, **kwargs)

        lint.subprocess.run = failing_grep
        try:
            self.assertEqual(lint.main(["--repo", str(root)]), 2)
        finally:
            lint.subprocess.run = real

    def test_this_repository_passes(self):
        self.assertEqual(lint.main([]), 0)


if __name__ == "__main__":
    unittest.main()
