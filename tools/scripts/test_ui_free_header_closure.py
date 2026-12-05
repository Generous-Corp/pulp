#!/usr/bin/env python3
"""Tests for ui_free_header_closure.py: the closure comes from the real
preprocessor, so the conditional forms and include spellings a hand-written
scan gets wrong are read as a build reads them, and a check that cannot run
gives no verdict."""

from __future__ import annotations

import os
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import ui_free_header_closure as closure  # noqa: E402

SCRIPT = HERE / "ui_free_header_closure.py"
def find_compiler() -> str | None:
    """PULP_TEST_CXX when it names a compiler that exists, else c++/clang++."""
    named = os.environ.get("PULP_TEST_CXX", "")
    for candidate in (named, "c++", "clang++"):
        if candidate and (shutil.which(candidate) or os.path.isfile(candidate)):
            return candidate
    return None


COMPILER = find_compiler()


def sysroot_flags() -> list[str]:
    if sys.platform != "darwin":
        return []
    try:
        sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True,
                             encoding="utf-8", check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return []
    return [f"--flag=-isysroot", f"--flag={sdk}"] if sdk else []


class ParseTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cmake"), "CMake unavailable")
    def test_system_context_fixture_requires_exact_entries(self) -> None:
        script = HERE.parent.parent / "test/format_legacy_view/check_system_context.cmake"
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "literal[context]"
            root.mkdir()
            system = root / "system.args"
            includes = root / "include.args"
            includes.write_text("\n".join(str(root / name) for name in
                                          ("plain", "lookup-first", "lookup-second")), encoding="utf-8")
            for names, expected in ((("system", "conditional"), 0),
                                    (("system-longer", "conditional"), 1),
                                    (("system", "conditional", "inactive-longer"), 0)):
                with self.subTest(names=names):
                    system.write_text("\n".join(str(root / name) for name in names), encoding="utf-8")
                    result = subprocess.run(["cmake", f"-DSYSTEM_FILE={system}",
                                             f"-DINCLUDE_FILE={includes}", f"-DROOT={root}",
                                             "-P", str(script)], capture_output=True, text=True, encoding="utf-8")
                    self.assertEqual(bool(result.returncode), bool(expected),
                                     result.stdout + result.stderr)

    def test_filesystem_root_preserves_vellum_namespace(self) -> None:
        self.assertEqual(closure.classify("/vellum/view.hpp", [("/", False)]),
                         "vellum/view.hpp")
        self.assertIsNone(closure.classify("/safe/view.hpp", [("/", False)]))

    def test_dependencies_reads_continued_and_escaped_rules(self) -> None:
        rule = "x: /a/shell.hpp \\\n  /a/with\\ space.hpp pulp/view/missing.hpp\n"
        self.assertEqual(closure.dependencies(rule),
                         ["/a/shell.hpp", "/a/with space.hpp", "pulp/view/missing.hpp"])

    def test_dependency_rule_rejects_uncontinued_second_line(self) -> None:
        self.assertIsNone(closure.dependency_rule(
            "x: /a/shell.hpp\n/a/second.hpp\n"))

    def test_classify_by_include_root_and_written_name(self) -> None:
        self.assertEqual(closure.classify("pulp/canvas/c.hpp", []), "pulp/canvas/c.hpp")
        self.assertEqual(closure.classify("vellum/view/v.hpp", []), "vellum/view/v.hpp")
        self.assertIsNone(closure.classify("pulp/format/f.hpp", []))

    def test_search_roots_read_the_verbose_list(self) -> None:
        verbose = ('ignoring nonexistent directory "/nope"\n'
                   '#include "..." search starts here:\n'
                   ' /q\n'
                   '#include <...> search starts here:\n'
                   ' /a/include\n'
                   ' /sdk/System/Library/Frameworks (framework directory)\n'
                   'End of search list.\n')
        self.assertEqual(closure.search_roots(verbose),
                         [("/q", False), ("/a/include", False),
                          ("/sdk/System/Library/Frameworks", True)])

    def test_classify_by_any_search_root_and_framework(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            headers = root / "Headers" / "vellum" / "view.hpp"
            framework = root / "fw" / "Vellum.framework" / "Headers" / "view.hpp"
            versioned = (root / "fw" / "Vellum.framework" / "Versions" / "A" /
                         "Headers" / "view2.hpp")
            plain = root / "Headers" / "pulp" / "format" / "f.hpp"
            for path in (headers, framework, versioned, plain):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("", encoding="utf-8")
            roots = [(str(root / "Headers"), False), (str(root / "fw"), True)]
            self.assertEqual(closure.classify(str(headers), roots), "vellum/view.hpp")
            self.assertEqual(closure.classify(str(framework), roots), "vellum/view.hpp")
            self.assertEqual(closure.classify(str(versioned), roots), "vellum/view2.hpp")
            self.assertIsNone(closure.classify(str(plain), roots))

    def test_classify_checks_lexical_path_before_symlink_target(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exposed = root / "Headers" / "vellum" / "view.hpp"
            target = root / "outside" / "view.hpp"
            target.parent.mkdir(parents=True)
            target.write_text("", encoding="utf-8")
            exposed.parent.mkdir(parents=True)
            exposed.symlink_to(target)
            self.assertEqual(
                closure.classify(str(exposed), [(str(root / "Headers"), False)]),
                "vellum/view.hpp",
            )

    def test_classify_checks_canonical_forbidden_path_outside_search_root(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "outside" / "pulp" / "view" / "view.hpp"
            target.parent.mkdir(parents=True)
            target.write_text("", encoding="utf-8")
            exposed = root / "Headers" / "pulp" / "format" / "alias.hpp"
            exposed.parent.mkdir(parents=True)
            exposed.symlink_to(target)
            self.assertEqual(
                closure.classify(str(exposed), [(str(root / "Headers"), False)]),
                "pulp/view/view.hpp",
            )

    def test_search_roots_rejects_end_before_opening(self) -> None:
        roots, complete = closure._search_roots(
            "End of search list.\n"
            "#include <...> search starts here:\n"
            " /include\n"
            "End of search list.\n"
        )
        self.assertEqual(roots, [("/include", False)])
        self.assertFalse(complete)

    def test_search_roots_requires_the_exact_delimiters(self) -> None:
        for text in (
            "#include <...> search starts here.\n /include\nEnd of search list.\n",
            "#include <...> search starts here:\n /include\nEnd of search list. extra\n",
        ):
            self.assertFalse(closure._search_roots(text)[1], text)
        self.assertTrue(closure._search_roots(
            '#include "..." search starts here:\n /q\n'
            "#include <...> search starts here:\n /include\nEnd of search list.\n")[1])

    def test_search_roots_rejects_unexpected_text_inside_block(self) -> None:
        roots, complete = closure._search_roots(
            "#include <...> search starts here:\n"
            "warning from compiler\n"
            "End of search list.\n")
        self.assertEqual(roots, [])
        self.assertFalse(complete)

    def test_framework_header_without_a_framework_search_root_is_classified(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            direct = root / "Vellum.framework" / "Versions" / "A" / "Headers" / "view.hpp"
            direct.parent.mkdir(parents=True)
            direct.write_text("", encoding="utf-8")
            self.assertEqual(closure.classify(str(direct), []), "vellum/view.hpp")
            flat = root / "Other" / "Vellum.framework" / "PrivateHeaders" / "x.hpp"
            flat.parent.mkdir(parents=True)
            flat.write_text("", encoding="utf-8")
            alias = root / "Alias" / "pulp" / "format" / "alias.hpp"
            alias.parent.mkdir(parents=True)
            alias.symlink_to(flat)
            self.assertEqual(closure.classify(str(alias), []), "vellum/x.hpp")

    def test_external_vellum_headers_and_aliases_are_classified(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            direct = root / "External" / "Headers" / "vellum" / "direct.hpp"
            target = root / "Elsewhere" / "Headers" / "vellum" / "aliased.hpp"
            alias = root / "External" / "Headers" / "pulp" / "format" / "alias.hpp"
            direct.parent.mkdir(parents=True)
            target.parent.mkdir(parents=True)
            alias.parent.mkdir(parents=True)
            direct.write_text("", encoding="utf-8")
            target.write_text("", encoding="utf-8")
            alias.symlink_to(target)
            self.assertEqual(closure.classify(str(direct), []), "vellum/direct.hpp")
            self.assertEqual(closure.classify(str(alias), []), "vellum/aliased.hpp")

    def test_dependency_rule_rejects_trailing_escape(self) -> None:
        self.assertIsNone(closure.dependency_rule("x: /a/valid.hpp " + "\\"))

    def test_dependency_rule_rejects_unindented_continuation_payload(self) -> None:
        self.assertIsNone(closure.dependency_rule("x: /a/valid.hpp \\\n/a/not-a-prerequisite.hpp\n"))


@unittest.skipIf(COMPILER is None, "no C++ compiler on PATH or in PULP_TEST_CXX")
class ClosureTests(unittest.TestCase):
    def tree(self, files: dict[str, str]) -> Path:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        for rel, text in files.items():
            path = root / "include" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        return root

    def run_check(self, root: Path, header: str, compiler: str | None = None,
                  extra: list[str] | None = None):
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--compiler", compiler or COMPILER,
             "--header", str(root / "include" / header),
             "--include-dir", str(root / "include"), *sysroot_flags(), *(extra or [])],
            capture_output=True, text=True, encoding="utf-8", check=False)

    def ui_tree(self, shell: str, extra: dict[str, str] | None = None) -> Path:
        # The macro defaults to 1 as pulp/format/legacy_view.hpp does, so only
        # the check's own -DPULP_FORMAT_LEGACY_VIEW=0 turns the legacy view off.
        files = {
            "pulp/format/shell.hpp": "#ifndef PULP_FORMAT_LEGACY_VIEW\n"
                                     "#define PULP_FORMAT_LEGACY_VIEW 1\n#endif\n" + shell,
            "pulp/view/view.hpp": "#pragma once\n",
            "pulp/canvas/canvas.hpp": "#pragma once\n",
        }
        files.update(extra or {})
        return self.tree(files)

    def test_several_headers_are_isolated_and_each_must_be_clean(self) -> None:
        # Two headers are checked in separate translation units, and a UI
        # include in the second alone fails the run and is named.
        root = self.ui_tree("#pragma once\n", {
            "pulp/format/other.hpp": "#pragma once\n",
            "pulp/format/leaks.hpp": "#pragma once\n#include <pulp/canvas/canvas.hpp>\n",
        })
        second = ["--header", str(root / "include" / "pulp/format/other.hpp")]
        result = self.run_check(root, "pulp/format/shell.hpp", extra=second)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count("no UI header"), 2)
        leaking = ["--header", str(root / "include" / "pulp/format/leaks.hpp")]
        result = self.run_check(root, "pulp/format/shell.hpp", extra=leaking)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)

    def test_each_header_gets_an_isolated_preprocessor_state(self) -> None:
        # The aggregate implementation let the first header's macro suppress
        # the second header's include. Standalone translation units must catch
        # the UI edge even when the headers share an include guard name.
        root = self.ui_tree(
            "#define SHARED_HEADER_GUARD 1\n",
            {"pulp/format/leaks.hpp":
             "#ifndef SHARED_HEADER_GUARD\n"
             "#include <pulp/view/view.hpp>\n"
             "#endif\n"},
        )
        leaking = ["--header", str(root / "include" / "pulp/format/leaks.hpp")]
        result = self.run_check(root, "pulp/format/shell.hpp", extra=leaking)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_header_is_preprocessed_as_an_angle_include(self) -> None:
        root = self.ui_tree(
            "#if __INCLUDE_LEVEL__ == 1\n"
            "#include <pulp/view/view.hpp>\n"
            "#endif\n"
        )
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_a_missing_one_of_several_headers_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        absent = ["--header", str(root / "include" / "pulp/format/absent.hpp")]
        result = self.run_check(root, "pulp/format/shell.hpp", extra=absent)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("absent.hpp", result.stderr)

    def test_legacy_block_is_out_of_the_closure(self) -> None:
        root = self.ui_tree("#if PULP_FORMAT_LEGACY_VIEW\n#include <pulp/view/view.hpp>\n#endif\n")
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_forbidden_include_after_commented_compound_condition(self) -> None:
        # Negative control: the first condition is false (its && clause), so
        # the final #else is reachable. A scan that let the comment swallow
        # "&& defined(NEVER_SET)" read the condition as true and dropped it.
        root = self.ui_tree(
            "#if !PULP_FORMAT_LEGACY_VIEW /* macro 0 */ && defined(NEVER_SET)\n"
            "#include <pulp/format/core.hpp>\n"
            "#else\n"
            "#include <pulp/canvas/canvas.hpp>\n"
            "#endif\n", {"pulp/format/core.hpp": "#pragma once\n"})
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)

    def test_forbidden_include_under_elifndef(self) -> None:
        # Negative control: #elifndef (C++23) after a false legacy branch is
        # taken; a scan that did not know the directive left its include
        # inside the dropped legacy branch.
        root = self.ui_tree(
            "#if PULP_FORMAT_LEGACY_VIEW\n"
            "#include <pulp/view/view.hpp>\n"
            "#elifndef NEVER_SET\n"
            "#include <pulp/canvas/canvas.hpp>\n"
            "#endif\n")
        result = self.run_check(root, "pulp/format/shell.hpp", extra=["--flag=-std=c++23"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)
        self.assertNotIn("pulp/view/view.hpp", result.stderr)

    def test_quoted_local_intermediate_header_is_followed(self) -> None:
        # A quoted include without the pulp/ prefix, resolved beside the
        # including header, that pulls in a view header.
        root = self.ui_tree('#include "detail/helper.hpp"\n', {
            "pulp/format/detail/helper.hpp": "#include <pulp/view/view.hpp>\n",
        })
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_unresolved_include_is_inconclusive_and_named(self) -> None:
        # The graph behind an include the search path cannot resolve was never
        # read, so the check gives no verdict rather than a clean one.
        root = self.tree({"pulp/format/shell.hpp": "#include <pulp/format/not_there.hpp>\n"})
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("pulp/format/not_there.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_ui_header_through_an_isystem_directory_is_caught(self) -> None:
        # A header found through a system include directory is in the closure
        # too (-M, not -MM), and is classified by its path.
        root = self.tree({"pulp/format/shell.hpp": "#include <pulp/view/view.hpp>\n"})
        system = root / "sysinc" / "pulp" / "view"
        system.mkdir(parents=True)
        (system / "view.hpp").write_text("#pragma once\n", encoding="utf-8")
        result = self.run_check(root, "pulp/format/shell.hpp",
                                extra=["--flag=-isystem", f"--flag={root / 'sysinc'}"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_vellum_header_under_a_system_root_named_headers_is_caught(self) -> None:
        # Negative control: the system root is not called include, so only
        # classifying against the compiler's own search list names it.
        root = self.tree({"pulp/format/shell.hpp": "#include <vellum/view.hpp>\n"})
        system = root / "Headers" / "vellum"
        system.mkdir(parents=True)
        (system / "view.hpp").write_text("#pragma once\n", encoding="utf-8")
        result = self.run_check(root, "pulp/format/shell.hpp",
                                extra=["--flag=-isystem", f"--flag={root / 'Headers'}"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("vellum/view.hpp", result.stderr)

    def test_forbidden_include_enabled_by_a_configuration_flag(self) -> None:
        # Negative control: the include is live only with a definition the
        # configuration's flags carry, as CMAKE_CXX_FLAGS would; the check sees
        # it because it preprocesses with those flags.
        shell = "#ifdef PULP_EXTRA_UI\n#include <pulp/view/view.hpp>\n#endif\n"
        root = self.ui_tree(shell)
        self.assertEqual(self.run_check(root, "pulp/format/shell.hpp").returncode, 0)
        result = self.run_check(root, "pulp/format/shell.hpp", extra=["--flag=-DPULP_EXTRA_UI"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_legacy_view_override_comes_after_every_flag(self) -> None:
        # A flag that turns the legacy view on cannot win over the check's own
        # override, so the result is the macro-0 closure.
        root = self.ui_tree("#if PULP_FORMAT_LEGACY_VIEW\n#include <pulp/view/view.hpp>\n#endif\n")
        result = self.run_check(root, "pulp/format/shell.hpp",
                                extra=["--flag=-DPULP_FORMAT_LEGACY_VIEW=1",
                                       "--define=PULP_FORMAT_LEGACY_VIEW=1"])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_nonexistent_absolute_dependency_gives_no_verdict(self) -> None:
        # A dependency result that names a file which does not exist is
        # incomplete: whatever that entry stood for was never read.
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            'for a; do src=$a; done\n'
            f"echo \"x: {header} $src /no/such/dir/pulp_format_ghost.hpp\"\n"
            "printf '#include <...> search starts here:\\n /no/such/dir\\nEnd of search list.\\n' >&2\n",
            encoding="utf-8")
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("unresolved dependencies", result.stderr)
        self.assertIn("/no/such/dir/pulp_format_ghost.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_malformed_dependency_target_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            'for a; do src=$a; done\n'
            f"echo \"wrong-target: {header} $src\"\n"
            "printf '#include <...> search starts here:\\n /include\\nEnd of search list.\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("expected dependency target", result.stderr)

    def test_incomplete_search_list_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            'for a; do src=$a; done\n'
            f"echo \"x: {header} $src\"\n"
            "printf '#include <...> search starts here:\\n /include\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("search list", result.stderr)

    def test_whitespace_search_directory_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            'for a; do src=$a; done\n'
            f'echo "x: {header} $src"\n'
            "printf '#include <...> search starts here:\\n   \\nEnd of search list.\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("search list", result.stderr)

    def test_report_without_the_generated_tu_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            'for a; do src=$a; done\n'
            f"echo 'x: {header}'\n"
            "printf '#include <...> search starts here:\\n /include\\nEnd of search list.\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("header_closure.cpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_report_with_uncontinued_dependency_line_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        header = root / "include" / "pulp" / "format" / "shell.hpp"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            f"echo 'x: {header}'\n"
            "echo '/uncontinued/second.hpp'\n"
            "printf '#include <...> search starts here:\\n /include\\nEnd of search list.\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("expected dependency target", result.stderr)

    def test_system_directory_is_not_also_passed_as_a_plain_include(self) -> None:
        root = self.ui_tree("#pragma once\n")
        include = root / "include"
        header = include / "pulp" / "format" / "shell.hpp"
        argv_log = root / "argv.txt"
        fake = root / "fake-cxx"
        fake.write_text(
            "#!/bin/sh\n"
            f'printf \'%s\\n\' "$@" > "{argv_log}"\n'
            'for a; do src=$a; done\n'
            f"echo \"x: {header} $src\"\n"
            "printf '#include <...> search starts here:\\n /include\\nEnd of search list.\\n' >&2\n",
            encoding="utf-8",
        )
        fake.chmod(0o755)
        result = self.run_check(root, "pulp/format/shell.hpp", str(fake),
                                ["--system-include-dir", str(include)])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        argv = argv_log.read_text(encoding="utf-8").split("\n")
        self.assertIn(f"-isystem{include}", argv)
        self.assertNotIn(f"-I{include}", argv)

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "CMake/Ninja unavailable")
    def test_imported_system_context_matches_real_lookup_order(self) -> None:
        root = self.tree({"pulp/format/shell.hpp": "#include <choice.hpp>\n"})
        for directory, contents in {
            "imported": "#pragma once\n",
            "plain": "#include <pulp/view/view.hpp>\n",
            "explicit": "#pragma once\n",
        }.items():
            path = root / directory
            path.mkdir()
            (path / "choice.hpp").write_text(contents, encoding="utf-8")
        forbidden = root / "plain/pulp/view/view.hpp"
        forbidden.parent.mkdir(parents=True)
        forbidden.write_text("#pragma once\n", encoding="utf-8")
        (root / "probe.cpp").write_text("#include <pulp/format/shell.hpp>\n", encoding="utf-8")
        registration = (HERE.parent.parent / "test/cmake/format_legacy_view_tests.cmake").read_text(encoding="utf-8")
        helper = re.search(r"function\(_pulp_ui_free_system_include_args .*?endfunction\(\)",
                           registration, re.S).group(0)
        (root / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.24)\nproject(context LANGUAGES CXX)\n" + helper + "\n" +
            """add_library(imported INTERFACE IMPORTED)
set_target_properties(imported PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/imported;${CMAKE_SOURCE_DIR}/explicit"
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/explicit")
add_library(ordinary INTERFACE IMPORTED)
set_target_properties(ordinary PROPERTIES SYSTEM FALSE IMPORTED_NO_SYSTEM TRUE
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/imported")
add_library(plain INTERFACE)
target_include_directories(plain INTERFACE "${CMAKE_SOURCE_DIR}/plain")
foreach(probe IN ITEMS system no_system ordinary)
    add_library(probe_${probe} OBJECT probe.cpp)
    target_include_directories(probe_${probe} PRIVATE "${CMAKE_SOURCE_DIR}/include")
    if(probe STREQUAL ordinary)
        target_link_libraries(probe_${probe} PRIVATE ordinary plain)
    else()
        target_link_libraries(probe_${probe} PRIVATE imported plain)
    endif()
    if(probe STREQUAL no_system)
        set_property(TARGET probe_${probe} PROPERTY NO_SYSTEM_FROM_IMPORTED TRUE)
    endif()
    _pulp_ui_free_system_include_args(args probe_${probe})
endforeach()
""", encoding="utf-8")
        build = root / "build"
        configured = subprocess.run(["cmake", "-S", str(root), "-B", str(build),
                                     "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release"],
                                    capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(configured.returncode, 0, configured.stdout + configured.stderr)
        database = str(build / "compile_commands.json")
        for probe, expected in (("system", 1), ("no_system", 0), ("ordinary", 0)):
            with self.subTest(probe=probe):
                includes, systems, _frameworks = closure.compile_include_context(database, f"probe_{probe}", "Release")
                if probe != "ordinary":
                    self.assertIn(str(root / "explicit"), systems)
                self.assertEqual(str(root / "imported") in systems, probe == "system")
                self.assertEqual(str(root / "imported") in includes, probe != "system")
                result = self.run_check(root, "pulp/format/shell.hpp", extra=[
                    "--compile-commands", database, "--compile-target", f"probe_{probe}",
                    "--compile-config", "Release"])
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        # Mutation control: the former property-only reconstruction chooses
        # the harmless imported header first, unlike the real system target.
        old = self.run_check(root, "pulp/format/shell.hpp", extra=[
            "--include-dir-file", str(build / "ui-free-probe_system-include-Release.txt"),
            "--system-include-dir-file", str(build / "ui-free-probe_system-system-Release.txt")])
        self.assertEqual(old.returncode, 0, old.stdout + old.stderr)

    def test_plain_includes_precede_system_regardless_of_option_order(self) -> None:
        root = self.tree({"pulp/format/shell.hpp": "#include <choice.hpp>\n"})
        plain, system = root / "plain", root / "system"
        plain.mkdir()
        system.mkdir()
        (plain / "choice.hpp").write_text("#include <pulp/view/view.hpp>\n", encoding="utf-8")
        (system / "choice.hpp").write_text("#pragma once\n", encoding="utf-8")
        forbidden = plain / "pulp/view/view.hpp"
        forbidden.parent.mkdir(parents=True)
        forbidden.write_text("#pragma once\n", encoding="utf-8")
        # These flags reach the actual compiler in the given order. Both
        # permutations select plain/choice.hpp, not system/choice.hpp.
        for flags in ((f"-isystem{system}", f"-I{plain}"),
                      (f"-I{plain}", f"-isystem{system}")):
            result = self.run_check(root, "pulp/format/shell.hpp",
                                    extra=[f"--flag={flag}" for flag in flags])
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("pulp/view/view.hpp", result.stderr)

    @unittest.skipUnless(sys.platform == "darwin", "Apple framework search semantics")
    def test_compile_context_preserves_framework_search_paths(self) -> None:
        root = self.tree({"pulp/format/shell.hpp": "#include <Neutral/Choice.hpp>\n",
                          "pulp/view/view.hpp": "#pragma once\n"})
        framework = root / "framework search" / "Neutral.framework" / "Headers" / "Choice.hpp"
        framework.parent.mkdir(parents=True)
        database = root / "compile_commands.json"
        for flag in ("-F", "-iframework", "-iframeworkwithsysroot"):
            for joined in ((False,) if flag == "-iframeworkwithsysroot" else (False, True)):
                with self.subTest(flag=flag, joined=joined):
                    search = ("/framework search" if flag == "-iframeworkwithsysroot"
                              else "framework search")
                    flags = [flag + search] if joined else [flag, search]
                    database.write_text(json.dumps([{
                        "directory": str(root),
                        "arguments": [COMPILER, f"-I{root / 'include'}", *flags,
                                      "-o", "CMakeFiles/probe.dir/input.cpp.o", "-c", "input.cpp"],
                    }]), encoding="utf-8")
                    extra = ["--compile-commands", str(database), "--compile-target", "probe"]
                    if flag == "-iframeworkwithsysroot":
                        extra += ["--flag=-isysroot", f"--flag={root}"]
                    framework.write_text("#pragma once\n", encoding="utf-8")
                    clean = self.run_check(root, "pulp/format/shell.hpp", extra=extra)
                    self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
                    framework.write_text("#include <pulp/view/view.hpp>\n", encoding="utf-8")
                    forbidden = self.run_check(root, "pulp/format/shell.hpp", extra=extra)
                    self.assertEqual(forbidden.returncode, 1, forbidden.stdout + forbidden.stderr)
                    self.assertIn("pulp/view/view.hpp", forbidden.stderr)

    @unittest.skipUnless(sys.platform == "darwin", "Apple framework search semantics")
    def test_framework_and_plain_search_order_matches_clang(self) -> None:
        root = self.tree({"pulp/format/shell.hpp": "#include <Neutral/Choice.hpp>\n",
                          "Neutral/Choice.hpp": "#pragma once\n",
                          "pulp/view/view.hpp": "#pragma once\n"})
        framework = root / "frameworks/Neutral.framework/Headers/Choice.hpp"
        framework.parent.mkdir(parents=True)
        framework.write_text("#include <pulp/view/view.hpp>\n", encoding="utf-8")
        source = root / "probe.cpp"
        source.write_text("#include <pulp/format/shell.hpp>\n", encoding="utf-8")
        database = root / "compile_commands.json"
        plain, framework_flag = f"-I{root / 'include'}", f"-F{root / 'frameworks'}"
        for search, expected in (((framework_flag, plain), 1), ((plain, framework_flag), 0)):
            direct = subprocess.run([COMPILER, *search, "-E", "-M", "-x", "c++", str(source)],
                                    capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(direct.returncode, 0, direct.stderr)
            self.assertEqual("pulp/view/view.hpp" in direct.stdout, bool(expected))
            database.write_text(json.dumps([{"directory": str(root), "arguments": [
                COMPILER, *search, "-o", "CMakeFiles/probe.dir/probe.cpp.o", "-c", str(source)]}]),
                encoding="utf-8")
            result = self.run_check(root, "pulp/format/shell.hpp", extra=[
                "--compile-commands", str(database), "--compile-target", "probe"])
            self.assertEqual(result.returncode, expected, result.stdout + result.stderr)

    def test_compile_context_refuses_missing_target_and_mixed_sources(self) -> None:
        root = self.tree({"pulp/format/shell.hpp": "#pragma once\n"})
        database = root / "compile_commands.json"
        entries = [{"directory": str(root), "arguments": ["c++", "-Ione", "-o",
                    "CMakeFiles/probe.dir/a.cpp.o", "-c", "a.cpp"]}]
        database.write_text(json.dumps(entries), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "no compile context"):
            closure.compile_include_context(str(database), "missing", "Release")
        entries.append({"directory": str(root), "arguments": ["c++", "-Itwo", "-o",
                        "CMakeFiles/probe.dir/b.cpp.o", "-c", "b.cpp"]})
        database.write_text(json.dumps(entries), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "source-dependent"):
            closure.compile_include_context(str(database), "probe", "Release")

    def test_missing_header_gives_no_verdict(self) -> None:
        root = self.tree({"pulp/format/other.hpp": "#pragma once\n"})
        result = self.run_check(root, "pulp/format/absent.hpp")
        self.assertEqual(result.returncode, 2)
        self.assertIn("absent.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_missing_compiler_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        result = self.run_check(root, "pulp/format/shell.hpp", "no-such-compiler-xyz")
        self.assertEqual(result.returncode, 2)
        self.assertIn("no-such-compiler-xyz", result.stderr)
        self.assertNotIn("ok:", result.stdout)


if __name__ == "__main__":
    unittest.main()
