#!/usr/bin/env python3
"""Fail if C++ sources use standard-library facilities Apple libc++ withholds.

Apple's libc++ ships ``std::jthread`` and ``std::stop_token`` only behind
``-fexperimental-library``, which Pulp does not pass. A use compiles on Linux
and Windows and then breaks every macOS build (sanitizer lanes included) with
"no member named 'jthread' in namespace 'std'". Use ``std::thread`` with a
joining scope guard and a ``std::atomic<bool>`` stop flag instead.

Scope: tracked C/C++/Objective-C++ sources under core/, test/, tools/,
examples/, apple/, inspect/ and ship/. Comments and string literals are
ignored, so prose that names the facility does not trip it. CMake-embedded
fixtures are out of scope.

Usage: stdlib_portability_check.py [--selftest] [root]
"""

from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path

SCAN_DIRS = ("core", "test", "tools", "examples", "apple", "inspect", "ship")
SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".hpp", ".h", ".hh", ".mm", ".inl")

BANNED = re.compile(r"\bstd\s*::\s*(?:jthread|stop_token|stop_source|stop_callback|nostopstate)\b"
                    r"|#\s*include\s*<stop_token>")

_STRIP = re.compile(
    r"(?<![0-9A-Za-z_])(?:u8|u|U|L)?R\"(?P<delim>[^()\\\s]{0,16})\(.*?\)(?P=delim)\""
    r"|//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\\n])*\"|(?<![0-9A-Za-z_])'(?:\\.|[^'\\\n])*'", re.S)


def _blank(match: re.Match) -> str:
    # Replace comments and literals with spaces, keeping newlines so reported
    # line numbers stay exact.
    return re.sub(r"[^\n]", " ", match.group(0))


_SPLICE = re.compile(r"\\\r?\n")


def scan_text(text: str) -> list[tuple[int, str]]:
    # C++ translation phase 2 deletes every backslash-newline pair before
    # comments and tokens are recognised, so a spelling split by one
    # (``std\<newline>::\<newline>jthread``) is still the banned spelling, and
    # a ``//`` comment that ends in a backslash continues onto the next line.
    # Splice first, remembering where each removed newline sat so reported
    # line numbers stay physical.
    pieces = []
    removed_at = []
    length = 0
    last = 0
    for found in _SPLICE.finditer(text):
        piece = text[last:found.start()]
        pieces.append(piece)
        length += len(piece)
        removed_at.append(length)
        last = found.end()
    pieces.append(text[last:])
    joined = "".join(pieces)
    # Comments and literals are blanked next, so a spelling split by a comment
    # or by whitespace (even across lines) is matched on the remaining text.
    stripped = _STRIP.sub(_blank, joined)
    hits = []
    for found in BANNED.finditer(stripped):
        line = stripped.count("\n", 0, found.start()) + 1
        line += sum(1 for offset in removed_at if offset <= found.start())
        hits.append((line, re.sub(r"\s+", "", found.group(0))))
    return hits


def tracked_sources(root: Path) -> list[Path]:
    try:
        out = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", *SCAN_DIRS],
                             capture_output=True, check=True).stdout.decode()
        names = [n for n in out.split("\0") if n]
    except (OSError, subprocess.CalledProcessError):
        # Source export without a git directory: walk the scan roots instead.
        # Symlinks are kept even when dangling so scan_tree reports them
        # rather than the walk dropping them.
        names = [str(p.relative_to(root)) for d in SCAN_DIRS if (root / d).is_dir()
                 for p in (root / d).rglob("*") if p.is_file() or p.is_symlink()]
    return [root / n for n in names if n.endswith(SOURCE_SUFFIXES)]


def scan_tree(root: Path) -> list[str]:
    failures = []
    for path in tracked_sources(root):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as err:
            # Fail closed: a source that cannot be read was not checked.
            failures.append(f"{path.relative_to(root)}: unreadable, not checked ({err.strerror or err})")
            continue
        for number, token in scan_text(text):
            failures.append(f"{path.relative_to(root)}:{number}: {token}")
    return failures


class SelfTest(unittest.TestCase):
    def test_flags_each_banned_spelling(self):
        for snippet in ("std::jthread t;", "void f(std::stop_token s);",
                        "std::stop_source src;", "#include <stop_token>",
                        "#  include <stop_token>"):
            with self.subTest(snippet=snippet):
                self.assertTrue(scan_text(snippet), snippet)

    def test_ignores_comments_strings_and_safe_twin(self):
        for snippet in ("// std::jthread is unavailable", "/* std::stop_token */",
                        'auto s = "std::jthread";', "std::thread t;",
                        "FrameReaderStopToken stop_token;", "my::jthread j;"):
            with self.subTest(snippet=snippet):
                self.assertEqual(scan_text(snippet), [], snippet)

    def test_flags_stop_callback_and_nostopstate(self):
        for snippet in ("std::stop_callback cb(tok, fn);", "auto s = std::nostopstate;"):
            with self.subTest(snippet=snippet):
                self.assertTrue(scan_text(snippet), snippet)

    def test_raw_strings_are_ignored_even_with_embedded_quotes(self):
        raw = 'auto s = R"x(say "hi" std::jthread )x"; std::thread t;'
        self.assertEqual(scan_text(raw), [])
        multi = 'auto s = R"(\n"quoted"\nstd::jthread\n)";\nstd::jthread real;\n'
        self.assertEqual(scan_text(multi), [(5, "std::jthread")])
        self.assertEqual(scan_text('auto s = u8R"(a " std::stop_token)";'), [])

    def test_spaced_and_commented_spellings_are_flagged(self):
        for snippet in ("std :: jthread t;", "std /*c*/ :: /*c*/ jthread t;",
                        "std::\n    jthread t;", "std // c\n :: stop_token s;",
                        "std\\\n::\\\njthread t;", "#include <stop_\\\ntoken>",
                        "::std::jthread t;", "std\t::\tstop_source s;"):
            with self.subTest(snippet=snippet):
                self.assertEqual(len(scan_text(snippet)), 1, snippet)
        self.assertEqual(scan_text("std::\n  jthread t;")[0][0], 1)

    def test_other_namespaces_do_not_match(self):
        for snippet in ("mystd::jthread t;", "my_std::stop_token s;",
                        "std::thread t;", "std :: thread t;"):
            with self.subTest(snippet=snippet):
                self.assertEqual(scan_text(snippet), [], snippet)

    def test_digit_separators_do_not_hide_later_code(self):
        # 1'000 is a digit separator, not the start of a char literal.
        self.assertTrue(scan_text("int n = 1'000; std::jthread t; int m = 2'000;"))

    def test_reports_exact_line_after_block_comment(self):
        text = "/* a\nb */\nstd::jthread t;\n"
        self.assertEqual(scan_text(text), [(3, "std::jthread")])

    def test_line_splices_are_removed_before_comments_and_tokens(self):
        # A spelling split by backslash-newline (LF or CRLF) is the banned one,
        # at the physical line where it starts.
        for newline in ("\n", "\r\n"):
            with self.subTest(newline=repr(newline)):
                text = f"int a;{newline}std\\{newline}::\\{newline}jthread t;{newline}"
                self.assertEqual(scan_text(text), [(2, "std::jthread")])
        self.assertEqual(scan_text("#include <stop_\\\ntoken>\n"), [(1, "#include<stop_token>")])
        # A ``//`` comment ending in a backslash swallows the next line, so a
        # name there is prose; the same name after it is still code.
        self.assertEqual(scan_text("// note \\\nstd::jthread t;\nstd::jthread u;\n"),
                         [(3, "std::jthread")])
        # A splice inside a block comment opener still opens the comment.
        self.assertEqual(scan_text("/\\\n* std::jthread *\\\n/\nint x;\n"), [])

    def test_tree_scan_sees_tracked_source_and_skips_cmake(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "test").mkdir()
            (root / "test" / "bad.cpp").write_text("std::jthread t;\n", encoding="utf-8")
            (root / "test" / "fixture.cmake").write_text("std::jthread t;\n", encoding="utf-8")
            (root / "test" / "ok.cpp").write_text("std::thread t;\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
            self.assertEqual(scan_tree(root), ["test/bad.cpp:1: std::jthread"])

    def test_cmake_generated_consumer_sources_are_clean(self):
        # Test fixtures write C++ consumers from CMake bracket arguments, which
        # the tree scan does not read as C++ (it skips .cmake files because
        # their # comments are not C++ comments). The bracket bodies are C++.
        root = Path(__file__).resolve().parents[2]
        listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "test/cmake"],
                                capture_output=True, check=True).stdout.decode()
        cmake_files = [n for n in listed.split("\0") if n.endswith(".cmake")]
        self.assertTrue(cmake_files)
        bracket = re.compile(r"\[(=*)\[(.*?)\]\1\]", re.S)
        bodies = 0
        offenders = []
        for name in cmake_files:
            text = (root / name).read_text(encoding="utf-8", errors="replace")
            for found in bracket.finditer(text):
                bodies += 1
                start = text.count("\n", 0, found.start(2))
                offenders += [f"{name}:{start + line}: {token}"
                              for line, token in scan_text(found.group(2))]
        self.assertGreater(bodies, 0)
        self.assertEqual(offenders, [])

    def test_cmake_bracket_scan_would_see_the_banned_spelling(self):
        bracket = re.compile(r"\[(=*)\[(.*?)\]\1\]", re.S)
        text = 'file(WRITE "x.cpp" [=[\nstd::jthread t;\n]=])\n'
        found = bracket.search(text)
        self.assertEqual(scan_text(found.group(2)), [(2, "std::jthread")])

    def _tree(self, setup, after_add=None):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "test").mkdir()
            setup(root)
            subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
            if after_add:
                after_add(root)
            return scan_tree(root)

    def test_dangling_symlink_fails_closed(self):
        def setup(root):
            (root / "test" / "link.cpp").symlink_to(root / "test" / "missing.cpp")
        failures = self._tree(setup)
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("test/link.cpp", failures[0])
        self.assertIn("unreadable", failures[0])

    def test_unreadable_file_fails_closed(self):
        import os
        if os.name == "nt" or os.geteuid() == 0:
            self.skipTest("permission bits are not enforced here")
        def setup(root):
            f = root / "test" / "locked.cpp"
            f.write_text("std::thread t;\n", encoding="utf-8")
        failures = self._tree(setup, lambda root: (root / "test" / "locked.cpp").chmod(0))
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("test/locked.cpp", failures[0])

    def test_main_exits_nonzero_on_unreadable_and_bad_args(self):
        import tempfile, io, contextlib
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "test").mkdir()
            (root / "test" / "link.cpp").symlink_to(root / "nowhere.cpp")
            subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
            with contextlib.redirect_stdout(io.StringIO()) as out, \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(main([str(root)]), 1)
            self.assertIn("test/link.cpp", out.getvalue())
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(main(["--bogus"]), 2)
                self.assertEqual(main(["--selftest", "--bogus"]), 2)
                self.assertEqual(main([str(root / "absent")]), 2)


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        if argv != ["--selftest"]:
            extra = next((arg for arg in argv if arg != "--selftest"), "")
            print(f"unexpected argument with --selftest: {extra}", file=sys.stderr)
            return 2
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(SelfTest)
        return 0 if unittest.TextTestRunner(verbosity=1).run(suite).wasSuccessful() else 1
    unknown = [a for a in argv if a.startswith("-")]
    if unknown:
        print(f"unknown option: {unknown[0]}", file=sys.stderr)
        return 2
    if len(argv) > 1:
        print(f"unexpected argument: {argv[1]}", file=sys.stderr)
        return 2
    args = list(argv)
    root = Path(args[0]) if args else Path(__file__).resolve().parents[2]
    if not root.is_dir():
        print(f"{root}: not a directory, nothing checked", file=sys.stderr)
        return 2
    if not tracked_sources(root):
        print(f"{root}: no C++ sources found under {', '.join(SCAN_DIRS)}; nothing checked",
              file=sys.stderr)
        return 2
    failures = scan_tree(root)
    for line in failures:
        print(line)
    if failures:
        print("std::jthread / <stop_token> are unavailable in Apple libc++; "
              "use std::thread with a joining guard and a std::atomic<bool> stop flag.",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
