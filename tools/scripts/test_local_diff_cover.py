#!/usr/bin/env python3
"""Fixture tests for tools/scripts/local_diff_cover.sh.

We deliberately don't run the full coverage build in these tests —
that's minutes of clang time and the real toolchain already runs in
.github/workflows/coverage.yml. Instead we exercise:

  1. The PULP_SKIP_DIFF_COVER=1 bypass — must exit 0 with the
     documented skip message before doing any work.
  2. The config-driven threshold — assert that coverage_config.json
     parses, the threshold is the documented integer, and the script
     reads the same value via its embedded python helper.
  3. The dependency preflight — when a required binary is missing
     from PATH, the script must exit 2 with a clear message (not
     wedge or run a partial build).

Run:
    python3 tools/scripts/test_local_diff_cover.py
"""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import time
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
SCRIPT = REPO_ROOT / "tools" / "scripts" / "local_diff_cover.sh"
CONFIG = REPO_ROOT / "tools" / "scripts" / "coverage_config.json"
CI_SCRIPT = REPO_ROOT / "scripts" / "run_coverage.sh"
CTEST_POLICY = REPO_ROOT / "scripts" / "coverage_ctest_policy.sh"
GOVERNED_BUILD = REPO_ROOT / "tools/ci/governed-build.sh"
# Real inputs this suite reads, named once so script_test_inputs.py infers
# exactly these and not the fixture paths below.
GATE_HOST_POLICY = REPO_ROOT / "tools/scripts/gate_host_policy.sh"
PRE_PUSH = REPO_ROOT / ".githooks/pre-push"
HOOK_LIB = REPO_ROOT / ".githooks/lib"

# The test suite exercises ordinary behavior even when the developer host
# serves the gate. Each child sees this fake non-gate profile unless a test
# explicitly supplies a gate-serving one.
_NON_GATE_PROFILE_DIR = tempfile.TemporaryDirectory()
_NON_GATE_PROFILE = pathlib.Path(_NON_GATE_PROFILE_DIR.name) / "tartci"
_NON_GATE_PROFILE.write_text("#!/bin/sh\necho TARTCI_SERVES_GATE=0\n", encoding="utf-8")
_NON_GATE_PROFILE.chmod(0o755)
os.environ["PULP_TARTCI_BIN"] = str(_NON_GATE_PROFILE)
for _key in list(os.environ):
    if _key.startswith(("LEASED_BUILD_", "PULP_GATE_CALLER_LEASE", "PULP_TARTCI_LEASE_")):
        os.environ.pop(_key)


class ConfigTests(unittest.TestCase):
    """coverage_config.json is well-formed and exposes the expected keys."""

    def test_config_exists(self) -> None:
        self.assertTrue(CONFIG.exists(), f"missing: {CONFIG}")

    def test_config_parses(self) -> None:
        with CONFIG.open(encoding="utf-8") as f:
            cfg = json.load(f)
        # Required keys consumed by .github/workflows/coverage.yml AND
        # tools/scripts/local_diff_cover.sh — keep them in lockstep.
        self.assertIn("diff_coverage_fail_under", cfg)
        self.assertIn("compare_branch", cfg)
        self.assertIsInstance(cfg["diff_coverage_fail_under"], int)
        self.assertGreaterEqual(cfg["diff_coverage_fail_under"], 0)
        self.assertLessEqual(cfg["diff_coverage_fail_under"], 100)
        self.assertIsInstance(cfg["compare_branch"], str)


class SkipFlagTests(unittest.TestCase):
    """PULP_SKIP_DIFF_COVER=1 short-circuits before any work."""

    def test_skip_flag_exits_zero(self) -> None:
        env = os.environ.copy()
        env["PULP_SKIP_DIFF_COVER"] = "1"
        result = subprocess.run(
            ["bash", str(SCRIPT)],
            env=env,
            capture_output=True,
            text=True,
            timeout=30, encoding="utf-8"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("skipped via PULP_SKIP_DIFF_COVER=1", result.stderr)

    def test_skip_flag_works_with_args(self) -> None:
        # Even with positional targets, the skip flag must short-circuit.
        env = os.environ.copy()
        env["PULP_SKIP_DIFF_COVER"] = "1"
        result = subprocess.run(
            ["bash", str(SCRIPT), "pulp-test-state", "pulp-test-widget-bridge"],
            env=env,
            capture_output=True,
            text=True,
            timeout=30, encoding="utf-8"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("skipped via PULP_SKIP_DIFF_COVER=1", result.stderr)


class DependencyPreflightTests(unittest.TestCase):
    """The dep-preflight branch is structured to exit 2 with a clear msg."""

    def test_preflight_exits_two_branch_present(self) -> None:
        # Static check: the script must declare an exit-2 path with a
        # "missing required deps" message. We can't reliably hide clang
        # from PATH on macOS (clang lives in /usr/bin alongside dirname
        # and other essentials this script needs), so we assert the
        # exit-2 contract is present in the source.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("missing required deps", text)
        self.assertIn("exit 2", text)
        # Must check for the canonical Clang toolchain.
        self.assertRegex(text, r"\bclang\b")
        self.assertRegex(text, r"\bllvm-cov\b")
        self.assertRegex(text, r"\bllvm-profdata\b")
        # Must check for diff-cover importability via python3.
        self.assertIn("import diff_cover", text)
        # macOS developer shells often expose llvm tools through xcrun
        # rather than PATH; the local gate should make that automatic.
        self.assertIn("xcrun -f llvm-cov", text)
        self.assertLess(
            text.index("xcrun -f llvm-cov"),
            text.index("for tool in clang llvm-profdata llvm-cov"),
            "xcrun path discovery must happen before the dependency loop.",
        )
        # Reuse the canonical Xcode compiler path so a warm CMake cache does
        # not interpret the /usr/bin shim and its resolved path as different
        # toolchains on consecutive coverage runs.
        self.assertIn('CLANG_C="$(xcrun -f clang)"', text)
        self.assertIn('CLANG_CXX="$(xcrun -f clang++)"', text)
        self.assertIn("xcrun -f clang >/dev/null 2>&1", text)
        self.assertIn("xcrun -f clang++ >/dev/null 2>&1", text)
        self.assertIn(
            'CI_PYTHON="$(python3 "${REPO_ROOT}/tools/ci/find_python311.py")"',
            text,
        )
        self.assertIn('-DPython3_EXECUTABLE="${CI_PYTHON}"', text)


class BuildIdentityTests(unittest.TestCase):
    """A stale coverage build must never be mistaken for current evidence."""

    def test_identity_guard_reclaims_unproven_or_changed_build_cov(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('BUILD_ID_FILE="${BUILD_DIR}/.pulp-diff-cover-build-id"', text)
        self.assertIn("coverage_build_identity()", text)
        self.assertIn("COVERAGE_BUILD_IDENTITY_START", text)
        self.assertIn("worktree changed during coverage; refusing to publish mixed evidence", text)
        self.assertIn("evidence invalidated by a worktree", text)
        self.assertIn('final_identity="$(coverage_build_identity)"', text)
        self.assertIn("printf '%s\\n' \"${final_identity}\"", text)
        self.assertIn("prepare_coverage_build_identity()", text)
        self.assertIn("no successful-run identity; removing it before rebuild", text)
        self.assertIn("identity differs from the current worktree; removing stale coverage state", text)
        self.assertIn("git -C \"${REPO_ROOT}\" rev-parse HEAD", text)
        self.assertIn("git -C \"${REPO_ROOT}\" diff --binary HEAD", text)
        self.assertIn("git -C \"${REPO_ROOT}\" ls-files --others --exclude-standard -z", text)
        self.assertIn("git -C \"${REPO_ROOT}\" hash-object --", text)
        self.assertIn('printf \'%s\\n\' "${final_identity}" > "${identity_tmp}"', text)
        self.assertLess(
            text.index("prepare_coverage_build_identity"),
            text.index("cmake -S \"${REPO_ROOT}\" -B \"${BUILD_DIR}\""),
            "stale build-cov state must be removed before configure",
        )


class WorkflowSourceOfTruthTests(unittest.TestCase):
    """coverage.yml reads --fail-under from coverage_config.json (anti-drift)."""

    WORKFLOW = REPO_ROOT / ".github" / "workflows" / "coverage.yml"

    def test_workflow_reads_threshold_from_json(self) -> None:
        text = self.WORKFLOW.read_text(encoding="utf-8")
        # The workflow must extract the threshold via jq from the
        # config file BEFORE invoking diff-cover. If a future edit
        # hardcodes --fail-under=NN again, this test fails loudly.
        self.assertIn(
            "jq -r '.diff_coverage_fail_under' tools/scripts/coverage_config.json",
            text,
            "coverage.yml must read the threshold from coverage_config.json — "
            "do not hardcode --fail-under in the workflow",
        )
        # And the diff-cover step must use the resolved variable, not
        # a literal.
        self.assertIn('--fail-under="${THRESHOLD}"', text)
        # Defense in depth: assert no literal --fail-under=<number>
        # remains in the workflow. A hardcoded literal would silently
        # win over the JSON-driven value.
        import re
        literals = re.findall(r"--fail-under=\d+", text)
        self.assertEqual(
            literals, [],
            f"workflow has hardcoded --fail-under literal(s): {literals}; "
            "remove and read from coverage_config.json instead",
        )


class ConfigKeysAreConsumed(unittest.TestCase):
    """Every non-comment key in coverage_config.json must actually be read.

    Anti-drift for #1052: `filters` and `exclude_filters` lived in this
    JSON unread for months, implying a contract that didn't exist
    (source-set filtering actually happens via COVERAGE_IGNORE_REGEX in
    local_diff_cover.sh / scripts/run_coverage.sh, NOT via this JSON).
    A user who edits `exclude_filters` to skip `external/**` sees no
    effect — silent no-op.

    Contract: every key in coverage_config.json (except `_comment` and
    other underscore-prefixed metadata keys) must appear by name in
    either tools/scripts/local_diff_cover.sh or
    .github/workflows/coverage.yml. If you add a key here without
    wiring it up, this test fails loudly with the offending key and a
    pointer back to this issue.

    To intentionally add documentation-only metadata: prefix the key
    with `_` (e.g. `_meta`, `_doc`) and it will be skipped, matching
    the existing `_comment` convention.
    """

    WORKFLOW = REPO_ROOT / ".github" / "workflows" / "coverage.yml"

    @staticmethod
    def _executable_lines(text: str) -> str:
        """Strip shell-style comments + heredoc/string-block bodies.

        A "consumed" key must appear in code that actually executes —
        not in a comment or in documentation prose. We approximate the
        executable portion by stripping shell-style `#` comments and
        YAML-comment lines. This is good enough for our config files;
        if a future contributor commits scripts with embedded heredoc
        prose that mentions a config key by name, they'll need to
        annotate the test exemption.
        """
        out_lines: list[str] = []
        for raw in text.splitlines():
            # YAML / shell single-line comments — keep the part before `#`.
            stripped = raw.lstrip()
            if stripped.startswith("#"):
                continue
            # Strip trailing inline `# ...` comments. Heuristic: a `#`
            # preceded by whitespace and not inside a single-quoted
            # string (which `jq -r '.foo'` uses). We don't try to be
            # perfect here — the goal is to drop comment-only mentions.
            in_squote = False
            in_dquote = False
            i = 0
            while i < len(raw):
                ch = raw[i]
                if ch == "'" and not in_dquote:
                    in_squote = not in_squote
                elif ch == '"' and not in_squote:
                    in_dquote = not in_dquote
                elif ch == "#" and not in_squote and not in_dquote:
                    # Inline comment — chop it off (must be preceded by
                    # whitespace OR be the entire content).
                    if i == 0 or raw[i - 1].isspace():
                        raw = raw[:i]
                        break
                i += 1
            out_lines.append(raw)
        return "\n".join(out_lines)

    @staticmethod
    def _key_is_consumed(key: str, script_text: str, workflow_text: str) -> bool:
        """Structural check: key is read by an actual consumer pattern.

        Per PR #1152 — the previous `key in text` check matched
        comments and docstrings, so a key mentioned only in a doc block
        looked "consumed". Match the executable read shapes we
        actually use:

          1. `jq -r '.<key>'`              (workflow + script)
          2. `jq -r '.<key> // ...'`       (script default-handling)
          3. `read_config_value <key>`     (script helper)

        That covers every real read site without false positives from
        prose mentions. If a new consumer pattern is added, add it
        here; the test will fail until the matcher and the consumer
        agree.
        """
        for text in (script_text, workflow_text):
            exec_text = ConfigKeysAreConsumed._executable_lines(text)
            # Pattern 1/2: jq -r '.<key>' or jq -r '.<key> // ...'
            jq_pattern = re.compile(
                rf"jq\s+-r\s+'\.{re.escape(key)}\b",
            )
            if jq_pattern.search(exec_text):
                return True
            # Pattern 3: read_config_value <key>
            helper_pattern = re.compile(
                rf"\bread_config_value\s+{re.escape(key)}\b",
            )
            if helper_pattern.search(exec_text):
                return True
        return False

    def test_every_config_key_has_a_consumer(self) -> None:
        with CONFIG.open(encoding="utf-8") as f:
            cfg = json.load(f)
        script_text = SCRIPT.read_text(encoding="utf-8")
        workflow_text = self.WORKFLOW.read_text(encoding="utf-8")
        unread = []
        for key in cfg.keys():
            # Documentation-only keys (matching the `_comment` pattern)
            # are exempt — they exist for readers, not consumers.
            if key.startswith("_"):
                continue
            if self._key_is_consumed(key, script_text, workflow_text):
                continue
            unread.append(key)
        self.assertEqual(
            unread, [],
            f"coverage_config.json contains unread key(s) {unread!r} — "
            f"silent no-op per #1052. Either wire the key into "
            f"tools/scripts/local_diff_cover.sh / .github/workflows/coverage.yml "
            f"as `jq -r '.<key>' ...` or `read_config_value <key>`, "
            f"remove it, or rename it with a leading underscore "
            f"(e.g. `_meta`) if it is documentation-only metadata. "
            f"NOTE: a comment-only mention does NOT count as consumed "
            f"(see PR #1152).",
        )

    def test_comment_only_mention_does_not_count_as_consumed(self) -> None:
        # Belt-and-suspenders for the methodology fix: a key that
        # appears ONLY inside a comment or a doc-string must not be
        # treated as consumed. We synthesise a couple of fake script
        # texts and confirm the new structural matcher rejects them.
        comment_only_script = (
            "#!/bin/bash\n"
            "# This script does not actually read foo_phantom_key.\n"
            "# But it mentions foo_phantom_key in a comment — should NOT count.\n"
            "echo hello\n"
        )
        comment_only_workflow = (
            "name: ci\n"
            "jobs:\n"
            "  test:\n"
            "    # foo_phantom_key is not used here either.\n"
            "    runs-on: ubuntu-latest\n"
        )
        self.assertFalse(
            self._key_is_consumed(
                "foo_phantom_key", comment_only_script, comment_only_workflow,
            ),
            "comment-only mention of a key was treated as consumed; "
            "the structural matcher must skip comment lines.",
        )

    def test_real_consumer_patterns_are_recognised(self) -> None:
        # Confirm the matcher accepts the read shapes we actually use.
        jq_script = (
            "#!/bin/bash\n"
            "T=$(jq -r '.diff_coverage_fail_under' \"${CONFIG_JSON}\")\n"
        )
        helper_script = (
            "#!/bin/bash\n"
            "B=\"$(read_config_value compare_branch)\"\n"
        )
        jq_default_script = (
            "#!/bin/bash\n"
            "mapfile -t E < <(jq -r '.diff_cover_excludes // [] | .[]' \"${CONFIG_JSON}\")\n"
        )
        for label, script_text in (
            ("jq -r", jq_script),
            ("read_config_value", helper_script),
            ("jq -r with //", jq_default_script),
        ):
            with self.subTest(label):
                self.assertTrue(
                    self._key_is_consumed(
                        "diff_coverage_fail_under" if "fail_under" in script_text
                        else ("compare_branch" if "compare_branch" in script_text
                              else "diff_cover_excludes"),
                        script_text, "",
                    ),
                    f"matcher missed real consumer pattern: {label}",
                )

    def test_silent_noop_filter_keys_stay_removed(self) -> None:
        """Belt-and-suspenders: explicit reject for the two keys that
        triggered #1052. Even if a future change adds them back AND
        wires them up partially, this test forces the contributor to
        revisit the audit and decide intentionally."""
        with CONFIG.open(encoding="utf-8") as f:
            cfg = json.load(f)
        for ghost in ("filters", "exclude_filters"):
            self.assertNotIn(
                ghost, cfg,
                f"coverage_config.json must not define `{ghost}` — these "
                f"keys were a silent no-op (#1052). Source-set filtering "
                f"belongs in COVERAGE_IGNORE_REGEX (local_diff_cover.sh / "
                f"scripts/run_coverage.sh), not in this JSON. If you have "
                f"a genuine reason to wire one of these in, update this "
                f"test and link the new design.",
            )


class ObjectDiscoveryParityTests(unittest.TestCase):
    """local_diff_cover.sh must mirror run_coverage.sh's object-set passes.

    Anti-drift guard for #919: the local mirror previously only added
    build/test/* binaries to llvm-cov, so coverage data from CLI
    shell-out tests (cmd_coverage.cpp, cmd_loop.cpp, anything reached
    via pulp-cli / pulp-standalone / pulp-inspect) never propagated.
    The fix lifts run_coverage.sh's wider find passes; this test fails
    if either side drops one.
    """

    REQUIRED_FIND_ROOTS = [
        # (substring that must appear in the script, human description)
        ('"${BUILD_DIR}/test"', "test executables"),
        ("libpulp-*.a", "first-party static archives (Unix)"),
        ("pulp-*.lib", "first-party static archives (Windows)"),
        ('"${BUILD_DIR}/tools"', "non-test executables (CLI / standalone)"),
        ('"${BUILD_DIR}/inspect"', "non-test executables (inspector)"),
        ('"${BUILD_DIR}/bindings"', "loadable first-party modules"),
    ]

    def test_local_script_includes_all_object_roots(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        for needle, desc in self.REQUIRED_FIND_ROOTS:
            self.assertIn(
                needle, text,
                f"local_diff_cover.sh missing object-discovery for {desc} "
                f"({needle!r}); without it llvm-cov drops coverage from "
                f"that surface — see #919.",
            )

    def test_ci_script_still_includes_all_object_roots(self) -> None:
        # If the CI script ever drops one of these, the local mirror is
        # the wrong place to keep it — fix CI first, then update both.
        if not CI_SCRIPT.exists():
            self.skipTest(f"CI script not present: {CI_SCRIPT}")
        text = CI_SCRIPT.read_text(encoding="utf-8")
        for needle, desc in self.REQUIRED_FIND_ROOTS:
            self.assertIn(
                needle, text,
                f"scripts/run_coverage.sh missing object-discovery for "
                f"{desc} ({needle!r}); local_diff_cover.sh mirrors this "
                f"surface set, so dropping it here desyncs both lanes.",
            )

    def test_test_binaries_are_discovered_before_static_archives(self) -> None:
        """Duplicate maps must let executed test binaries win.

        Production files linked into both libpulp-*.a and a test executable
        can otherwise report the archive's zero-hit map even when CTest
        exercised the code. The CI and local scripts should keep test
        binaries first, then archive-only maps.
        """

        for path in (SCRIPT, CI_SCRIPT):
            text = path.read_text(encoding="utf-8")
            archive_idx = text.index("libpulp-*.a")
            tests_idx = text.index('"${BUILD_DIR}/test"')
            self.assertLess(
                tests_idx,
                archive_idx,
                f"{path} must discover test binaries before static archives",
            )


class TargetedCtestTests(unittest.TestCase):
    """Targeted local diff-cover runs must also limit the ctest pass."""

    def test_script_supports_ctest_regex_selector(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            "PULP_DIFF_COVER_CTEST_REGEX",
            text,
            "local_diff_cover.sh needs an env selector so focused parser "
            "coverage runs don't execute the entire CTest registry.",
        )
        self.assertIn(
            'run_coverage_ctest "${BUILD_DIR}" "${PULP_DIFF_COVER_CTEST_REGEX:-}"',
            text,
            "local_diff_cover.sh must pass the regex through its shared "
            "label-filtered CTest helper.",
        )
        self.assertIn(
            'args+=(-R "${test_regex}")',
            text,
            "run_coverage_ctest must pass the selector through ctest -R.",
        )

    def test_profraw_cleanup_does_not_expand_a_large_glob(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            'find "${PROFRAW_DIR}" -name \'*.profraw\' -type f -delete',
            text,
            "local_diff_cover.sh must delete stale profraw files via find so "
            "a previous full run with thousands of profiles cannot hit ARG_MAX.",
        )
        self.assertNotIn(
            'rm -f "${PROFRAW_DIR}"/*.profraw',
            text,
            "rm over a profraw glob fails with 'Argument list too long' after "
            "large full-suite coverage runs.",
        )

    def test_profraw_pattern_is_per_process(self) -> None:
        """One profile per process, with a merge pool inside it.

        The earlier `%{DIFF_COVER_TEST_JOBS}m` pool was chosen to stop parallel exits
        corrupting a single shared `%m` file, and it did — but an N-file pool is
        shared by every binary writing into the directory, and profiles with
        different counter layouts cannot merge into one file. ctest runs
        hundreds of different test binaries, so all but a handful were silently
        discarded: a full run left seven profraw files, and the gate reported
        71% where the same tests measured 91% serially. The number moved DOWN
        when coverage was added, which is how it surfaced.

        `%p-%m` keeps each process isolated, so the original corruption cannot
        recur, and removes the cross-binary collision entirely.
        """
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            'LLVM_PROFILE_FILE="${PROFRAW_DIR}/pulp-%p-%m.profraw"',
            text,
            "local_diff_cover.sh should give each test process its own merge-enabled "
            "profile; a pool shared across binaries discards most of them.",
        )
        self.assertNotIn(
            'pulp-%m.profraw"',
            text,
            "a single shared profile is corrupted by parallel exits.",
        )
        self.assertNotIn(
            "m.profraw" if False else 'pulp-%${DIFF_COVER_TEST_JOBS}m.profraw',
            text,
            "an N-file pool is shared across binaries, so profiles with "
            "different counter layouts cannot merge and are dropped.",
        )

    def test_merge_tolerates_isolated_bad_shards_but_has_a_mass_guard(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("--failure-mode=all", text)
        self.assertIn('INVALID_PROFILE_SHARDS}" -gt 25', text)
        self.assertIn("INVALID_PROFILE_SHARDS * 100", text)
        self.assertIn("PROFILE_SHARDS * 5", text)

    def test_profile_merge_uses_one_input_file_not_overwriting_xargs_batches(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('PROFILE_LIST="${BUILD_DIR}/coverage/profraw-files.txt"', text)
        self.assertIn('--input-files="${profile_list}" -o "${profdata}"', text)
        self.assertNotIn(
            "xargs -0 llvm-profdata merge",
            text,
            "xargs splits a full profile set across argv-sized batches; each "
            "batch overwrites the same profdata output and drops earlier hits",
        )

    def test_profile_merge_preserves_all_spaced_comma_path_shards(self) -> None:
        """Native input lists merge every controlled shard despite parent-path punctuation."""
        compiler = shutil.which("clang")
        profdata = shutil.which("llvm-profdata")
        if profdata is None and shutil.which("xcrun"):
            xcrun = subprocess.run(
                ["xcrun", "-f", "llvm-profdata"],
                capture_output=True,
                text=True, encoding="utf-8"
            )
            if xcrun.returncode == 0:
                profdata = xcrun.stdout.strip()
        if compiler is None or profdata is None:
            self.skipTest("clang and llvm-profdata are required by the coverage gate")

        with tempfile.TemporaryDirectory(prefix="pulp profile, shards ") as raw:
            root = pathlib.Path(raw)
            source = root / "profile_fixture.c"
            binary = root / "profile_fixture"
            source.write_text("int main(void) { return 0; }\n", encoding="utf-8")
            subprocess.run(
                [compiler, "-fprofile-instr-generate", str(source), "-o", str(binary)],
                check=True,
                capture_output=True,
                text=True, encoding="utf-8"
            )

            profiles = root / "raw profiles"
            profiles.mkdir()
            for name in ("pulp-one.profraw", "pulp-two.profraw"):
                env = os.environ.copy()
                env["LLVM_PROFILE_FILE"] = str(profiles / name)
                subprocess.run([str(binary)], env=env, check=True)
            # llvm-profdata must warn about — and continue past — an isolated
            # malformed shard. Keep the managed prefix so it exercises the
            # exact list discovery path rather than an arbitrary file glob.
            (profiles / "pulp-malformed.profraw").write_bytes(b"not a profile")

            profile_list = root / "coverage files.txt"
            merged = root / "merged.profdata"
            merge_log = root / "merge.log"
            env = os.environ.copy()
            env["PULP_DIFF_COVER_LIB_ONLY"] = "1"
            env["PATH"] = f"{pathlib.Path(profdata).parent}{os.pathsep}{env['PATH']}"
            result = subprocess.run(
                [
                    "bash",
                    "-c",
                    f'source "{SCRIPT}"\n'
                    'merge_coverage_profiles "$1" "$2" "$3" "$4"',
                    "bash",
                    str(profiles),
                    str(profile_list),
                    str(merged),
                    str(merge_log),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=30, encoding="utf-8"
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(
                profile_list.read_text(encoding="utf-8").splitlines(),
                ["./pulp-malformed.profraw", "./pulp-one.profraw", "./pulp-two.profraw"],
                "the generated input list must contain every controlled relative shard",
            )
            log = merge_log.read_text(encoding="utf-8")
            warnings = re.findall(r"^(?:warning|error): .*\.profraw:", log, re.MULTILINE)
            self.assertEqual(warnings, ["warning: ./pulp-malformed.profraw:"], log)

            shown = subprocess.run(
                [profdata, "show", "--all-functions", "--counts", str(merged)],
                check=True,
                capture_output=True,
                text=True, encoding="utf-8"
            )
            self.assertRegex(shown.stdout, r"(?s)main:.*?Function count: 2")


class RequiredGateCtestSelectionTests(unittest.TestCase):
    """The local coverage lane runs ordinary tests and excludes slow work."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.test_dir = pathlib.Path(self.tmp.name)
        python = str(pathlib.Path(os.sys.executable)).replace("\\", "\\\\").replace(
            '"', '\\"'
        )
        (self.test_dir / "CTestTestfile.cmake").write_text(
            f'add_test([=[ordinary-coverage-smoke]=] "{python}" "-c" '
            '"raise SystemExit(0)")\n'
            "set_tests_properties([=[ordinary-coverage-smoke]=] PROPERTIES "
            'LABELS "coverage")\n'
            f'add_test([=[slow-platform-smoke]=] "{python}" "-c" '
            '"raise SystemExit(1)")\n'
            "set_tests_properties([=[slow-platform-smoke]=] PROPERTIES "
            'LABELS "slow")\n'
            f'add_test([=[OSC-WT worst alias swept to the top of every band]=] "{python}" "-c" '
            '"raise SystemExit(1)")\n', encoding="utf-8"
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run_fixture(
        self, label_exclude: str | None = None
    ) -> subprocess.CompletedProcess:
        env = os.environ.copy()
        env["PULP_DIFF_COVER_LIB_ONLY"] = "1"
        if label_exclude is None:
            env.pop("PULP_DIFF_COVER_CTEST_LABEL_EXCLUDE", None)
        else:
            env["PULP_DIFF_COVER_CTEST_LABEL_EXCLUDE"] = label_exclude
        return subprocess.run(
            [
                "bash",
                "-c",
                f'source "{SCRIPT}"\nrun_coverage_ctest "{self.test_dir}"',
            ],
            env=env,
            capture_output=True,
            text=True,
            timeout=30, encoding="utf-8"
        )

    def test_default_selection_runs_ordinary_and_excludes_slow(self) -> None:
        result = self._run_fixture()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("ordinary-coverage-smoke", result.stdout)
        self.assertNotIn(
            "slow-platform-smoke",
            result.stdout,
            "the local diff-coverage lane selected a slow platform smoke",
        )
        self.assertNotIn(
            "OSC-WT worst alias swept to the top of every band",
            result.stdout,
            "local diff coverage bypassed the shared name exclusion policy",
        )

    def test_local_and_full_coverage_source_the_same_policy(self) -> None:
        local = SCRIPT.read_text(encoding="utf-8")
        full = CI_SCRIPT.read_text(encoding="utf-8")
        self.assertIn("scripts/coverage_ctest_policy.sh", local)
        self.assertIn("coverage_ctest_policy.sh", full)

    def test_local_ctest_uses_bounded_parallelism_and_timeout(self) -> None:
        with tempfile.TemporaryDirectory() as fake_bin_raw:
            fake_bin = pathlib.Path(fake_bin_raw)
            fake_ctest = fake_bin / "ctest"
            fake_ctest.write_text(
                "#!/usr/bin/env bash\nprintf '%s\\n' \"$@\"\n",
                encoding="utf-8",
            )
            fake_ctest.chmod(0o755)
            env = os.environ.copy()
            env["PULP_DIFF_COVER_LIB_ONLY"] = "1"
            env["PULP_DIFF_COVER_TEST_JOBS"] = "3"
            env["PULP_DIFF_COVER_CTEST_TIMEOUT"] = "77"
            env["PATH"] = f"{fake_bin}{os.pathsep}{env['PATH']}"
            result = subprocess.run(
                [
                    "bash",
                    "-c",
                    f'source "{SCRIPT}"\nrun_coverage_ctest "{self.test_dir}"',
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=30, encoding="utf-8"
            )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = result.stdout.splitlines()
        self.assertEqual(args[args.index("--parallel") + 1], "3")
        self.assertEqual(args[args.index("--timeout") + 1], "77")

    def test_negative_control_fails_when_slow_exclusion_is_removed(self) -> None:
        result = self._run_fixture("__matches_no_test_label__")
        self.assertNotEqual(
            result.returncode,
            0,
            "the fixture cannot detect selection of the intentionally failing "
            "slow test, so the exclusion proof would be a false positive",
        )
        self.assertIn("slow-platform-smoke", result.stdout)


class CoverageConfigureTests(unittest.TestCase):
    """Coverage configure should stay headless-safe on non-Skia worktrees."""

    def test_local_diff_cover_disables_gpu_examples(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            "-DPULP_ENABLE_GPU=OFF",
            text,
            "local_diff_cover.sh must not require Skia/GPU examples before "
            "it can measure coverage for core/tooling diffs.",
        )
        self.assertIn(
            "-DPULP_BUILD_EXAMPLES=OFF",
            text,
            "local_diff_cover.sh should build tests, not example apps, for "
            "the local diff-cover gate.",
        )


class NativeDiffPreflightTests(unittest.TestCase):
    """Skip only diffs proven to contain no coverable native lines."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = _worktree_with_config(pathlib.Path(self._td.name), "wt", 999_999)
        (self.root / "tools" / "scripts" / "policy.py").write_text("VALUE = 1\n", encoding="utf-8")
        subprocess.run(["git", "add", "."], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "base"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

    def tearDown(self) -> None:
        self._td.cleanup()

    def _preflight(self) -> subprocess.CompletedProcess:
        return _run_script(
            self.root,
            {
                "PULP_DIFF_COVER_COMPARE_BRANCH": "base",
                "PULP_DIFF_COVER_PREFLIGHT_ONLY": "1",
            },
        )

    def test_python_policy_and_toml_changes_skip_before_disk_or_build(self) -> None:
        (self.root / "tools" / "scripts" / "policy.py").write_text("VALUE = 2\n", encoding="utf-8")
        shipyard = self.root / ".shipyard"
        shipyard.mkdir()
        (shipyard / "config.toml").write_text("enabled = true\n", encoding="utf-8")
        hooks = self.root / ".githooks"
        hooks.mkdir()
        (hooks / "pre-push").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        subprocess.run(["git", "add", "-N", ".githooks/pre-push"], cwd=self.root, check=True)
        spy_dir = self.root / "spy-bin"
        spy_dir.mkdir()
        marker = self.root / "expensive-command-ran"
        for command in ("df", "cmake", "ctest", "clang", "llvm-cov", "llvm-profdata"):
            shim = spy_dir / command
            shim.write_text(
                f"#!/bin/sh\necho {command} >> '{marker}'\nexit 97\n",
                encoding="utf-8",
            )
            shim.chmod(0o755)
        result = _run_script(
            self.root,
            {
                "PATH": f"{spy_dir}{os.pathsep}{os.environ['PATH']}",
                "PULP_DIFF_COVER_COMPARE_BRANCH": "base",
            },
        )
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        self.assertIn("no potentially coverable C/C++ lines", out)
        self.assertFalse(
            marker.exists(),
            f"preflight invoked an expensive/post-proof command: "
            f"{marker.read_text(encoding='utf-8') if marker.exists() else ''}",
        )

    def test_cpp_header_and_template_additions_retain_coverage(self) -> None:
        for relative in ("core/new.cpp", "core/new.hpp", "core/generated.hpp.in"):
            with self.subTest(relative=relative):
                path = self.root / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("inline int covered() { return 1; }\n", encoding="utf-8")
                subprocess.run(["git", "add", "-N", relative], cwd=self.root, check=True)
                result = self._preflight()
                self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
                subprocess.run(["git", "reset", "-q", "--", relative], cwd=self.root, check=True)
                path.unlink()

    def test_rename_and_deletion_retain_coverage_even_for_python(self) -> None:
        source = self.root / "tools" / "scripts" / "policy.py"
        renamed = source.with_name("policy_renamed.py")
        source.rename(renamed)
        renamed_result = self._preflight()
        self.assertEqual(
            renamed_result.returncode, 10,
            renamed_result.stdout + renamed_result.stderr,
        )
        renamed.rename(source)
        source.unlink()
        deleted_result = self._preflight()
        self.assertEqual(
            deleted_result.returncode, 10,
            deleted_result.stdout + deleted_result.stderr,
        )

    def test_unknown_and_extensionless_paths_retain_coverage(self) -> None:
        for relative in ("tools/scripts/policy.custom", "tools/scripts/README"):
            with self.subTest(relative=relative):
                path = self.root / relative
                path.write_text("opaque input\n", encoding="utf-8")
                subprocess.run(["git", "add", "-N", relative], cwd=self.root, check=True)
                result = self._preflight()
                self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
                subprocess.run(["git", "reset", "-q", "--", relative], cwd=self.root, check=True)
                path.unlink()

    def _write_rack_registration_cmake(self, *, command: str) -> pathlib.Path:
        path = self.root / "test" / "cmake" / "rack_portmap_tests.cmake"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            "if(Python3_Interpreter_FOUND)\n"
            "    foreach(_rack_safety_test IN ITEMS\n"
            "            source-index)\n"
            "        string(REPLACE \"-\" \"_\" _rack_safety_file "
            "\"${_rack_safety_test}\")\n"
            "        add_test(NAME rack-${_rack_safety_test}\n"
            f"            COMMAND {command}\n"
            "                    ${CMAKE_CURRENT_SOURCE_DIR}/../tools/rack/"
            "test_${_rack_safety_file}.py)\n"
            "        set_tests_properties(rack-${_rack_safety_test} PROPERTIES\n"
            "            LABELS \"rack;safety\"\n"
            "            TIMEOUT 60)\n"
            "    endforeach()\n"
            "endif()\n",
            encoding="utf-8",
        )
        return path

    def test_registration_only_python_cmake_change_skips_native_coverage(self) -> None:
        path = self._write_rack_registration_cmake(command="${Python3_EXECUTABLE}")
        subprocess.run(["git", "add", str(path.relative_to(self.root))], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add rack registrations"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        text = path.read_text(encoding="utf-8")
        path.write_text(text.replace("            source-index)",
                                     "            adjudicate-scenes\n"
                                     "            source-index)"), encoding="utf-8")
        result = self._preflight()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("registration-only Python CTest", result.stderr)

    def test_real_rack_registrar_accepts_a_python_test_registration(self) -> None:
        path = self.root / "test" / "cmake" / "rack_portmap_tests.cmake"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            (REPO_ROOT / "test" / "cmake" / "rack_portmap_tests.cmake").read_text(
                encoding="utf-8"
            ),
            encoding="utf-8",
        )
        subprocess.run(["git", "add", str(path.relative_to(self.root))], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add real rack registrar"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        text = path.read_text(encoding="utf-8")
        self.assertIn("            source-index)", text)
        path.write_text(text.replace("            source-index)",
                                     "            adjudicate-scenes\n"
                                     "            source-index)"), encoding="utf-8")
        result = self._preflight()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("registration-only Python CTest", result.stderr)

    def test_native_command_mutation_in_rack_registration_retains_coverage(self) -> None:
        path = self._write_rack_registration_cmake(command="${Python3_EXECUTABLE}")
        subprocess.run(["git", "add", str(path.relative_to(self.root))], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add rack registrations"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        self._write_rack_registration_cmake(command="$<TARGET_FILE:pulp-test-state>")
        result = self._preflight()
        self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
        self.assertIn("not safely registration-only", result.stderr)

    def test_build_command_in_rack_registration_retains_coverage(self) -> None:
        path = self._write_rack_registration_cmake(command="${Python3_EXECUTABLE}")
        subprocess.run(["git", "add", str(path.relative_to(self.root))], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add rack registrations"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        with path.open("a", encoding="utf-8") as handle:
            handle.write("add_executable(hidden_native hidden.cpp)\n")
        result = self._preflight()
        self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
        self.assertIn("not safely registration-only", result.stderr)

    def test_unstaged_safe_restore_cannot_hide_committed_native_cmake(self) -> None:
        path = self._write_rack_registration_cmake(command="${Python3_EXECUTABLE}")
        subprocess.run(["git", "add", str(path.relative_to(self.root))], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add rack registrations"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        safe = path.read_text(encoding="utf-8")
        with path.open("a", encoding="utf-8") as handle:
            handle.write("add_executable(hidden_native hidden.cpp)\n")
        subprocess.run(["git", "commit", "-qam", "add native build command"], cwd=self.root, check=True)
        path.write_text(safe, encoding="utf-8")

        result = self._preflight()
        self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
        self.assertIn("committed path", result.stderr)

    def test_unstaged_restore_cannot_hide_committed_native_change(self) -> None:
        native = self.root / "core" / "existing.cpp"
        native.parent.mkdir(parents=True, exist_ok=True)
        native.write_text("int value() { return 1; }\n", encoding="utf-8")
        subprocess.run(["git", "add", "core/existing.cpp"], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "add native base"], cwd=self.root, check=True)
        subprocess.run(["git", "branch", "-f", "base", "HEAD"], cwd=self.root, check=True)

        native.write_text("int value() { return 2; }\n", encoding="utf-8")
        subprocess.run(["git", "add", "core/existing.cpp"], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "change native source"], cwd=self.root, check=True)
        native.write_text("int value() { return 1; }\n", encoding="utf-8")

        result = self._preflight()
        self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
        self.assertIn("committed path core/existing.cpp", result.stderr)

    def test_remote_compare_ref_is_refreshed_before_skip(self) -> None:
        native = self.root / "core" / "existing.cpp"
        native.parent.mkdir(parents=True, exist_ok=True)
        native.write_text("int value() { return 1; }\n", encoding="utf-8")
        subprocess.run(["git", "add", "core/existing.cpp"], cwd=self.root, check=True)
        subprocess.run(["git", "commit", "-qm", "native A"], cwd=self.root, check=True)
        commit_a = subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=self.root, check=True,
            capture_output=True, text=True, encoding="utf-8"
        ).stdout.strip()

        remote = self.root.parent / "origin.git"
        subprocess.run(["git", "init", "-q", "--bare", str(remote)], check=True)
        subprocess.run(["git", "remote", "add", "upstream", str(remote)], cwd=self.root, check=True)
        subprocess.run(["git", "push", "-q", "upstream", "HEAD:main"], cwd=self.root, check=True)

        native.write_text("int value() { return 2; }\n", encoding="utf-8")
        subprocess.run(["git", "commit", "-qam", "native B"], cwd=self.root, check=True)
        subprocess.run(["git", "push", "-q", "upstream", "HEAD:main"], cwd=self.root, check=True)
        subprocess.run(["git", "switch", "-q", "-c", "feature"], cwd=self.root, check=True)
        native.write_text("int value() { return 1; }\n", encoding="utf-8")
        (self.root / "tools" / "scripts" / "policy.py").write_text("VALUE = 2\n", encoding="utf-8")
        subprocess.run(["git", "commit", "-qam", "revert native plus policy"], cwd=self.root, check=True)
        for compare_ref in ("upstream/main", "refs/remotes/upstream/main"):
            with self.subTest(compare_ref=compare_ref):
                subprocess.run(
                    ["git", "update-ref", "refs/remotes/upstream/main", commit_a],
                    cwd=self.root, check=True,
                )
                result = _run_script(
                    self.root,
                    {
                        "PULP_DIFF_COVER_COMPARE_BRANCH": compare_ref,
                        "PULP_DIFF_COVER_PREFLIGHT_ONLY": "1",
                    },
                )
                self.assertEqual(result.returncode, 10, result.stdout + result.stderr)

    def test_resolved_local_slash_branch_is_not_reinterpreted_as_remote(self) -> None:
        remote = self.root.parent / "upstream.git"
        subprocess.run(["git", "init", "-q", "--bare", str(remote)], check=True)
        subprocess.run(
            ["git", "remote", "add", "upstream", str(remote)],
            cwd=self.root,
            check=True,
        )
        subprocess.run(
            ["git", "branch", "upstream/localbase", "HEAD"],
            cwd=self.root,
            check=True,
        )
        (self.root / "tools" / "scripts" / "policy.py").write_text("VALUE = 2\n", encoding="utf-8")

        result = _run_script(
            self.root,
            {
                "PULP_DIFF_COVER_COMPARE_BRANCH": "upstream/localbase",
                "PULP_DIFF_COVER_PREFLIGHT_ONLY": "1",
            },
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("could not refresh", result.stderr)

    def test_failed_remote_refresh_conservatively_retains_coverage(self) -> None:
        subprocess.run(
            ["git", "remote", "add", "origin", str(self.root / "missing-origin.git")],
            cwd=self.root, check=True,
        )
        subprocess.run(
            ["git", "update-ref", "refs/remotes/origin/main", "HEAD"],
            cwd=self.root, check=True,
        )
        (self.root / "tools" / "scripts" / "policy.py").write_text("VALUE = 2\n", encoding="utf-8")
        result = _run_script(
            self.root,
            {
                "PULP_DIFF_COVER_COMPARE_BRANCH": "origin/main",
                "PULP_DIFF_COVER_PREFLIGHT_ONLY": "1",
            },
        )
        self.assertEqual(result.returncode, 10, result.stdout + result.stderr)
        self.assertIn("retaining coverage", result.stderr)

        full_result = _run_script(
            self.root,
            {"PULP_DIFF_COVER_COMPARE_BRANCH": "origin/main"},
        )
        self.assertEqual(full_result.returncode, 4, full_result.stdout + full_result.stderr)
        self.assertIn("refusing stale coverage", full_result.stderr)

    def test_mutation_misclassifying_cpp_makes_the_negative_control_fail(self) -> None:
        native = self.root / "core" / "new.cpp"
        native.parent.mkdir(parents=True, exist_ok=True)
        native.write_text("int covered() { return 1; }\n", encoding="utf-8")
        subprocess.run(["git", "add", "-N", "core/new.cpp"], cwd=self.root, check=True)
        script = self.root / "tools" / "scripts" / "local_diff_cover.sh"
        original = script.read_text(encoding="utf-8")
        self.assertIn('".c", ".cc", ".cpp", ".cxx"', original)
        self.assertIn('".css", ".html", ".js"', original)
        script.write_text(
            original
            .replace('".c", ".cc", ".cpp", ".cxx"', '".c", ".cc", ".cxx"')
            .replace('".css", ".html", ".js"', '".cpp", ".css", ".html", ".js"'), encoding="utf-8"
        )
        mutated = self._preflight()
        self.assertEqual(
            mutated.returncode, 0,
            "mutation control did not change the verdict; the native-source "
            "negative control cannot detect a weakened suffix classifier",
        )


class ImporterCoverageAutoInclusionTests(unittest.TestCase):
    """Importer CLI test targets are wired into the targeted diff-cover lane.

    The framework-importer SDK CLI helpers (tools/cli/import_*.cpp,
    importer_install.cpp, tool_registry.cpp) are in the measured diff-coverage
    surface but are exercised by pure-in-process Catch2 tests whose binaries
    compile those .cpp files directly. Those cases use lowercase Catch2 titles
    ("import emit …", "tool registry …", "sha256 …", "install from …") that no
    `-R Import` regex matches, so a targeted local_diff_cover.sh run narrowed by
    PULP_DIFF_COVER_CTEST_REGEX silently dropped them and the diff-cover gate
    reported 0% patch coverage on every importer PR. This locks the auto-
    inclusion in so the script can't regress back to the 0%-patch state.
    """

    REQUIRED_TARGETS = (
        "pulp-test-cli-import",
        "pulp-test-cli-import-emit",
        "pulp-test-cli-import-terms",
        "pulp-test-cli-tool-registry",
        "pulp-test-cli-importer-install",
    )

    def test_importer_test_targets_are_named(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        for target in self.REQUIRED_TARGETS:
            self.assertIn(
                target,
                text,
                f"local_diff_cover.sh must name the importer test target "
                f"{target!r} so a targeted importer build attributes its "
                f"in-process coverage (otherwise the diff-cover gate reads 0% "
                f"patch coverage on importer PRs).",
            )

    def test_importer_paths_trigger_auto_inclusion(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            "IMPORTER_COVERAGE_PATHS_REGEX",
            text,
            "local_diff_cover.sh must detect importer CLI source changes to "
            "decide when to add the importer test targets.",
        )
        # The detection must cover the helper TUs the tests actually link.
        for token in ("import_", "importer_install", "tool_registry"):
            self.assertIn(
                token,
                text,
                f"importer path-detection regex must include {token!r}.",
            )

    def test_importer_ctest_pass_is_case_correct(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            "IMPORTER_COVERAGE_CTEST_REGEX",
            text,
            "local_diff_cover.sh must define the importer ctest case regex.",
        )
        # The Catch2 case titles are lowercase — guard against an uppercase
        # regex that matches nothing (the original 0%-patch root cause).
        self.assertIn("import ", text)
        self.assertIn("tool registry ", text)
        self.assertIn("sha256 ", text)

    def test_importer_diff_detection_includes_working_tree(self) -> None:
        # diff-cover measures "<base>...HEAD plus staged and unstaged
        # changes", so a working-tree-only edit to an importer file (the
        # common pre-push case) must still trip auto-inclusion. Assert the
        # script unions a working-tree diff, not only the committed range.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            'git diff --name-only --cached "${COMPARE_BRANCH}"',
            text,
            "importer detection must include staged changes.",
        )
        self.assertIn(
            'git diff --name-only "${COMPARE_BRANCH}"',
            text,
            "importer detection must include unstaged working-tree changes "
            "so a pre-push importer edit is detected before it is committed.",
        )


class DiffCoverExcludeContractTests(unittest.TestCase):
    """Locks in the diff_cover_excludes pattern + flag-shape contract.

    Anti-drift for the latent bug surfaced on PR #1005: every entry in
    `diff_cover_excludes` was a silent no-op since #919. Two compounding
    causes:

      1. PATTERN MATCHING — diff-cover's `--exclude` matches via fnmatch
         against the file's basename and absolute path only; literal
         relative paths like `tools/cli/cmd_loop.cpp` match neither and
         do nothing. Entries must be a basename (no slash) or a glob.
      2. ARGPARSE OVERWRITE — diff-cover's `--exclude` is `nargs='+'`
         with default action; repeated `--exclude=foo --exclude=bar`
         keeps only the LAST entry. Both the local script and the
         workflow must splat all entries under a single `--exclude
         val1 val2 ...` flag, not a per-entry `--exclude=PATH` loop.

    These tests make the next regression load.
    """

    WORKFLOW = REPO_ROOT / ".github" / "workflows" / "coverage.yml"

    def test_local_script_uses_single_exclude_flag_form(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        # Old broken shape — must NOT appear:
        self.assertNotIn(
            '("--exclude=${excl}")', text,
            "local_diff_cover.sh appends --exclude=PATH per entry; "
            "argparse nargs='+' silently keeps only the last one. "
            "Build a list and splat under a single --exclude flag.",
        )
        # New shape: collect entries into EXCLUDE_LIST then pass under one --exclude.
        self.assertIn(
            '"--exclude" "${EXCLUDE_LIST[@]}"', text,
            "local_diff_cover.sh must build the diff-cover invocation "
            "with all excludes under a single --exclude flag (multi-value), "
            "not as repeated --exclude=PATH flags.",
        )

    def test_workflow_uses_single_exclude_flag_form(self) -> None:
        text = self.WORKFLOW.read_text(encoding="utf-8")
        # Old broken shape:
        self.assertNotIn(
            '"--exclude=$e"', text,
            ".github/workflows/coverage.yml appends --exclude=PATH per entry; "
            "argparse nargs='+' silently keeps only the last one. "
            "Splat all entries under a single --exclude flag instead.",
        )
        # New shape:
        self.assertIn(
            '("--exclude" "${EXCLUDES[@]}")', text,
            ".github/workflows/coverage.yml must build the diff-cover "
            "invocation with all excludes under a single --exclude flag.",
        )

    def test_diff_cover_exclude_patterns_match_via_basename_or_glob(self) -> None:
        """Each `diff_cover_excludes` entry must be either a basename
        (no slash) or contain a glob character (`*`). Literal relative
        paths like `tools/cli/cmd_loop.cpp` don't match diff-cover's
        fnmatch-against-basename-or-abspath check and silently exclude
        nothing."""
        with CONFIG.open(encoding="utf-8") as f:
            config = json.load(f)
        excludes = config.get("diff_cover_excludes", [])
        self.assertIsInstance(excludes, list)
        for pattern in excludes:
            is_basename = "/" not in pattern
            is_glob = "*" in pattern
            self.assertTrue(
                is_basename or is_glob,
                f"diff_cover_excludes entry {pattern!r} is a literal "
                f"relative path; diff-cover's --exclude won't match it "
                f"(fnmatch checks basename + absolute path only). "
                f"Use a basename like 'cmd_loop.cpp' or a glob like "
                f"'**/cmd_loop.cpp' instead.",
            )


def _fake_worktree(tmp: pathlib.Path, name: str) -> pathlib.Path:
    """Stage a <root>/tools/scripts/local_diff_cover.sh copy and return <root>.

    The script derives every path it owns from its own location, so a copy in a
    throwaway tree behaves like a real worktree without a checkout or a build.
    """
    root = tmp / name
    (root / "tools" / "scripts").mkdir(parents=True)
    (root / "tools" / "ci").mkdir(parents=True)
    (root / "scripts").mkdir(parents=True)
    dest = root / "tools" / "scripts" / "local_diff_cover.sh"
    dest.write_text(SCRIPT.read_text(encoding="utf-8"), encoding="utf-8")
    (root / "tools" / "scripts" / "diff_cover_targets.py").write_text(
        (SCRIPT.parent / "diff_cover_targets.py").read_text(encoding="utf-8"), encoding="utf-8"
    )
    (root / "scripts" / "coverage_ctest_policy.sh").write_text(
        CTEST_POLICY.read_text(encoding="utf-8"), encoding="utf-8"
    )
    governor = root / "tools" / "ci" / "governed-build.sh"
    governor.write_text(GOVERNED_BUILD.read_text(encoding="utf-8"), encoding="utf-8")
    governor.chmod(0o755)
    (root / "tools" / "scripts" / "gate_host_policy.sh").write_text(
        GATE_HOST_POLICY.read_text(encoding="utf-8"),
        encoding="utf-8",
    )
    return root


def _lib_eval(root: pathlib.Path, snippet: str, timeout: float = 30,
              env_extra: dict | None = None) -> subprocess.CompletedProcess:
    """Source the script in lib-only mode and run `snippet` against its helpers."""
    env = os.environ.copy()
    env["PULP_DIFF_COVER_LIB_ONLY"] = "1"
    env.pop("PULP_DIFF_COVER_HTML_REPORT", None)
    if env_extra:
        env.update(env_extra)
    script = root / "tools" / "scripts" / "local_diff_cover.sh"
    return subprocess.run(
        ["bash", "-c", f'source "{script}"\n{snippet}'],
        env=env, capture_output=True, text=True, timeout=timeout, cwd=root, encoding="utf-8"
    )


class StarvedHostSkipTests(unittest.TestCase):
    """The pre-push coverage build skips itself, loudly, on a starved host."""

    def _decide(self, probe: str, **env: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            governor = root / "tools" / "ci" / "governed-build.sh"
            governor.write_text(
                "#!/usr/bin/env bash\n"
                '[ "$1" = "--probe-jobs" ] && { echo "' + probe + '"; exit 0; }\n'
                "exit 99\n", encoding="utf-8"
            )
            governor.chmod(0o755)
            return _lib_eval(root, "if starved_host_skip; then echo rc=0; else echo rc=1; fi",
                             env_extra=env)

    def test_hook_opt_in_skips_at_the_floor(self) -> None:
        r = self._decide("jobs=2 grant=floor", PULP_DIFF_COVER_SKIP_WHEN_STARVED="1")
        self.assertIn("rc=0", r.stdout, r.stderr)
        self.assertIn("SKIPPED, NOT PASSED", r.stderr)
        self.assertIn("tools/scripts/local_diff_cover.sh", r.stderr)

    def test_control_a_fair_share_builds(self) -> None:
        r = self._decide("jobs=6 grant=agent-floor", PULP_DIFF_COVER_SKIP_WHEN_STARVED="1")
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertNotIn("SKIPPED", r.stderr)

    def test_direct_runs_never_skip(self) -> None:
        r = self._decide("jobs=1 grant=floor")
        self.assertIn("rc=1", r.stdout, r.stderr)

    def test_ignore_starvation_forces_the_build(self) -> None:
        r = self._decide("jobs=2 grant=floor", PULP_DIFF_COVER_SKIP_WHEN_STARVED="1",
                         PULP_DIFF_COVER_IGNORE_STARVATION="1")
        self.assertIn("rc=1", r.stdout, r.stderr)

    def test_unreadable_probe_builds_rather_than_skipping(self) -> None:
        r = self._decide("garbage", PULP_DIFF_COVER_SKIP_WHEN_STARVED="1")
        self.assertIn("rc=1", r.stdout, r.stderr)

    def test_skip_exits_four_before_any_build(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("if starved_host_skip; then\n    exit 4", text)
        self.assertLess(text.index("if starved_host_skip; then"),
                        text.index("require_free_disk \"${BUILD_DIR}\""))

    def test_hook_opts_in_and_reports_a_skip_not_a_pass(self) -> None:
        hook = (REPO_ROOT / ".githooks" / "pre-push").read_text(encoding="utf-8")
        self.assertIn("PULP_DIFF_COVER_SKIP_WHEN_STARVED=1", hook)
        self.assertIn('if [ "$_diff_cover_rc" -eq 4 ]; then', hook)
        self.assertIn("DIFF COVERAGE SKIPPED (host starved)", hook)


def _fake_tartci(directory: pathlib.Path, *lines: str, exit_code: int = 0) -> pathlib.Path:
    directory.mkdir(parents=True, exist_ok=True)
    tartci = directory / "tartci"
    body = "".join(f"echo {line}\n" for line in lines)
    tartci.write_text(f"#!/bin/sh\n{body}exit {exit_code}\n", encoding="utf-8")
    tartci.chmod(0o755)
    return tartci


def _policy_reserved(tartci: pathlib.Path | None, home: pathlib.Path | None = None,
                     path: str = "/usr/bin:/bin") -> bool:
    """Source gate_host_policy.sh alone and ask whether local builds are refused.

    HOME defaults to an empty directory, so a real ~/.local/bin/tartci on the
    machine running the tests never answers for the fixture.
    """
    with tempfile.TemporaryDirectory() as empty_home:
        env = {"PATH": path, "HOME": str(home or empty_home)}
        if tartci is not None:
            env["PULP_TARTCI_BIN"] = str(tartci)
        result = subprocess.run(
            ["/bin/bash", "--noprofile", "--norc", "-c",
             'source "$1"; if pulp_gate_host_builds_reserved; then echo "R $PULP_GATE_HOST_ROLE"; else echo L; fi',
             "_", str(GATE_HOST_POLICY)],
            env=env, capture_output=True, text=True, encoding="utf-8", timeout=30, check=True)
    return result.stdout.startswith("R")


class GateHostSkipTests(unittest.TestCase):
    """tartci gate hosts refuse local configure/build work; light hosts keep it."""

    def test_policy_reads_role_and_serves_gate_from_the_profile(self) -> None:
        cases = {
            ("dedicated-builder", "1"): True,     # m3
            ("dev-overflow", "1"): True,          # m5, m5s
            ("a-role-tartci-adds-later", "1"): True,
            ("", "1"): True,
            ("light", "1"): False,                # m1
            ("dedicated-builder", "0"): False,
        }
        with tempfile.TemporaryDirectory() as td:
            for (role, serves), reserved in cases.items():
                with self.subTest(role=role, serves=serves):
                    lines = ([f"TARTCI_ROLE={role}"] if role else []) + [f"TARTCI_SERVES_GATE={serves}"]
                    self.assertEqual(_policy_reserved(_fake_tartci(pathlib.Path(td), *lines)), reserved)

    def test_no_tartci_is_not_a_gate_host(self) -> None:
        self.assertFalse(_policy_reserved(None))

    def test_a_tartci_whose_profile_fails_is_reserved(self) -> None:
        # Fail closed: a broken tartci on a gate host must not unlock the builds.
        with tempfile.TemporaryDirectory() as td:
            base = pathlib.Path(td)
            cases = {
                "gate output, exit 1": _fake_tartci(
                    base / "a", "TARTCI_ROLE=dedicated-builder", "TARTCI_SERVES_GATE=1", exit_code=1),
                "light output, exit 1": _fake_tartci(
                    base / "b", "TARTCI_ROLE=light", "TARTCI_SERVES_GATE=1", exit_code=1),
                "no output, exit 3": _fake_tartci(base / "c", exit_code=3),
                "no SERVES_GATE line": _fake_tartci(base / "d", "TARTCI_ROLE=light"),
            }
            for name, tartci in cases.items():
                with self.subTest(name=name):
                    self.assertTrue(_policy_reserved(tartci))

    def test_tartci_in_local_bin_is_found_without_path(self) -> None:
        # tartci installs to ~/.local/bin; a stripped PATH must still find it.
        with tempfile.TemporaryDirectory() as td:
            home = pathlib.Path(td)
            _fake_tartci(home / ".local" / "bin", "TARTCI_ROLE=dev-overflow", "TARTCI_SERVES_GATE=1")
            self.assertTrue(_policy_reserved(None, home=home))
            # A PULP_TARTCI_BIN that does not exist cannot hide it.
            self.assertTrue(_policy_reserved(pathlib.Path("/nonexistent/tartci"), home=home))
            # Control: the same HOME with a light profile is allowed.
            _fake_tartci(home / ".local" / "bin", "TARTCI_ROLE=light", "TARTCI_SERVES_GATE=1")
            self.assertFalse(_policy_reserved(None, home=home))

    def test_tartci_on_path_is_found(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bindir = pathlib.Path(td) / "bin"
            _fake_tartci(bindir, "TARTCI_ROLE=dedicated-builder", "TARTCI_SERVES_GATE=1")
            self.assertTrue(_policy_reserved(None, path=f"{bindir}:/usr/bin:/bin"))

    def test_hostname_does_not_decide(self) -> None:
        source = "\n".join(
            line for line in GATE_HOST_POLICY.read_text(encoding="utf-8").splitlines()
            if not line.lstrip().startswith("#"))
        for probe in ("hostname", "scutil", "uname -n", "HOSTNAME"):
            self.assertNotIn(probe, source)

    def test_local_diff_cover_refuses_with_exit_4_on_a_gate_host(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            tartci = _fake_tartci(root, "TARTCI_ROLE=dev-overflow", "TARTCI_SERVES_GATE=1")
            env = dict(os.environ, PULP_TARTCI_BIN=str(tartci))
            env.pop("PULP_SKIP_DIFF_COVER", None)
            result = subprocess.run(["bash", str(root / "tools/scripts/local_diff_cover.sh")],
                                    cwd=root, env=env, capture_output=True, text=True,
                                    encoding="utf-8", timeout=30)
        self.assertEqual(result.returncode, 4, result.stderr)
        self.assertIn("[gate-host] REFUSED local diff-coverage configure/build", result.stderr)
        self.assertIn("TARTCI_ROLE=dev-overflow", result.stderr)
        self.assertIn("TARTCI_ROLE=light host (m1) or a disposable VM", result.stderr)

    def _run_hook(self, role: str, extra_env: dict | None = None,
                  failing_gate: bool = False) -> tuple[subprocess.CompletedProcess, bool]:
        """Run the real pre-push hook in a fixture whose diff-cover script is a sentinel."""
        with tempfile.TemporaryDirectory() as td:
            # Fixture paths are built from single components: a "tools/..."
            # literal would read to script_test_inputs.py as a repo input.
            root = pathlib.Path(td) / "wt"
            scripts = root / "tools" / "scripts"
            hooks = root / ".githooks"
            scripts.mkdir(parents=True)
            (hooks / "lib").mkdir(parents=True)
            shutil.copy2(PRE_PUSH, hooks / PRE_PUSH.name)
            # Files only: a run that imported a helper leaves __pycache__ here.
            for lib in (p for p in HOOK_LIB.iterdir() if p.is_file()):
                shutil.copy2(lib, hooks / "lib" / lib.name)
            shutil.copy2(GATE_HOST_POLICY, scripts / GATE_HOST_POLICY.name)
            ci = root / "tools" / "ci"
            ci.mkdir()
            shutil.copy2(GOVERNED_BUILD, ci / GOVERNED_BUILD.name)
            marker = pathlib.Path(td) / "diff-cover-ran"
            sentinel = scripts / SCRIPT.name
            sentinel.write_text('#!/bin/sh\n[ "${PULP_DIFF_COVER_PREFLIGHT_ONLY:-0}" != 1 ] || exit 10\n'
                                f"echo ran >> '{marker}'\n"
                                'echo CLAMP=$PULP_BUILD_JOBS/$CTEST_PARALLEL_LEVEL/$PULP_TARTCI_LEASE_HELD >&2\n', encoding="utf-8")
            sentinel.chmod(0o755)
            (scripts / "versioning.json").write_text("{}\n", encoding="utf-8")
            for stub in ("version_bump_check.py", "skill_sync_check.py"):
                (scripts / stub).write_text("raise SystemExit(0)\n", encoding="utf-8")
            git = ["git", "-C", str(root)]
            subprocess.run([*git, "init", "-q", "-b", "main"], check=True)
            subprocess.run([*git, "config", "user.email", "t@example.invalid"], check=True)
            subprocess.run([*git, "config", "user.name", "test"], check=True)
            (root / "README.md").write_text("fixture\n", encoding="utf-8")
            subprocess.run([*git, "add", "-A"], check=True)
            subprocess.run([*git, "commit", "-qm", "base"], check=True)
            subprocess.run([*git, "update-ref", "refs/remotes/origin/main", "HEAD"], check=True)
            subprocess.run([*git, "checkout", "-qb", "topic"], check=True)
            (root / "core").mkdir()
            (root / "core/a.cpp").write_text("int a() { return 1; }\n", encoding="utf-8")
            subprocess.run([*git, "add", "core/a.cpp"], check=True)
            subprocess.run([*git, "commit", "-qm", "change"], check=True)
            tartci = _fake_tartci(pathlib.Path(td), f"TARTCI_ROLE={role}", "TARTCI_SERVES_GATE=1")
            env = dict(os.environ, PULP_TARTCI_BIN=str(tartci), PULP_DISABLE_PREPUSH_GATES="1",
                       PULP_SKIP_PR_BATCH_ADVICE="1")
            for key in ("PULP_SKIP_DIFF_COVER", "PULP_DISABLE_PREPUSH_DIFF_COVER",
                        "PULP_SKIP_PREPUSH", "GIT_DIR", "GIT_WORK_TREE"):
                env.pop(key, None)
            if failing_gate:
                env.pop("PULP_DISABLE_PREPUSH_GATES", None)
                (scripts / "version_bump_check.py").write_text("raise SystemExit(1)\n", encoding="utf-8")
            env.update(extra_env or {})
            sha = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True, encoding="utf-8").strip()
            result = subprocess.run(
                ["bash", str(hooks / PRE_PUSH.name), "origin", "none"], cwd=root,
                input=f"refs/heads/topic {sha} refs/heads/topic {'0' * 40}\n",
                env=env, capture_output=True, text=True, encoding="utf-8", timeout=120)
            return result, marker.exists()

    def test_prepush_hook_refuses_diff_cover_on_a_gate_host(self) -> None:
        result, ran = self._run_hook("dedicated-builder")
        self.assertFalse(ran, result.stderr)
        self.assertIn("[gate-host] REFUSED pre-push diff-coverage configure/build", result.stderr)
        self.assertIn("TARTCI_ROLE=dedicated-builder", result.stderr)
        self.assertIn("Run tools/scripts/local_diff_cover.sh from", result.stderr)
        # The fixture demotes the merge-tree check (PULP_DISABLE_PREPUSH_GATES=1),
        # and the final line names every skipped item, so it never says clean.
        self.assertIn("[pre-push] gates passed except diff coverage: NOT CHECKED", result.stderr)
        self.assertIn("merge-tree script-state NOT CHECKED", result.stderr)
        self.assertNotIn("[pre-push] gates clean", result.stderr)

    def test_a_gate_host_with_nothing_else_skipped_still_says_clean_except_diff_cover(self) -> None:
        # Run the hook's verdict function with only diff coverage skipped.
        hook = PRE_PUSH.read_text(encoding="utf-8")
        start = hook.index("_prepush_final_verdict_line() {")
        func = hook[start:hook.index("\n}\n", start) + 3]
        result = subprocess.run(["bash", "-c", func + "\n_prepush_final_verdict_line\n"],
                                capture_output=True, text=True, encoding="utf-8",
                                env={"PATH": os.environ["PATH"], "_prepush_diff_cover_refused": "1"})
        self.assertIn("[pre-push] gates clean except diff coverage: NOT CHECKED", result.stderr)

    def test_gate_host_with_skip_diff_cover_reports_not_checked_and_allows_push(self) -> None:
        for knob in ("PULP_SKIP_DIFF_COVER", "PULP_DISABLE_PREPUSH_DIFF_COVER"):
            with self.subTest(knob=knob):
                result, ran = self._run_hook("dedicated-builder", {knob: "1"})
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertFalse(ran, result.stderr)
                self.assertIn("diff coverage: NOT CHECKED", result.stderr)
                self.assertNotIn("[gate-host] REFUSED", result.stderr)
                self.assertNotIn("blocking push", result.stderr)

    def test_gate_host_without_knobs_still_blocks_nothing_but_tells_the_human(self) -> None:
        result, _ = self._run_hook("dedicated-builder")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("[gate-host] REFUSED pre-push diff-coverage", result.stderr)

    def test_gate_host_with_knobs_still_blocks_on_another_failing_gate(self) -> None:
        # Negative control: the same fixture with a genuinely failing gate must block.
        result, _ = self._run_hook(
            "dedicated-builder",
            {"PULP_SKIP_DIFF_COVER": "1", "PULP_DISABLE_PREPUSH_DIFF_COVER": "1"},
            failing_gate=True)
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("blocking push", result.stderr)
        self.assertIn("is not the failure", result.stderr)

    def test_gate_host_without_knobs_and_another_failing_gate_blocks(self) -> None:
        result, _ = self._run_hook("dedicated-builder", failing_gate=True)
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("[gate-host] REFUSED", result.stderr)
        self.assertIn("blocking push", result.stderr)

    def test_control_prepush_hook_reaches_diff_cover_on_a_light_host(self) -> None:
        # Proves the fixture reaches the diff-cover call at all, so the refusal
        # test above cannot pass because the hook stopped earlier.
        result, ran = self._run_hook("light")
        self.assertTrue(ran, result.stderr)
        self.assertNotIn("[gate-host]", result.stderr)
        self.assertNotIn("NOT CHECKED (gate host", result.stderr)


class CoverageBuildGovernorTests(unittest.TestCase):
    """Every compiler phase in the mandatory local gate shares host capacity."""

    PHASES = {
        "normal": ('run_coverage_build "$BUILD_DIR"', []),
        "targeted": (
            'run_coverage_build "$BUILD_DIR" --target alpha beta',
            ["--target", "alpha", "beta"],
        ),
        "hosted-slot": (
            'run_coverage_build "$BUILD_DIR" --target slot-fixture host-tests',
            ["--target", "slot-fixture", "host-tests"],
        ),
    }

    def test_fixture_executes_from_the_fake_worktree(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            result = _lib_eval(root, "pwd")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                pathlib.Path(result.stdout.strip()).resolve(),
                root.resolve(),
                "governor fixtures must not create or remove live-build markers "
                "in the real checkout running this test",
            )

    def _run_phase(self, snippet: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as td:
            tmp = pathlib.Path(td)
            root = _fake_worktree(tmp, "wt")
            fake_bin = tmp / "bin"
            fake_bin.mkdir()
            cmake = fake_bin / "cmake"
            cmake.write_text(
                "#!/usr/bin/env bash\n"
                "printf 'parallel=%s\\n' \"${CMAKE_BUILD_PARALLEL_LEVEL:-unset}\"\n"
                "printf 'arg=%s\\n' \"$@\"\n",
                encoding="utf-8",
            )
            cmake.chmod(0o755)
            return _lib_eval(
                root,
                snippet,
                env_extra={
                    "PATH": f"{fake_bin}{os.pathsep}{os.environ['PATH']}",
                    "PULP_TARTCI_LEASES": "0",
                    "PULP_TARTCI_TASKPOLICY": "0",
                },
            )

    def test_normal_targeted_and_hosted_slot_builds_use_governor(self) -> None:
        for phase, (snippet, expected_tail) in self.PHASES.items():
            with self.subTest(phase):
                result = self._run_phase(snippet)
                self.assertEqual(
                    result.returncode, 0, result.stdout + result.stderr
                )
                self.assertRegex(result.stdout, r"(?m)^parallel=[1-9][0-9]*$")
                args = [
                    line.removeprefix("arg=")
                    for line in result.stdout.splitlines()
                    if line.startswith("arg=")
                ]
                self.assertGreaterEqual(len(args), 2, args)
                self.assertEqual(args[0], "--build")
                self.assertEqual(args[2:], expected_tail)
                self.assertFalse(
                    any(arg.startswith("-j") or arg == "--parallel" for arg in args),
                    f"{phase} overrode the governor's granted jobs: {args}",
                )
                self.assertIn("[governed-build]", result.stderr)

    def test_each_production_build_site_uses_the_shared_helper(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        for command in (
            'run_coverage_build "${BUILD_DIR}" --target "${BUILD_TARGETS[@]}"',
            'run_coverage_build "${BUILD_DIR}"',
            'run_coverage_build "${BUILD_DIR}" --target "${HOSTED_SLOT_COVERAGE_TARGETS[@]}"',
        ):
            self.assertIn(command, text)
        self.assertNotIn('cmake --build "${BUILD_DIR}"', text)
        self.assertNotIn('JOBS=$(command -v nproc', text)
        self.assertNotIn('-j"${JOBS}"', text)


class ReportPathTests(unittest.TestCase):
    """The HTML report path is per-worktree, not a shared $TMPDIR mailbox."""

    def test_report_path_is_not_a_shared_tmpdir_file(self) -> None:
        # A fixed name under $TMPDIR (which is per-USER) is the collision:
        # concurrent runs in other worktrees clobber it, and the loser reads
        # someone else's coverage as evidence for their own change.
        out = _lib_eval(REPO_ROOT, 'echo "$HTML_REPORT"').stdout.strip()
        tmpdir = os.environ.get("TMPDIR", "/tmp")
        # normpath collapses the `//` a trailing-slash $TMPDIR produces —
        # without it this compare silently passes against the very path it
        # is meant to reject.
        self.assertNotEqual(
            os.path.normpath(out),
            os.path.normpath(os.path.join(tmpdir, "diff-cover.html")),
            "report path is a fixed per-user $TMPDIR file — concurrent runs "
            "in other worktrees overwrite it",
        )

    def test_report_path_differs_between_worktrees(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = pathlib.Path(td)
            a = _lib_eval(_fake_worktree(tmp, "wt-a"), 'echo "$HTML_REPORT"')
            b = _lib_eval(_fake_worktree(tmp, "wt-b"), 'echo "$HTML_REPORT"')
        self.assertNotEqual(
            a.stdout.strip(), b.stdout.strip(),
            "two worktrees resolve the same report path — one run's report "
            "would overwrite the other's",
        )

    def test_report_path_is_under_the_worktree_build_cov(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            out = _lib_eval(root, 'echo "$HTML_REPORT"').stdout.strip()
        # build-cov is per-worktree, single-writer under the lock, and already
        # reclaimed by clean_build_cov.sh — so it leaves no tmp litter.
        self.assertTrue(
            out.startswith(str(root / "build-cov")),
            f"expected report under the worktree's build-cov, got {out!r}",
        )

    def test_report_path_env_override_is_honored(self) -> None:
        out = _lib_eval(
            REPO_ROOT, 'echo "$HTML_REPORT"',
            env_extra={"PULP_DIFF_COVER_HTML_REPORT": "/tmp/custom-report.html"},
        ).stdout.strip()
        self.assertEqual(out, "/tmp/custom-report.html")

    def test_script_prints_the_report_path_on_both_outcomes(self) -> None:
        # Whoever runs this needs to find the report it actually wrote — on a
        # pass and on a failure.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertEqual(
            text.count('HTML report: ${HTML_REPORT}'), 2,
            "the script must print the report path it wrote on both the "
            "pass and the fail path",
        )


class BuildCovLockTests(unittest.TestCase):
    """build-cov is single-writer: concurrent runs serialize, never interleave."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = _fake_worktree(pathlib.Path(self._td.name), "wt")
        self.lock = self.root / "build-cov.lock"

    def tearDown(self) -> None:
        self._td.cleanup()

    def test_release_is_armed_before_the_owner_pid_is_written(self) -> None:
        # Writing the pid can fail on its own (a full disk — build-cov
        # accumulates, and that is how it shows up here). Under `set -e` that
        # exits the script, so the trap must already be armed or the run
        # strands a pid-less lock no later run can prove is dead.
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertLess(
            text.index("trap release_build_cov_lock EXIT"),
            text.index('echo "$$" > "${BUILD_COV_LOCK}/pid"'),
            "the EXIT trap must be armed before the pid write that can fail",
        )

    def test_acquire_creates_lock_and_records_owner_pid(self) -> None:
        r = _lib_eval(self.root, 'acquire_build_cov_lock; cat "$BUILD_COV_LOCK/pid"')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout.strip(), r"^\d+$")

    def test_lock_is_released_on_normal_exit(self) -> None:
        r = _lib_eval(self.root, 'acquire_build_cov_lock; exit 0')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.lock.exists(), "EXIT trap did not release the lock")

    def test_lock_is_released_on_failing_exit(self) -> None:
        # A run that fails (coverage below threshold, a build error) must not
        # strand the lock and wedge the next run.
        r = _lib_eval(self.root, 'acquire_build_cov_lock; exit 1')
        self.assertEqual(r.returncode, 1)
        self.assertFalse(self.lock.exists(), "EXIT trap did not fire on failure")

    def test_second_run_waits_for_the_first(self) -> None:
        script = self.root / "tools" / "scripts" / "local_diff_cover.sh"
        env = os.environ.copy()
        env["PULP_DIFF_COVER_LIB_ONLY"] = "1"
        marker = self.root / "holder-done"

        # Holder takes the lock, sleeps, then releases via its EXIT trap.
        holder = subprocess.Popen(
            ["bash", "-c",
             f'source "{script}"\nacquire_build_cov_lock\nsleep 3\n'
             f'touch "{marker}"'],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
        )
        try:
            deadline = time.time() + 10
            while not self.lock.exists() and time.time() < deadline:
                time.sleep(0.05)
            self.assertTrue(self.lock.exists(), "holder never took the lock")

            waiter = subprocess.run(
                ["bash", "-c",
                 f'source "{script}"\nacquire_build_cov_lock\n'
                 f'test -f "{marker}" && echo SERIALIZED || echo RACED'],
                env=env, capture_output=True, text=True, timeout=30, encoding="utf-8"
            )
        finally:
            holder.communicate(timeout=15)

        self.assertIn("waiting for another diff-coverage run", waiter.stderr)
        self.assertIn(
            "SERIALIZED", waiter.stdout,
            "the second run proceeded while the first still held the lock — "
            "both would have written the same build-cov",
        )

    def test_stale_lock_from_a_dead_owner_is_reclaimed(self) -> None:
        # A run killed with SIGKILL never fires its EXIT trap. The lock it
        # leaves must not wedge every later run forever.
        dead = subprocess.Popen(["true"])
        dead.wait()
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text(str(dead.pid), encoding="utf-8")

        r = _lib_eval(self.root, 'acquire_build_cov_lock; echo ACQUIRED', timeout=30)
        self.assertIn("ACQUIRED", r.stdout, r.stderr)
        self.assertIn("reclaiming stale lock", r.stderr)

    @unittest.skipIf(os.geteuid() == 0, "root may signal every process")
    def test_a_live_owner_that_refuses_signals_is_not_reclaimed(self) -> None:
        # Process 1 is alive and belongs to root, so `kill -0 1` is refused.
        refused = subprocess.run(["kill", "-0", "1"], capture_output=True, check=False)
        self.assertNotEqual(refused.returncode, 0)
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text("1", encoding="utf-8")
        with self.assertRaises(subprocess.TimeoutExpired):
            _lib_eval(self.root, 'acquire_build_cov_lock; echo STOLE', timeout=6)
        self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), "1")

    def test_live_lock_is_not_reclaimed(self) -> None:
        # Reclaim must prove the owner is dead. This test process is alive, so
        # a run seeing our pid must wait, not steal the lock.
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text(str(os.getpid()), encoding="utf-8")

        with self.assertRaises(subprocess.TimeoutExpired):
            _lib_eval(self.root, 'acquire_build_cov_lock; echo STOLE', timeout=6)
        self.assertEqual(
            (self.lock / "pid").read_text(encoding="utf-8"), str(os.getpid()),
            "a live owner's lock was reclaimed",
        )


def _worktree_with_config(tmp: pathlib.Path, name: str,
                          min_free_gib: object) -> pathlib.Path:
    """A throwaway worktree whose coverage_config.json sets min_free_disk_gib."""
    root = _fake_worktree(tmp, name)
    (root / "tools" / "scripts" / "coverage_config.json").write_text(json.dumps({
        "diff_coverage_fail_under": 75,
        "compare_branch": "base",
        "min_free_disk_gib": min_free_gib,
    }), encoding="utf-8")
    subprocess.run(["git", "init", "-q", "-b", "main"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.email", "fixture@example.com"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.name", "Fixture"], cwd=root, check=True)
    (root / ".fixture-base").write_text("base\n", encoding="utf-8")
    subprocess.run(["git", "add", "."], cwd=root, check=True)
    subprocess.run(["git", "commit", "-qm", "fixture base"], cwd=root, check=True)
    subprocess.run(["git", "branch", "base"], cwd=root, check=True)
    # Keep full-script fixtures on the coverage-retained path so their disk,
    # dependency, and build-stage assertions are not short-circuited by the
    # non-native preflight that other tests exercise explicitly.
    native = root / "core" / "fixture.cpp"
    native.parent.mkdir(parents=True)
    native.write_text("int fixture() { return 1; }\n", encoding="utf-8")
    subprocess.run(["git", "add", "-N", "core/fixture.cpp"], cwd=root, check=True)
    return root


def _run_script(root: pathlib.Path, env_extra: dict | None = None,
                timeout: float = 120) -> subprocess.CompletedProcess:
    """Run the whole script (not lib-only) with cwd inside `root`.

    cwd matters: the script discovers git from cwd, so running it against a
    throwaway tree keeps its `git fetch` off the real repository.
    """
    env = os.environ.copy()
    env.pop("PULP_DIFF_COVER_LIB_ONLY", None)
    env.pop("PULP_SKIP_DIFF_COVER", None)
    env.pop("PULP_DIFF_COVER_MIN_FREE_GIB", None)
    # Fixtures own their compare authority. A pre-push hook exports its live
    # origin/main override into the CTest environment; inheriting it here
    # makes these throwaway repositories fetch an authority they deliberately
    # do not have instead of exercising their configured local base.
    env.pop("PULP_DIFF_COVER_COMPARE_BRANCH", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        ["bash", str(root / "tools" / "scripts" / "local_diff_cover.sh")],
        cwd=str(root), env=env, capture_output=True, text=True, timeout=timeout, encoding="utf-8"
    )


class DiskPreconditionTests(unittest.TestCase):
    """A full volume must fail fast and say `disk`, not fail slow and say `gate`.

    A coverage build writes tens of GB into build-cov. When the volume is
    already full the configure dies with its output redirected to /dev/null,
    and ~20 minutes later the pre-push hook prints `gate failure(s) above;
    blocking push` with the word "disk" nowhere in it — so the natural next
    move is to go debug the diff. These lock in the precondition that answers
    in milliseconds instead.
    """

    DISK_EXIT = 3
    # The literal a reader greps for when they suspect the disk.
    DISK_PHRASE = "free disk space"
    # Printed only by the coverage configure, i.e. the first expensive step.
    BUILD_MARKER = "=== Configuring coverage build in"

    # ── configuration ──────────────────────────────────────────────────────
    def test_config_declares_a_positive_min_free_disk_gib(self) -> None:
        with CONFIG.open(encoding="utf-8") as f:
            cfg = json.load(f)
        self.assertIn(
            "min_free_disk_gib", cfg,
            "coverage_config.json must carry the free-disk floor so the local "
            "gate and any future consumer read one value.",
        )
        self.assertIsInstance(cfg["min_free_disk_gib"], int)
        self.assertGreater(cfg["min_free_disk_gib"], 0)

    def test_script_reads_the_floor_from_the_config(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(
            "read_config_value min_free_disk_gib", text,
            "the floor must come from coverage_config.json, not a literal in "
            "the script — the JSON is the shared source of truth.",
        )

    def test_guard_runs_before_deps_lock_and_configure(self) -> None:
        # Ordering is the entire value of the check: after the lock or the
        # configure it saves nothing.
        text = SCRIPT.read_text(encoding="utf-8")
        guard = text.index('require_free_disk "${BUILD_DIR}"')
        for later, desc in (
            ("for tool in clang llvm-profdata llvm-cov", "dependency preflight"),
            ("acquire_build_cov_lock\n", "build-cov lock"),
            (self.BUILD_MARKER, "coverage configure"),
            ("cmake -S ", "cmake invocation"),
        ):
            self.assertLess(
                guard, text.index(later),
                f"the free-disk check must run before the {desc}",
            )

    # ── end to end: below the floor ────────────────────────────────────────
    def test_below_floor_exits_before_any_build(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 999_999)
            r = _run_script(root)
        self.assertEqual(
            r.returncode, self.DISK_EXIT,
            f"expected exit {self.DISK_EXIT} for a too-full volume; "
            f"got {r.returncode}\n{r.stdout}\n{r.stderr}",
        )
        self.assertNotIn(
            self.BUILD_MARKER, r.stdout + r.stderr,
            "the coverage configure started anyway — the check must precede it",
        )

    def test_fixture_authority_ignores_parent_compare_branch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 999_999)
            prior = os.environ.get("PULP_DIFF_COVER_COMPARE_BRANCH")
            os.environ["PULP_DIFF_COVER_COMPARE_BRANCH"] = "origin/main"
            try:
                r = _run_script(root)
            finally:
                if prior is None:
                    os.environ.pop("PULP_DIFF_COVER_COMPARE_BRANCH", None)
                else:
                    os.environ["PULP_DIFF_COVER_COMPARE_BRANCH"] = prior
        self.assertEqual(r.returncode, self.DISK_EXIT, r.stdout + r.stderr)
        self.assertNotIn(
            "fresh compare authority is unavailable", r.stdout + r.stderr,
            "the fixture must retain its configured local compare branch",
        )

    def test_message_names_disk_space_and_the_remedy(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 999_999)
            r = _run_script(root)
        out = r.stdout + r.stderr
        # The exact phrase someone searches for; an exit code alone would let
        # this regress into another silent "gate failure".
        self.assertIn(self.DISK_PHRASE, out)
        self.assertIn("NOT ENOUGH FREE DISK SPACE", out)
        self.assertIn("NOT a coverage or code problem", out)
        # It must name the actual numbers, the volume, and the way out.
        self.assertIn("required", out)
        self.assertIn("999999 GiB", out)
        self.assertIn("clean_build_cov.sh --yes", out)
        self.assertIn("PULP_DIFF_COVER_MIN_FREE_GIB", out)

    # ── end to end: above the floor ────────────────────────────────────────
    def test_sufficient_space_proceeds_past_the_guard(self) -> None:
        # The check must be a precondition, not a new failure mode: with the
        # floor satisfied the run continues to the next stage exactly as
        # before. "Next stage" is either the dependency preflight (on a
        # machine without the coverage toolchain) or the configure itself —
        # both prove the guard passed through, and neither is exit 3.
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 0)
            r = _run_script(root)
        out = r.stdout + r.stderr
        self.assertNotEqual(r.returncode, self.DISK_EXIT, out)
        self.assertNotIn(self.DISK_PHRASE, out)
        self.assertTrue(
            self.BUILD_MARKER in out or "missing required deps" in out,
            f"run stopped before reaching the stage after the guard:\n{out}",
        )

    # ── the override ───────────────────────────────────────────────────────
    def test_env_override_raises_the_floor_above_the_config(self) -> None:
        # The repo's own config says 15; only the env var can produce 4242.
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 1)
            r = _run_script(root, {"PULP_DIFF_COVER_MIN_FREE_GIB": "4242"})
        self.assertEqual(r.returncode, self.DISK_EXIT, r.stdout + r.stderr)
        self.assertIn("4242 GiB", r.stdout + r.stderr)

    def test_env_override_lowers_the_floor_below_the_config(self) -> None:
        # Same tree, same disk, config floor that WOULD block — the override
        # must be able to let it through, or it is not an override.
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 999_999)
            blocked = _run_script(root)
            allowed = _run_script(root, {"PULP_DIFF_COVER_MIN_FREE_GIB": "0"})
        self.assertEqual(blocked.returncode, self.DISK_EXIT)
        self.assertNotEqual(
            allowed.returncode, self.DISK_EXIT,
            "PULP_DIFF_COVER_MIN_FREE_GIB=0 did not disable the check",
        )

    def test_unparseable_override_is_rejected_with_a_clear_message(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _worktree_with_config(pathlib.Path(td), "wt", 1)
            r = _run_script(root, {"PULP_DIFF_COVER_MIN_FREE_GIB": "lots"})
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("invalid free-disk requirement", r.stderr)

    # ── the measurement itself ─────────────────────────────────────────────
    def test_guard_answers_both_ways_about_the_same_directory(self) -> None:
        # A check that only ever fires, or only ever passes, proves nothing.
        # Same directory, same disk, two floors, two answers.
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            probe = str(root)
            low = _lib_eval(root, f'require_free_disk "{probe}" 1; echo "rc=$?"')
            high = _lib_eval(
                root, f'rc=0; require_free_disk "{probe}" 999999 || rc=$?; echo "rc=$rc"')
        self.assertIn("rc=0", low.stdout, low.stderr)
        self.assertIn(f"rc={self.DISK_EXIT}", high.stdout, high.stderr)
        self.assertIn(self.DISK_PHRASE, high.stderr)

    def test_zero_disables_the_check_silently(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            r = _lib_eval(root, f'require_free_disk "{root}" 0; echo "rc=$?"')
        self.assertIn("rc=0", r.stdout, r.stderr)
        self.assertNotIn(self.DISK_PHRASE, r.stderr)

    def test_unmeasurable_free_space_does_not_block(self) -> None:
        # An instrument that cannot read must never block a push. With `df`
        # broken the run continues, with a note rather than a refusal.
        with tempfile.TemporaryDirectory() as td:
            tmp = pathlib.Path(td)
            root = _fake_worktree(tmp, "wt")
            shim = tmp / "bin"
            shim.mkdir()
            (shim / "df").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
            (shim / "df").chmod(0o755)
            r = _lib_eval(
                root, f'require_free_disk "{root}" 999999; echo "rc=$?"',
                env_extra={"PATH": f"{shim}:{os.environ['PATH']}"},
            )
        self.assertIn("rc=0", r.stdout, r.stderr)
        self.assertIn("could not measure free disk space", r.stderr)

    def test_stats_resolve_a_build_dir_that_does_not_exist_yet(self) -> None:
        # build-cov is absent on a first run, and `df` on a missing path
        # reports nothing — the check would silently no-op exactly when a
        # fresh, largest build is about to start.
        with tempfile.TemporaryDirectory() as td:
            root = _fake_worktree(pathlib.Path(td), "wt")
            absent = root / "build-cov"
            self.assertFalse(absent.exists())
            missing = _lib_eval(root, f'diff_cover_disk_stats "{absent}"')
            present = _lib_eval(root, f'diff_cover_disk_stats "{root}"')
        self.assertRegex(missing.stdout.strip(), r"^\d+\t.+$")
        self.assertEqual(
            missing.stdout.split("\t")[1], present.stdout.split("\t")[1],
            "a not-yet-created build dir must resolve to its ancestor's volume",
        )


class CallerLeaseTests(unittest.TestCase):
    def test_admission_placement_and_lost_lease(self):
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            (root / "bin").mkdir()
            for name, body in {
                "tartci": 'if [ "$1" = host-profile ]; then echo "TARTCI_ROLE=$ROLE"; '
                          'echo TARTCI_SERVES_GATE=1; echo TARTCI_AGENT_BUILD_CAP_CORES=${CAP:-2}; '
                          'elif [ "$RESPONSE" = timeout ]; then exec sleep 11; else echo "$RESPONSE"; fi',
                "ps": 'echo "42 stamp"',
                "ctest": 'printf "%s\\n" "$@"',
                "bin/leased-build": 'exit 0',
            }.items():
                script = root / name
                script.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8")
                script.chmod(0o755)
            row = dict(id="caller", pid=42, process_start_time="stamp",
                       lease_size_cores=2, build_class="background")
            env = dict(os.environ, PATH=f"{root}:/usr/bin:/bin", HOME=td,
                       PULP_TARTCI_BIN=str(root / "tartci"), LEASED_BUILD_ID="caller",
                       ROLE="dev-overflow", PULP_DIFF_COVER_LIB_ONLY="1")
            def run(command, **extra):
                return subprocess.run(["bash", "-c", 'set -e; source "$1"; ' + command,
                                       "_", str(SCRIPT)], env=dict(env, **extra),
                                      capture_output=True, text=True, timeout=30, encoding="utf-8")
            env["RESPONSE"] = json.dumps(dict(leases=[row]))
            good = run("run_coverage_ctest unused")
            self.assertEqual(good.returncode, 0, good.stderr)
            self.assertIn("--parallel\n2\n", good.stdout)
            hook, ran = GateHostSkipTests()._run_hook("dev-overflow", env)
            self.assertTrue(ran, hook.stderr)
            self.assertIn("CLAMP=2/2/1", hook.stderr)
            for change in (dict(build_class="interactive"), dict(process_start_time="")):
                bad = run("run_coverage_ctest unused", RESPONSE=json.dumps(dict(leases=[dict(row, **change)])))
                self.assertEqual(bad.returncode, 75, bad.stderr)
                self.assertNotIn("--parallel", bad.stdout)
            # A floor row has no build_class. A check row has both and compiles nothing.
            floor_row = {key: value for key, value in row.items() if key != "build_class"}
            for change, accepted in ((dict(floor=True), True), (dict(), False), (dict(floor="yes"), False),
                                     (dict(floor=True, build_class="check"), False),
                                     (dict(floor=True, build_class="interactive"), False),
                                     (dict(floor=True, process_start_time=""), False)):
                with self.subTest(floor_row=change):
                    floor = run('pulp_gate_host_use_lease; echo "JOBS=$PULP_BUILD_JOBS"', CAP="6", RESPONSE=json.dumps(
                        dict(leases=[dict(floor_row, lease_size_cores=8, **change)])))
                    self.assertEqual("JOBS=6" in floor.stdout, accepted, floor.stderr)
            oversized = json.dumps(dict(leases=[dict(row, lease_size_cores=8)]))
            clamped = run('pulp_gate_host_use_lease; printf "JOBS=%s/%s/%s/%s/%s\\n" '
                          '"$PULP_BUILD_JOBS" "$CMAKE_BUILD_PARALLEL_LEVEL" "$CTEST_PARALLEL_LEVEL" '
                          '"$CARGO_BUILD_JOBS" "$PULP_DIFF_COVER_TEST_JOBS"; run_coverage_ctest unused',
                          RESPONSE=oversized, CAP="6")
            self.assertEqual(clamped.returncode, 0, clamped.stderr)
            self.assertIn("JOBS=6/6/6/6/6", clamped.stdout)
            self.assertIn("--parallel\n6\n", clamped.stdout)
            for role in ("light", "dev-overflow"):
                for command, ordinary_status in (("run_coverage_ctest unused", 0), ("starved_host_skip", 1)):
                    with self.subTest(role=role, command=command):
                        invalid = json.dumps(dict(leases=[dict(row, process_start_time="")]))
                        result = run(command, ROLE=role, RESPONSE=invalid,
                                     PULP_DIFF_COVER_SKIP_WHEN_STARVED="0")
                        self.assertEqual(result.returncode, ordinary_status if role == "light" else 75,
                                         result.stderr)
                        marked = run(command, ROLE=role, RESPONSE=invalid, PULP_GATE_CALLER_LEASE="1")
                        self.assertEqual(marked.returncode, 75, marked.stderr)
            for command in ("run_coverage_ctest unused", "starved_host_skip",
                            "pulp_gate_host_builds_reserved", 'bash "$2" sh -c "echo UNLEASED"'):
                command = command.replace('"$2"', repr(str(GOVERNED_BUILD)))
                lost = run("pulp_gate_host_use_lease; export RESPONSE='{}'; " + command)
                self.assertEqual(lost.returncode, 75, lost.stderr)
                self.assertNotIn("UNLEASED", lost.stdout)
            timed = run("pulp_gate_host_use_lease; export RESPONSE=timeout; run_coverage_ctest unused")
            self.assertEqual(timed.returncode, 75, timed.stderr)
            for role in ("light", "dedicated-builder", "dev-overflow", "unknown"):
                placed = run("pulp_gate_host_compiles_possible", ROLE=role, LEASED_BUILD_ID="")
                self.assertEqual(placed.returncode == 0, role != "unknown", placed.stderr)
            (root / "bin/leased-build").unlink()
            self.assertNotEqual(run("pulp_gate_host_compiles_possible").returncode, 0)
            (root / "tartci").unlink()
            self.assertNotEqual(run("pulp_gate_host_compiles_possible").returncode, 0)

    def test_live_caller_lease_and_invalid_ids(self):
        import shlex
        tartci = shutil.which("tartci")
        if not tartci:
            self.skipTest("TartCI is required for live lease integration")
        try:
            probe = subprocess.run(["ps", "-p", str(os.getpid()), "-o", "lstart="], capture_output=True)
        except PermissionError:
            self.skipTest("sandbox denies process identity; run on host")
        if probe.returncode:
            self.skipTest("sandbox denies process identity; run on host")
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            common = ["--store-dir", str(root / "leases"), "--capacity", "4",
                      "--capacity-mem-mb", "0", "--reserved-gate-cores", "0"]
            acquire = subprocess.run([tartci, "leases", "acquire", *common, "--cores", "2",
                                      "--id", "caller", "--pid", str(os.getpid()),
                                      "--priority", "build", "--class", "background", "--kind", "agent-build", "--json"],
                                     capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(acquire.returncode, 0, acquire.stderr)
            shim = root / "tartci"
            shim.write_text('#!/bin/sh\nif [ "$1" = host-profile ]; then\n'
                            'echo TARTCI_SERVES_GATE=1; echo TARTCI_ROLE=dev-overflow; echo TARTCI_AGENT_BUILD_CAP_CORES=2; exit 0; fi\n'
                            '[ "$2" = status ] || exit 99\n' +
                            shlex.join([tartci, "leases", "status", *common, "--json"]) + "\n", encoding="utf-8")
            shim.chmod(0o755)
            env = dict(os.environ, PULP_TARTCI_BIN=str(shim), LEASED_BUILD_ID="caller",
                       PULP_BUILD_JOBS="99", CTEST_PARALLEL_LEVEL="99")
            for ident, allowed in (("caller", True), ("forged", False), ("", False)):
                env["LEASED_BUILD_ID"] = ident
                result, ran = GateHostSkipTests()._run_hook("dev-overflow", env)
                self.assertEqual(ran, allowed, result.stderr)
                if allowed:
                    self.assertIn("CLAMP=2/2/1", result.stderr)
                check = subprocess.run(["bash", "-c", 'source "$1"; pulp_gate_host_compiles_possible',
                                        "_", str(GATE_HOST_POLICY)], env=env, capture_output=True)
                self.assertEqual(check.returncode == 0, True, check.stderr)
            env["LEASED_BUILD_ID"] = "caller"
            command = 'source "$1"; run_coverage_ctest unused'
            ctest = root / "ctest"
            ctest.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n', encoding="utf-8")
            ctest.chmod(0o755)
            result = subprocess.run(["bash", "-c", command, "_", str(SCRIPT)], capture_output=True,
                                    text=True, env=dict(env, PULP_DIFF_COVER_LIB_ONLY="1",
                                                        PATH=f"{root}:{os.environ['PATH']}"), encoding="utf-8")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("--parallel\n2\n", result.stdout)
            nested = subprocess.run(["bash", str(GOVERNED_BUILD), "sh", "-c",
                                     'echo "$CMAKE_BUILD_PARALLEL_LEVEL/$CTEST_PARALLEL_LEVEL"'],
                                    cwd=root, env=env, capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(nested.returncode, 0, nested.stderr)
            self.assertIn("2/2", nested.stdout)
            subprocess.run([tartci, "leases", "release", *common, "--id", "caller", "--json"],
                           check=True, capture_output=True)
            stale = subprocess.run(["bash", str(GOVERNED_BUILD), "--held-lease-jobs"],
                                   env=env, capture_output=True)
            self.assertNotEqual(stale.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
