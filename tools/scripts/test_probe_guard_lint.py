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
        self.assertEqual(found, ["tools/x/dlprobe2.c: main() does not call PULP_PROBE_GUARD()"])

    def test_guarded_probe_passes(self):
        self.assertEqual(lint.problems_for("tools/x/dlprobe2.mm", GUARDED), [])

    def test_exempt_directory_passes_with_reason(self):
        path = "tools/validation/sdk-smoke/unit_delay_probe.cpp"
        self.assertEqual(lint.problems_for(path, UNGUARDED), [])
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

    def test_this_repository_passes(self):
        self.assertEqual(lint.main([]), 0)


if __name__ == "__main__":
    unittest.main()
