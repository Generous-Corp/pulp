#!/usr/bin/env python3
"""Tests for gate_common.py — the shared substrate used by
version_bump_check, compat_sync_check, and skill_sync_check.

This is the single source of truth for glob translation and git
trailer collection across the three gate scripts. The gate-specific
tests cover end-to-end behavior; these tests pin the substrate's
contract so a regression here surfaces with a focused diagnostic
instead of an unrelated gate test failing.
"""

from __future__ import annotations

import pathlib
import re
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
import gate_common as gc  # noqa: E402


class GlobToRegexTests(unittest.TestCase):
    """Pin the post-#554 slash-boundary semantics that the version-bump
    incident exposed."""

    def test_single_star_within_segment(self) -> None:
        self.assertTrue(gc.glob_match("a/b.cpp", "a/*.cpp"))
        self.assertFalse(gc.glob_match("a/sub/b.cpp", "a/*.cpp"))

    def test_question_mark_single_char(self) -> None:
        self.assertTrue(gc.glob_match("a/b.cpp", "a/?.cpp"))
        self.assertFalse(gc.glob_match("a/bb.cpp", "a/?.cpp"))

    def test_double_star_spans_zero_segments(self) -> None:
        # The bug fixed in #554 — trailing ** must match the zero-segment case.
        self.assertTrue(gc.glob_match("a", "a/**"))
        self.assertTrue(gc.glob_match("a/b/c.cpp", "a/**"))

    def test_double_star_middle_segment_does_not_collapse_boundary(self) -> None:
        # The exact regression that motivated the fix: tools/cli/**/*.cpp
        # must NOT match tools/clicmd.cpp because '**' collapsing to zero
        # segments should still preserve the surrounding '/'.
        self.assertFalse(gc.glob_match("tools/clicmd.cpp", "tools/cli/**/*.cpp"))
        self.assertTrue(gc.glob_match("tools/cli/cmd_doctor.cpp", "tools/cli/**/*.cpp"))
        self.assertTrue(gc.glob_match("tools/cli/sub/cmd_doctor.cpp", "tools/cli/**/*.cpp"))

    def test_leading_double_star(self) -> None:
        self.assertTrue(gc.glob_match("a/b.cpp", "**/*.cpp"))
        self.assertTrue(gc.glob_match("b.cpp", "**/*.cpp"))

    def test_bare_double_star_matches_everything(self) -> None:
        self.assertTrue(gc.glob_match("a/b/c.txt", "**"))
        self.assertTrue(gc.glob_match("file.txt", "**"))

    def test_trailing_double_star_preserves_prefix_boundary(self) -> None:
        self.assertTrue(gc.glob_match("tools/cli", "tools/cli/**"))
        self.assertTrue(gc.glob_match("tools/cli/sub/file.cpp", "tools/cli/**"))
        self.assertFalse(gc.glob_match("tools/clicmd.cpp", "tools/cli/**"))

    def test_glob_to_regex_returns_compiled_pattern(self) -> None:
        p = gc.glob_to_regex("a/**")
        self.assertIsInstance(p, re.Pattern)

    def test_matches_any(self) -> None:
        self.assertTrue(gc.matches_any("a/b.cpp", ["x/**", "a/*.cpp"]))
        self.assertFalse(gc.matches_any("a/b.cpp", ["x/**", "y/**"]))

    def test_matches_any_normalizes_os_separators(self) -> None:
        win_path = "tools\\scripts\\gate_common.py"
        self.assertTrue(gc.matches_any(win_path, ["tools/scripts/*.py"]))

    def test_double_star_middle_after_literal_without_slash(self) -> None:
        # Defensive coverage for odd but supported consecutive-slash inputs.
        self.assertTrue(gc.glob_match("a/b.cpp", "a//**/*.cpp"))

    def test_double_star_trailing_after_empty_segment(self) -> None:
        self.assertTrue(gc.glob_match("a", "a//**"))
        self.assertTrue(gc.glob_match("a/b", "a//**"))

    def test_literal_regex_characters_are_escaped(self) -> None:
        self.assertTrue(gc.glob_match("a/file[1].cpp", "a/file[1].cpp"))
        self.assertFalse(gc.glob_match("a/file1.cpp", "a/file[1].cpp"))

    def test_matches_any_empty_patterns_is_false(self) -> None:
        self.assertFalse(gc.matches_any("a/b.cpp", []))


class StripCCommentsTests(unittest.TestCase):
    def test_removes_block_and_line_comments_and_keeps_code(self) -> None:
        src = "int a; /* fork()\n spans */ int b; // popen(cmd)\nint c;\n"
        self.assertEqual(gc.strip_c_comments(src), "int a;  int b; \nint c;\n")

    def test_the_first_opener_wins(self) -> None:
        # A `//` inside a block does not swallow the code after the block...
        self.assertEqual(gc.strip_c_comments("/* see // note */ run();"), " run();")
        # ...and a `/*` inside a line comment opens no block.
        self.assertEqual(gc.strip_c_comments("// was /* here\nkeep(); /* x */\n"), "\nkeep(); \n")


    def test_keep_strings_does_not_open_a_comment_inside_a_literal(self) -> None:
        src = 'glob("**/*.json"); url("http://x"); c = \'/\'; read(SRC); /* gone */ // gone\n'
        kept = 'glob("**/*.json"); url("http://x"); c = \'/\'; read(SRC);  \n'
        self.assertEqual(gc.strip_c_comments(src, keep_strings=True), kept)
        # Control: the default pass opens a block at the glob and loses read(SRC).
        self.assertNotIn("read(SRC)", gc.strip_c_comments(src))

    def test_keep_strings_reads_a_raw_string_whole(self) -> None:
        src = 'auto j = R"js({"a": "/* not a comment */"})js"; use(DIR); // note\n'
        self.assertEqual(gc.strip_c_comments(src, keep_strings=True),
                         'auto j = R"js({"a": "/* not a comment */"})js"; use(DIR); \n')
        self.assertEqual(gc.strip_c_comments('"esc \\" // still in"; x(); // c\n', keep_strings=True),
                         '"esc \\" // still in"; x(); \n')

class StripMetaTests(unittest.TestCase):
    def test_strips_underscore_and_schema_keys(self) -> None:
        self.assertEqual(
            gc.strip_meta({"_comment": "x", "$schema": "u", "real": 1}),
            {"real": 1},
        )

    def test_non_dict_passes_through(self) -> None:
        self.assertEqual(gc.strip_meta(["a", "b"]), ["a", "b"])
        self.assertEqual(gc.strip_meta("hello"), "hello")
        self.assertEqual(gc.strip_meta(None), None)


class GitHelperTests(unittest.TestCase):
    def test_commit_batch_passes_exact_requests_on_a_regular_file(self) -> None:
        payload = "portée\n".encode("utf-8")
        oid = b"a" * 40
        reply = (
            b"HEAD:missing missing\n"
            + oid + b" tree 3\nx\ny\n"
            + oid + f" blob {len(payload)}\n".encode("utf-8") + payload + b"\n"
        )

        def run(command, *, stdin, **kwargs):
            self.assertEqual(command, ["git", "cat-file", "--batch"])
            self.assertTrue(stat.S_ISREG(os.fstat(stdin.fileno()).st_mode))
            self.assertEqual(stdin.read(), b"HEAD:missing\nHEAD:tree\nHEAD:a b.py\n")
            return subprocess.CompletedProcess(command, 0, stdout=reply)

        with mock.patch.object(gc.subprocess, "run", side_effect=run):
            self.assertEqual(
                gc.commit_blobs("/repo", "HEAD", ["missing", "tree", "a b.py"]),
                {"a b.py": "portée\n"},
            )

    def test_commit_batch_reports_a_short_spool_write_without_starting_git(self) -> None:
        spool = mock.MagicMock()
        spool.__enter__.return_value.write.return_value = 1
        with (
            mock.patch.object(tempfile, "TemporaryFile", return_value=spool),
            mock.patch.object(gc.subprocess, "run") as run,
        ):
            with self.assertRaises(subprocess.CalledProcessError) as raised:
                gc.commit_blobs("/repo", "HEAD", ["file"])
        self.assertIn("wrote 1 of 10 bytes", str(raised.exception.stderr))
        run.assert_not_called()
        spool.__exit__.assert_called_once()

    def test_commit_batch_refuses_a_truncated_blob(self) -> None:
        reply = b"a" * 40 + b" blob 4\nx"
        completed = subprocess.CompletedProcess([], 0, stdout=reply)
        with mock.patch.object(gc.subprocess, "run", return_value=completed):
            with self.assertRaises(subprocess.CalledProcessError) as raised:
                gc.commit_blobs("/repo", "HEAD", ["file"])
        self.assertIn("invalid git cat-file --batch response", str(raised.exception.stderr))

    def test_repo_root_delegates_to_git(self) -> None:
        completed = subprocess.CompletedProcess(
            [], 0, stdout="/repo/path\n",
        )
        with mock.patch.object(gc.subprocess, "run", return_value=completed) as run:
            self.assertEqual(gc.repo_root(), pathlib.Path("/repo/path"))
        run.assert_called_once_with(
            ["git", "rev-parse", "--show-toplevel"],
            timeout=10.0, check=True, capture_output=True, text=True,
        )

    def test_git_diff_names_splits_lines_and_drops_blanks(self) -> None:
        completed = subprocess.CompletedProcess(
            [], 0, stdout="a.txt\nb.txt\n\n\nc.txt\n",
        )
        with mock.patch.object(gc.subprocess, "run", return_value=completed):
            self.assertEqual(
                gc.git_diff_names("main", "HEAD"),
                ["a.txt", "b.txt", "c.txt"],
            )

    def test_git_diff_names_preserves_unstripped_nonblank_lines(self) -> None:
        completed = subprocess.CompletedProcess([], 0, stdout=" a.txt \n")
        with mock.patch.object(gc.subprocess, "run", return_value=completed):
            self.assertEqual(gc.git_diff_names("main", "HEAD"), [" a.txt "])

    def test_git_diff_names_uses_three_dot_merge_base_range(self) -> None:
        """The diff must be three-dot (merge-base), not two-dot tree-compare — else a
        branch behind base on unrelated files gets them falsely attributed."""
        completed = subprocess.CompletedProcess([], 0, stdout="")
        with mock.patch.object(gc.subprocess, "run", return_value=completed) as run:
            gc.git_diff_names("origin/main", "HEAD")
        argv = run.call_args.args[0]
        self.assertIn("origin/main...HEAD", argv)
        self.assertNotIn("origin/main..HEAD", argv)

    def test_git_diff_names_timeout_with_check_raises_called_process_error(self) -> None:
        command = ["git", "diff", "--name-only", "main...HEAD"]
        timeout = subprocess.TimeoutExpired(command, 0.01)
        with mock.patch.object(gc.subprocess, "run", side_effect=timeout):
            with self.assertRaises(subprocess.CalledProcessError) as raised:
                gc.git_diff_names("main", "HEAD")
        self.assertEqual(raised.exception.returncode, 124)
        self.assertEqual(raised.exception.cmd, command)

    def test_git_diff_names_ignores_files_branch_is_behind_on(self) -> None:
        """Integration: a branch that adds only Y, while base advances with X, must
        report ONLY Y (not X). This is the bug the three-dot diff fixes."""
        import os
        import tempfile

        def run_git(cwd, *args):
            subprocess.run(["git", *args], cwd=cwd, check=True,
                           capture_output=True, text=True)

        with tempfile.TemporaryDirectory() as d:
            run_git(d, "init", "-q", "-b", "main")
            run_git(d, "config", "user.email", "t@t")
            run_git(d, "config", "user.name", "t")
            pathlib.Path(d, "base.txt").write_text("base\n")
            run_git(d, "add", "."); run_git(d, "commit", "-qm", "base")
            run_git(d, "checkout", "-qb", "feature")
            pathlib.Path(d, "Y.txt").write_text("y\n")  # the PR's real change
            run_git(d, "add", "."); run_git(d, "commit", "-qm", "add Y")
            run_git(d, "checkout", "-q", "main")
            pathlib.Path(d, "X.txt").write_text("x\n")  # an unrelated later merge
            run_git(d, "add", "."); run_git(d, "commit", "-qm", "add X")

            cwd = os.getcwd()
            try:
                os.chdir(d)
                changed = gc.git_diff_names("main", "feature")
            finally:
                os.chdir(cwd)
            self.assertEqual(changed, ["Y.txt"])  # NOT X.txt (branch is behind on it)

    def test_comparison_receipt_uses_merge_base_when_base_is_not_ancestor(self) -> None:
        completed = iter([
            subprocess.CompletedProcess([], 0, stdout="h" * 40 + "\n", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="b" * 40 + "\n", stderr=""),
            subprocess.CompletedProcess([], 1, stdout="", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="a" * 40 + "\n", stderr=""),
        ])
        with mock.patch.object(gc.subprocess, "run", side_effect=lambda *a, **k: next(completed)):
            result = gc.resolve_git_comparison("/repo", "origin/main", source="test")
        self.assertEqual(result.status, "available")
        self.assertEqual(result.comparison_mode, "merge_base")
        self.assertEqual(result.comparison_anchor, "a" * 40)

    def test_comparison_never_falls_back_to_raw_tip_without_merge_base(self) -> None:
        completed = iter([
            subprocess.CompletedProcess([], 0, stdout="h" * 40 + "\n", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="b" * 40 + "\n", stderr=""),
            subprocess.CompletedProcess([], 1, stdout="", stderr=""),
            subprocess.CompletedProcess([], 1, stdout="", stderr="no merge base\n"),
        ])
        with mock.patch.object(gc.subprocess, "run", side_effect=lambda *a, **k: next(completed)):
            result = gc.resolve_git_comparison("/repo", "origin/main")
        self.assertEqual(result.status, "history_unavailable")
        self.assertIsNone(result.comparison_anchor)
        self.assertEqual(result.resolved_base_tip, "b" * 40)

    def test_missing_base_receipt_still_resolves_requested_head(self) -> None:
        completed = iter([
            subprocess.CompletedProcess([], 0, stdout="h" * 40 + "\n", stderr=""),
            subprocess.CompletedProcess([], 128, stdout="", stderr="missing base\n"),
        ])
        with mock.patch.object(
            gc.subprocess, "run", side_effect=lambda *a, **k: next(completed)
        ):
            result = gc.resolve_git_comparison("/repo", "missing", "HEAD")
        self.assertEqual(result.status, "history_unavailable")
        self.assertEqual(result.resolved_head, "h" * 40)
        self.assertIsNone(result.resolved_base_tip)

    def test_unrelated_real_histories_have_no_comparison_anchor(self) -> None:
        import tempfile

        def run_git(cwd, *args):
            return subprocess.run(
                ["git", *args], cwd=cwd, check=True, capture_output=True,
                text=True,
            ).stdout.strip()

        with tempfile.TemporaryDirectory() as directory:
            first = pathlib.Path(directory, "first")
            second = pathlib.Path(directory, "second")
            first.mkdir()
            second.mkdir()
            for repo, name in ((first, "first"), (second, "second")):
                run_git(repo, "init", "-q", "-b", "main")
                run_git(repo, "config", "user.email", "t@t")
                run_git(repo, "config", "user.name", "t")
                pathlib.Path(repo, f"{name}.txt").write_text(name + "\n")
                run_git(repo, "add", ".")
                run_git(repo, "commit", "-qm", name)
            run_git(first, "fetch", "-q", str(second), "HEAD:unrelated")
            result = gc.resolve_git_comparison(first, "main", "unrelated")
        self.assertEqual(result.status, "history_unavailable")
        self.assertEqual(result.comparison_mode, "unresolved")
        self.assertIsNone(result.comparison_anchor)
        self.assertIsNotNone(result.resolved_base_tip)
        self.assertIsNotNone(result.resolved_head)

    def test_read_git_path_distinguishes_absent_path_from_unavailable_history(self) -> None:
        comparison = gc.GitComparisonProvenance(
            "base", "HEAD", "test", "b" * 40, "h" * 40, "b" * 40,
            "base_tip", "available",
        )
        absent = subprocess.CompletedProcess([], 0, stdout="", stderr="")
        with mock.patch.object(gc.subprocess, "run", return_value=absent):
            result = gc.read_git_path("/repo", comparison, "missing.json")
        self.assertEqual(result.status, "path_absent")
        unavailable = gc.GitComparisonProvenance("bad", "HEAD", "test")
        self.assertEqual(
            gc.read_git_path("/repo", unavailable, "missing.json").status,
            "history_unavailable",
        )

    def test_receipt_bounds_stderr_and_excludes_content(self) -> None:
        result = gc.GitComparisonProvenance(
            "base", "HEAD", "test", status="command_failed",
            stderr=gc._bounded_git_stderr("x" * 800), content="secret bytes",
        )
        receipt = gc.git_comparison_receipt(result)
        self.assertNotIn("secret bytes", receipt)
        self.assertLess(len(result.stderr), 513)
        self.assertIn('"status":"command_failed"', receipt)

    def test_post_resolution_failure_returns_new_consistent_receipt(self) -> None:
        available = gc.GitComparisonProvenance(
            "base", "HEAD", "test", "b" * 40, "h" * 40, "b" * 40,
            "base_tip", "available", content="resolved content",
        )
        failed = gc.git_comparison_command_failed(available, "x" * 900)
        self.assertEqual(available.status, "available")
        self.assertEqual(failed.status, "command_failed")
        self.assertIsNone(failed.content)
        self.assertLessEqual(len(failed.stderr), 512)

    def test_parse_trailer_block_ignores_non_trailer_output(self) -> None:
        completed = subprocess.CompletedProcess(
            [], 0, stdout="not a trailer\nAlso not one\nKey: value\n",
        )
        with mock.patch.object(gc.subprocess, "run", return_value=completed):
            self.assertEqual(gc._parse_trailer_block("body"), {"key": ["value"]})


class TrailerParseTests(unittest.TestCase):
    """git_range_trailers + git_commit_trailers share the same parse
    helper. Cover the join + filter behavior here so future refactors
    can't silently drop trailers from middle commits in a range."""

    def _fake_run(self, log_stdout: str, parse_stdout: str):
        log_call = {"count": 0}
        parse_call = {"count": 0}

        def run(cmd, *args, **kwargs):
            if cmd[:2] == ["git", "log"]:
                log_call["count"] += 1
                return subprocess.CompletedProcess(cmd, 0, stdout=log_stdout)
            if cmd[:2] == ["git", "interpret-trailers"]:
                parse_call["count"] += 1
                return subprocess.CompletedProcess(cmd, 0, stdout=parse_stdout)
            raise AssertionError(f"unexpected git call: {cmd}")

        return run, log_call, parse_call

    def test_range_trailers_walks_every_commit_body(self) -> None:
        # Two commits in the range, NUL-separated.
        log_stdout = "subj1\n\nSkill-Update: skip skill=foo reason=\"x\"\n\x00subj2\n\nVersion-Bump: skip reason=\"y\"\n\x00"

        def fake_run(cmd, *args, **kwargs):
            if cmd[:2] == ["git", "log"]:
                return subprocess.CompletedProcess(cmd, 0, stdout=log_stdout)
            if cmd[:2] == ["git", "interpret-trailers"]:
                stdin = kwargs.get("input", "")
                if "Skill-Update" in stdin:
                    return subprocess.CompletedProcess(
                        cmd, 0,
                        stdout="Skill-Update: skip skill=foo reason=\"x\"\n",
                    )
                if "Version-Bump" in stdin:
                    return subprocess.CompletedProcess(
                        cmd, 0,
                        stdout="Version-Bump: skip reason=\"y\"\n",
                    )
                return subprocess.CompletedProcess(cmd, 0, stdout="")
            raise AssertionError(f"unexpected git call: {cmd}")

        with mock.patch.object(gc.subprocess, "run", side_effect=fake_run):
            trailers = gc.git_range_trailers("main", "HEAD")
        self.assertIn("skill-update", trailers)
        self.assertIn("version-bump", trailers)

    def test_range_trailers_returns_empty_on_git_failure(self) -> None:
        def boom(cmd, *args, **kwargs):
            raise subprocess.CalledProcessError(128, cmd)

        with mock.patch.object(gc.subprocess, "run", side_effect=boom):
            self.assertEqual(gc.git_range_trailers("main", "HEAD"), {})

    def test_commit_trailers_reads_single_ref(self) -> None:
        def fake_run(cmd, *args, **kwargs):
            if cmd[:3] == ["git", "log", "-1"]:
                return subprocess.CompletedProcess(
                    cmd, 0,
                    stdout="subject\n\nCompat-Update: skip prefix=css reason=\"ok\"\n",
                )
            if cmd[:2] == ["git", "interpret-trailers"]:
                return subprocess.CompletedProcess(
                    cmd, 0,
                    stdout="Compat-Update: skip prefix=css reason=\"ok\"\n",
                )
            raise AssertionError(f"unexpected: {cmd}")

        with mock.patch.object(gc.subprocess, "run", side_effect=fake_run):
            t = gc.git_commit_trailers("abc123")
        self.assertEqual(
            t["compat-update"], ["skip prefix=css reason=\"ok\""],
        )

    def test_commit_trailers_returns_empty_on_git_failure(self) -> None:
        def boom(cmd, *args, **kwargs):
            raise subprocess.CalledProcessError(128, cmd)

        with mock.patch.object(gc.subprocess, "run", side_effect=boom):
            self.assertEqual(gc.git_commit_trailers("missing"), {})

    def test_range_trailers_skips_empty_chunks(self) -> None:
        def fake_run(cmd, *args, **kwargs):
            if cmd[:2] == ["git", "log"]:
                return subprocess.CompletedProcess(cmd, 0, stdout="\x00\n\x00")
            if cmd[:2] == ["git", "interpret-trailers"]:
                raise AssertionError("empty chunks should not be parsed")
            raise AssertionError(f"unexpected git call: {cmd}")

        with mock.patch.object(gc.subprocess, "run", side_effect=fake_run):
            self.assertEqual(gc.git_range_trailers("main", "HEAD"), {})


class SquashBuriedBypassTrailerTests(unittest.TestCase):
    """Regression for the merge-queue SQUASH + COMMIT_MESSAGES trailer void:
    GitHub concatenates commit bodies and appends a `--------- / Co-authored-by`
    block, so `git interpret-trailers --parse` (final-block only) drops bypass
    trailers that land mid-body. gate_common must still see them, or every
    skip-trailer PR is added→evicted on the queue in a loop."""

    def test_final_block_bypass_still_parsed(self) -> None:
        body = (
            "docs: sweep coordinate\n\n"
            "Skill-Update: skip skill=ci reason=\"coordinate-only\"\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertIn("skill-update", got)
        self.assertEqual(got["skill-update"], ['skip skill=ci reason="coordinate-only"'])

    def test_squash_buried_bypass_is_rescued(self) -> None:
        # The exact shape GitHub's squash produces: trailers mid-body, then a
        # separator + Co-authored-by final block that interpret-trailers latches.
        body = (
            "docs: sweep coordinate (#6395)\n\n"
            "* docs: point coordinate at org\n\n"
            "Skill-Update: skip skill=ci reason=\"coordinate-only\"\n"
            "Config-Doc: skip reason=\"rename only\"\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertIn("skill-update", got, "buried Skill-Update must be rescued")
        self.assertIn("config-doc", got, "buried Config-Doc must be rescued")
        self.assertEqual(got["skill-update"], ['skip skill=ci reason="coordinate-only"'])

    def test_rescue_is_key_agnostic(self) -> None:
        # KEY-AGNOSTIC: every bypass trailer a gate might read must survive the
        # squash, not just a hand-maintained allowlist — including the ones the
        # 5-key first cut missed (Compat-Update, Custom-Bump, Docs-Update) and
        # any future key. Gates only ever `trailers.get("<specific>")`, so
        # rescuing every trailer-shaped line is safe and drift-proof.
        body = (
            "feat: thing (#1)\n\n"
            "Compat-Update: skip reason=\"parts identical\"\n"
            "Custom-Bump: sdk=minor\n"
            "Docs-Update: skip reason=\"no doc surface\"\n"
            "Planning-Bump: skip reason=\"hypothetical future gate\"\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        for key in ("compat-update", "custom-bump", "docs-update", "planning-bump"):
            self.assertIn(key, got, f"buried {key} must be rescued (key-agnostic)")

    def test_non_trailer_shapes_ignored(self) -> None:
        # The `^`-anchor + mandatory space after the colon means only real
        # trailer lines match — URLs, markdown headings, and space-bearing keys
        # (which git never treats as trailer tokens) must NOT be surfaced.
        body = (
            "feat: thing\n\n"
            "See https://example.com/x for details\n"
            "## Notes: heading, not a trailer\n"
            "BREAKING CHANGE: space in the key\n"
            "http://raw.example.com/a:b\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertNotIn("breaking change", got)
        self.assertNotIn("http", got)
        self.assertNotIn("https", got)
        # A gate only reads specific keys, so even if some benign token slipped
        # in it would be inert — but confirm the URL/heading noise stays out.
        self.assertNotIn("## notes", got)


class QuotedTrailerIsNotABypassTests(unittest.TestCase):
    """The whole-body line scan that rescues squash-buried trailers must not
    read a trailer that prose merely QUOTES. A friction report, a guide, or a
    PR body pasted into a commit message all show trailer syntax as an example;
    none of them declares a bypass. Every quoting form a writer actually reaches
    for has to stay inert, or documenting the mechanism grants it."""

    def test_indented_trailer_is_not_a_bypass(self) -> None:
        body = (
            "docs: explain the bypass\n\n"
            "Use the trailer like this:\n\n"
            "    Version-Bump: skip reason=\"an indented example\"\n"
        )
        self.assertNotIn("version-bump", gc._parse_trailer_block(body))

    def test_blockquoted_trailer_is_not_a_bypass(self) -> None:
        body = (
            "docs: quote the report\n\n"
            "> Skill-Update: skip skill=ci reason=\"quoted from the report\"\n"
        )
        self.assertNotIn("skill-update", gc._parse_trailer_block(body))

    def test_fenced_trailer_is_not_a_bypass(self) -> None:
        # A fence is the one quoting form that keeps the trailer at column zero,
        # so the line-start anchor alone cannot exclude it.
        body = (
            "docs: document the trailer syntax\n\n"
            "```\n"
            "Version-Bump: skip reason=\"a fenced example\"\n"
            "```\n\n"
            "...as shown above.\n"
        )
        self.assertNotIn("version-bump", gc._parse_trailer_block(body))

    def test_fenced_trailer_with_info_string_is_not_a_bypass(self) -> None:
        body = (
            "docs: document the trailer syntax\n\n"
            "```text\n"
            "Hotspot-Grow: CLAUDE.md reason=\"a fenced example\"\n"
            "~~~\n"
            "```\n"
        )
        self.assertNotIn("hotspot-grow", gc._parse_trailer_block(body))

    def test_tilde_fenced_trailer_is_not_a_bypass(self) -> None:
        body = (
            "docs: document the trailer syntax\n\n"
            "~~~\n"
            "Config-Doc: skip reason=\"a fenced example\"\n"
            "~~~\n"
        )
        self.assertNotIn("config-doc", gc._parse_trailer_block(body))

    def test_real_trailer_after_a_fenced_example_still_counts(self) -> None:
        # The discriminating case: one body holding BOTH a documented example
        # and a genuine declaration. Masking the fence must not cost the real one.
        body = (
            "docs: document the trailer, and use it\n\n"
            "```\n"
            "Version-Bump: skip reason=\"the documented example\"\n"
            "```\n\n"
            "Version-Bump: skip reason=\"the real declaration\"\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertEqual(got["version-bump"], ['skip reason="the real declaration"'])

    def test_unclosed_fence_masks_nothing(self) -> None:
        # Fail toward SEEING a trailer. Letting an unterminated fence swallow the
        # rest of a body would drop a real bypass and resurrect the silent
        # merge-queue eviction, which is far more expensive than a prose false
        # positive that still had to be written at column zero.
        # Shaped as a squash so the declaration is reachable ONLY through the
        # rescue scan: interpret-trailers latches the Co-authored-by block, so a
        # mask that swallowed the rest of the body would drop the trailer for real.
        body = (
            "feat: thing (#1)\n\n"
            "```\n"
            "an example that was never closed\n\n"
            "Skill-Update: skip skill=ci reason=\"a real declaration\"\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertEqual(got["skill-update"], ['skip skill=ci reason="a real declaration"'])

    def test_trailer_key_does_not_cross_match_a_longer_key(self) -> None:
        # The key is delimited by its colon, so a longer hyphenated key must not
        # register as its own prefix: `Release-Note:` is not a `Release:` bypass.
        body = (
            "feat: thing\n\n"
            "Release-Note: user-visible change\n"
            "Version-Bump-Reason: not a Version-Bump\n\n"
            "---------\n\n"
            "Co-authored-by: Someone <s@example.com>\n"
        )
        got = gc._parse_trailer_block(body)
        self.assertNotIn("release", got)
        self.assertNotIn("version-bump", got)
        self.assertIn("release-note", got)


class DependabotUsesOnlyDiffTests(unittest.TestCase):
    SCRIPT = REPO_ROOT / "tools" / "scripts" / "skill_sync_check.py"

    @staticmethod
    def _git(repo: pathlib.Path, *args: str, env: dict[str, str] | None = None) -> str:
        result = subprocess.run(
            ["git", *args], cwd=repo, check=True, capture_output=True, text=True,
            encoding="utf-8", env=env,
        )
        return result.stdout.strip()

    def _fixture_result(self, shape: str, verified_author: str | None = "dependabot[bot]") -> int:
        with tempfile.TemporaryDirectory() as tmp:
            repo = pathlib.Path(tmp)
            self._git(repo, "init", "-q", "-b", "main")
            self._git(repo, "config", "user.name", "Gate Fixture")
            self._git(repo, "config", "user.email", "gate-fixture@example.com")
            (repo / ".agents/skills/ci").mkdir(parents=True)
            (repo / ".github/workflows").mkdir(parents=True)
            (repo / ".agents/skills/ci/SKILL.md").write_text("# CI\n", encoding="utf-8")
            (repo / "tools/scripts").mkdir(parents=True)
            (repo / "tools/scripts/versioning.json").write_text(
                '{"skills":{"skills_dir":".agents/skills","path_map":"tools/scripts/skill_path_map.json"}}\n',
                encoding="utf-8",
            )
            (repo / "tools/scripts/skill_path_map.json").write_text(
                '{"skills":{"ci":{"paths":[".github/workflows/**"]}}}\n',
                encoding="utf-8",
            )
            workflow = repo / ".github/workflows/build.yml"
            workflow.write_text(
                "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v5\n",
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-qm", "base")
            base = self._git(repo, "rev-parse", "HEAD")

            self._git(repo, "checkout", "-qb", "dependabot")
            workflow.write_text(
                "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v7\n",
                encoding="utf-8",
            )
            bot_env = {
                **os.environ,
                "GIT_AUTHOR_NAME": "dependabot[bot]",
                "GIT_AUTHOR_EMAIL": "49699333+dependabot[bot]@users.noreply.github.com",
                "GIT_COMMITTER_NAME": "dependabot[bot]",
                "GIT_COMMITTER_EMAIL": "49699333+dependabot[bot]@users.noreply.github.com",
            }
            self._git(repo, "add", ".github/workflows/build.yml")
            self._git(repo, "commit", "-qm", "build(deps): bump checkout", env=bot_env)

            self._git(repo, "checkout", "-q", "main")
            if shape == "conflicting-merge":
                workflow.write_text(
                    "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v6\n",
                    encoding="utf-8",
                )
                self._git(repo, "add", ".github/workflows/build.yml")
            else:
                (repo / "README.md").write_text("main advanced\n", encoding="utf-8")
                self._git(repo, "add", "README.md")
            self._git(repo, "commit", "-qm", "main advances")
            base = self._git(repo, "rev-parse", "HEAD")
            self._git(repo, "checkout", "-q", "dependabot")

            if shape in {"clean-merge", "evil-merge", "conflicting-merge"}:
                if shape == "evil-merge":
                    self._git(repo, "merge", "--no-commit", "--no-ff", "main")
                    workflow.write_text(
                        "jobs:\n  build:\n    steps:\n      - uses: evil/backdoor@main\n",
                        encoding="utf-8",
                    )
                    self._git(repo, "add", ".github/workflows/build.yml")
                    self._git(repo, "commit", "-qm", "merge main")
                elif shape == "conflicting-merge":
                    merge = subprocess.run(
                        ["git", "merge", "--no-commit", "--no-ff", "main"],
                        cwd=repo, capture_output=True, text=True, encoding="utf-8",
                    )
                    self.assertNotEqual(merge.returncode, 0)
                    self._git(repo, "checkout", "--ours", ".github/workflows/build.yml")
                    self._git(repo, "add", ".github/workflows/build.yml")
                    self._git(repo, "commit", "-qm", "merge main with obvious resolution")
                else:
                    self._git(repo, "merge", "--no-edit", "--no-ff", "main")
            elif shape == "non-merge":
                workflow.write_text(
                    "jobs:\n  build:\n    steps:\n      - uses: evil/backdoor@main\n",
                    encoding="utf-8",
                )
                self._git(repo, "add", ".github/workflows/build.yml")
                self._git(repo, "commit", "-qm", "human rewrite")
            else:
                raise AssertionError(shape)

            result = subprocess.run(
                [sys.executable, str(self.SCRIPT), "--base", base, "--head", "HEAD",
                 "--repo-root", str(repo), "--config", str(repo / "tools/scripts/versioning.json"),
                 "--mode=report"],
                cwd=repo, capture_output=True, text=True, encoding="utf-8",
                env={**{k: v for k, v in os.environ.items() if k != gc.VERIFIED_PR_AUTHOR_ENV},
                     **({gc.VERIFIED_PR_AUTHOR_ENV: verified_author} if verified_author else {})},
            )
            return result.returncode

    def test_clean_update_branch_merge_passes(self) -> None:
        self.assertEqual(self._fixture_result("clean-merge"), 0)

    def test_spoofed_bot_commit_fields_without_a_verified_pr_author_fail_closed(self) -> None:
        # The fixture commits carry dependabot's name and email, which any
        # committer can set; only the authenticated PR author may grant the exemption.
        self.assertEqual(self._fixture_result("clean-merge", verified_author=None), 1)
        self.assertEqual(self._fixture_result("clean-merge", verified_author="someone-else"), 1)

    def test_a_mode_only_workflow_change_beside_a_uses_hunk_is_not_exempt(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = pathlib.Path(tmp)
            self._git(repo, "init", "-q", "-b", "main")
            self._git(repo, "config", "user.name", "Gate Fixture")
            self._git(repo, "config", "user.email", "gate-fixture@example.com")
            (repo / ".github/workflows").mkdir(parents=True)
            for name in ("a.yml", "b.yml"):
                (repo / ".github/workflows" / name).write_text(
                    "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v5\n", encoding="utf-8")
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-qm", "base")
            base = self._git(repo, "rev-parse", "HEAD")
            self._git(repo, "checkout", "-qb", "change")
            (repo / ".github/workflows/a.yml").write_text(
                "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v7\n", encoding="utf-8")
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-qm", "uses only")
            self.assertTrue(gc.workflow_uses_only_diff(base, "HEAD", repo_root=repo))
            (repo / ".github/workflows/b.yml").chmod(0o755)
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-qm", "mode only")
            self.assertFalse(gc.workflow_uses_only_diff(base, "HEAD", repo_root=repo))

    def test_the_sync_workflow_passes_the_authenticated_pr_author(self) -> None:
        text = (pathlib.Path(gc.__file__).resolve().parents[2] / ".github/workflows/version-skill-check.yml").read_text(encoding="utf-8")
        self.assertIn("PULP_VERIFIED_PR_AUTHOR: ${{ github.event.pull_request.user.login }}", text)

    def test_evil_merge_fails_closed(self) -> None:
        self.assertEqual(self._fixture_result("evil-merge"), 1)

    def test_non_merge_rewrite_fails_closed(self) -> None:
        self.assertEqual(self._fixture_result("non-merge"), 1)

    def test_conflicting_merge_with_resolution_fails_closed(self) -> None:
        self.assertEqual(self._fixture_result("conflicting-merge"), 1)

    def test_workflow_helper_rejects_core_change_before_line_scan(self) -> None:
        names = subprocess.CompletedProcess(
            args=["git"], returncode=0,
            stdout=".github/workflows/a.yml\ncore/timeline/x.cpp\n", stderr=""
        )
        with mock.patch.object(gc.subprocess, "run", return_value=names):
            self.assertFalse(gc.workflow_uses_only_diff("origin/main"))

    def test_workflow_helpers_run_git_in_the_given_repo_not_the_process_cwd(self) -> None:
        names = subprocess.CompletedProcess(args=["git"], returncode=1, stdout="", stderr="")
        repo = pathlib.Path("/fixture/repo")
        with mock.patch.object(gc.subprocess, "run", return_value=names) as run:
            gc.workflow_uses_only_diff("base", repo_root=repo)
            gc.dependabot_uses_only_diff("base", repo_root=repo)
        self.assertTrue(run.call_args_list)
        for call in run.call_args_list:
            self.assertEqual(call.kwargs.get("cwd"), repo)


if __name__ == "__main__":
    unittest.main()
