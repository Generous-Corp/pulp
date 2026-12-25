#!/usr/bin/env python3
"""Regression tests for CI build-directory isolation.

Self-hosted macOS runners keep workspaces warm between workflows. Reusing the
same CMake build directory across ordinary build jobs and sanitizer jobs can
carry cached sanitizer flags into the next build. These tests keep the
workflow files on distinct build dirs so a stale `CMakeCache.txt` cannot turn
the normal macOS build into an accidental ASan run.

Run:
    python3 tools/scripts/test_workflow_build_dirs.py
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
# The POSIX label set is computed by this module rather than written inline in
# the workflow, so assert against the module the workflow actually calls.
sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
import ctest_gate_args  # noqa: E402
BUILD_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "build.yml"
BUILD_MACOS_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "build-macos.yml"
COVERAGE_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "coverage.yml"
SANITIZERS_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "sanitizers.yml"
TIMELINE_FUZZ_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "timeline-fuzz.yml"
CONTROL_SDK_CONSUMER = REPO_ROOT / "test" / "cmake" / "test_control_sdk_consumer.cmake"


def workflow_named_step(path: Path, job: str, name: str) -> dict[str, object]:
    try:
        import yaml
    except ImportError:  # pragma: no cover - workflow-lint installs PyYAML
        raise unittest.SkipTest("PyYAML not installed")
    document = yaml.safe_load(path.read_text(encoding="utf-8"))
    return next(
        step for step in document["jobs"][job]["steps"]
        if step.get("name") == name
    )


UI_MODE_OPTION = "-DPULP_UI_FROM_VELLUM_IN_TREE="


def script_lines(script: str) -> list[str]:
    """The script's lines, with continuations (`\` in sh, a backtick in pwsh)
    joined."""
    return re.sub(r"[\\`][ \t]*\n[ \t]*", " ", script).splitlines()


def pulp_configures(script: str) -> list[str]:
    """Each command in a step's script that configures the Pulp checkout."""
    source = r'-S\s+(?:\.|"?\$\{?PULP_UNTRUSTED_SOURCE\}?"?|"?\$PWD"?)(?=\s|$)'
    return [
        line.strip()
        for line in script_lines(script)
        if not line.lstrip().startswith("#")
        and re.search(r"\bcmake\b.*\s" + source, line)
    ]


def names_ui_mode(command: str, script: str) -> bool:
    """Whether `command` passes the Vellum UI mode, itself or through an array
    the same script fills on every path that reaches it.

    An array filled inside a block the script leaves before `command` does not
    count: `if [ "$mode" = ON ]; then args+=(...ON); fi` names nothing when the
    mode is OFF. Indentation marks the blocks. A later `args=(...)` without the
    mode, in any block, drops it again.
    """
    if UI_MODE_OPTION in command:
        return True
    lines = script_lines(script)
    before = "\n".join(lines[: [line.strip() for line in lines].index(command)])
    for name in re.findall(r"\$\{(\w+)\[@\]", command):
        fills = list(re.finditer(
            rf"^([ \t]*){name}(\+?)=\((.*?)\)[ \t]*$", before, re.M | re.S
        ))
        for position, filled in enumerate(fills):
            indent = len(filled.group(1))
            left_block = any(
                len(line) - len(line.lstrip()) < indent
                for line in before[filled.end():].splitlines()
                if line.strip() and not line.lstrip().startswith("#")
            )
            dropped = any(
                not later.group(2) and UI_MODE_OPTION not in later.group(3)
                for later in fills[position + 1:]
            )
            if UI_MODE_OPTION in filled.group(3) and not left_block and not dropped:
                return True
    return False


class WorkflowUiModeTests(unittest.TestCase):
    """Every workflow that configures Pulp says which UI it builds.

    A configure that leaves PULP_UI_FROM_VELLUM_IN_TREE out takes the source
    default, so changing that default for one platform would silently change
    what the workflow builds and tests.
    """

    def test_every_pulp_configure_names_the_ui_mode(self) -> None:
        try:
            import yaml
        except ImportError:  # pragma: no cover - workflow-lint installs PyYAML
            raise unittest.SkipTest("PyYAML not installed")
        found, unnamed = 0, []
        for path in sorted((REPO_ROOT / ".github" / "workflows").glob("*.y*ml")):
            document = yaml.safe_load(path.read_text(encoding="utf-8"))
            for job, body in (document.get("jobs") or {}).items():
                for step in body.get("steps") or []:
                    script = step.get("run") or ""
                    for command in pulp_configures(script):
                        found += 1
                        if not names_ui_mode(command, script):
                            unnamed.append(f"{path.name} job {job}: {command[:120]}")
        # A search that finds nothing would pass for the wrong reason.
        self.assertGreater(found, 50)
        self.assertEqual(
            unnamed, [], f"pass {UI_MODE_OPTION}ON or OFF in each of these configures"
        )

    def test_detector_sees_each_spelling(self) -> None:
        named = "cmake -S . -B build -DPULP_UI_FROM_VELLUM_IN_TREE=OFF"
        array = 'args=(-G Ninja\n  -DPULP_UI_FROM_VELLUM_IN_TREE=ON)\ncmake -S . -B b "${args[@]}"'
        other = 'args=(-G Ninja)\n# -DPULP_UI_FROM_VELLUM_IN_TREE=ON\ncmake -S . -B b "${args[@]}"'
        only_on = (
            'args=(-G Ninja)\nif [ "$mode" = ON ]; then\n'
            '  args+=(-DPULP_UI_FROM_VELLUM_IN_TREE=ON)\nfi\ncmake -S . -B b "${args[@]}"'
        )
        only_off = only_on.replace("ON", "OFF")
        same_block = (
            'if [ "$x" = 1 ]; then\n  args=(-DPULP_UI_FROM_VELLUM_IN_TREE=ON)\n'
            '  cmake -S . -B b "${args[@]}"\nfi'
        )
        replaced = (
            'args=(-DPULP_UI_FROM_VELLUM_IN_TREE=OFF)\nif [ "$old" = 1 ]; then\n'
            '  args=(-G Ninja)\nfi\ncmake -S . -B b "${args[@]}"'
        )
        later = (
            'args=(-G Ninja)\ncmake -S . -B b "${args[@]}"\n'
            'args+=(-DPULP_UI_FROM_VELLUM_IN_TREE=ON)'
        )
        cases = {
            named: [True],
            "cmake -S . -B build \\\n  -DPULP_UI_FROM_VELLUM_IN_TREE=OFF": [True],
            "cmake -S . -B build `\n  -DPULP_BUILD_TESTS=OFF": [False],
            '"$RUN" cmake \\\n -S "$PULP_UNTRUSTED_SOURCE" -B "$D"': [False],
            "emcmake cmake -S . -B build": [False],
            array: [True],
            other: [False],
            only_on: [False],
            only_off: [False],
            same_block: [True],
            later: [False],
            replaced: [False],
            replaced.replace("args=(-G", "args+=(-G"): [True],
            replaced.replace("-G Ninja", "-DPULP_UI_FROM_VELLUM_IN_TREE=ON"): [True],
            "# cmake -S . -B build": [],
            "cmake -S consumer -B build": [],
            f"{named}\ncmake -S . -B second": [True, False],
        }
        for script, expected in cases.items():
            with self.subTest(script=script):
                self.assertEqual(
                    [names_ui_mode(c, script) for c in pulp_configures(script)], expected
                )


class WorkflowBuildDirTests(unittest.TestCase):
    def test_build_matrix_uses_matrix_scoped_build_dir(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")

        self.assertIn("PULP_BUILD_DIR: build-${{ matrix.key }}", text)
        self.assertIn('cmake -S . -B "$PULP_BUILD_DIR"', text)
        self.assertIn("- name: Build\n        shell: bash", text)
        self.assertIn('cmake --build "$PULP_BUILD_DIR" --config Release', text)
        self.assertIn('ctest --test-dir "$PULP_BUILD_DIR"', text)
        self.assertIn('ctest --test-dir "%PULP_BUILD_DIR%"', text)
        # The POSIX label set is no longer written inline: build.yml computes
        # it (and the merge_group stop-on-failure flag) from one tested module.
        # Assert the wiring, since an unreferenced module cannot gate anything.
        self.assertIn("tools/ci/ctest_gate_args.py", text)
        self.assertIn('-LE "$label_exclude"', text)
        self.assertIn(
            'set "PULP_CTEST_LABEL_EXCLUDE=validation|slow|windows-pr-quarantine',
            text,
        )

        self.assertNotIn("working-directory: build", text)

    def test_build_workflow_shipyard_dispatch_excludes_slow_ctests(self) -> None:
        """The three gating events share one reduced ctest label set.

        `pull_request`, `workflow_dispatch`, and `merge_group` all gate a
        landing, so they must exclude the same labels — the slow suite plus the
        relative-timing suites, which measure ratios against an in-run baseline
        and cannot be a required gate on a runner hosting concurrent build VMs.
        `push` deliberately keeps them (informational). Asserted by label
        membership rather than one literal line so adding a label to the set
        does not require restating the whole condition here.
        """
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")

        # build.yml must still reach the module that decides this; otherwise
        # the rules below are true of a file nothing calls.
        self.assertIn("tools/ci/ctest_gate_args.py", text)

        posix_label_sets = {}
        for event in ("pull_request", "workflow_dispatch", "merge_group"):
            with self.subTest(event=event, shell="posix"):
                labels = set(
                    ctest_gate_args.label_exclude(event, "macOS").split("|")
                )
                self.assertLessEqual(
                    {"validation", "slow", "performance", "bench", "quality-lab"},
                    labels,
                )
                posix_label_sets[event] = labels

        # The three gating events must agree with each other, which is the
        # property this test exists to hold.
        self.assertEqual(len(set(map(frozenset, posix_label_sets.values()))), 1)
        posix_labels = posix_label_sets["pull_request"]

        # `push` on a GitHub-hosted runner deliberately keeps the heavier set.
        self.assertNotIn(
            "slow", ctest_gate_args.label_exclude("push", "Linux").split("|")
        )

        for event in ("pull_request", "workflow_dispatch", "merge_group"):
            with self.subTest(event=event, shell="cmd"):
                cmd = re.search(
                    rf'if "%GITHUB_EVENT_NAME%"=="{event}" '
                    rf'set "PULP_CTEST_LABEL_EXCLUDE=(?P<labels>[^"]+)"',
                    text,
                )
                self.assertIsNotNone(cmd, f"no cmd label exclude for {event}")
                # The advisory Windows leg keeps the source-only selftests: the
                # macOS gate drops them only because the build-free required
                # lane runs them, and Windows is the one place they meet a
                # Windows Python.
                self.assertLessEqual(
                    (posix_labels - {ctest_gate_args.SOURCE_SELFTEST_LABEL})
                    | {"windows-pr-quarantine"},
                    set(cmd.group("labels").split("|")),
                )

    def test_build_workflow_configures_the_gate_identically_on_every_event(self) -> None:
        """The required `macos` context must mean the same build on every event.

        This job publishes that context on pull requests, manual dispatches and
        merge groups alike. A per-event cmake flag would let one of them post a
        weaker build under the gate's name, so the argument list is assembled
        once and no `github.event_name` branch may add to it.
        """
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")

        self.assertIn(
            "cmake_args=(-DCMAKE_BUILD_TYPE=Release -DPULP_BUILD_EXAMPLES=OFF -DPULP_RECORD_LINK_MAPS=ON)",
            text,
        )
        self.assertIn(
            'cmake -S . -B "$PULP_BUILD_DIR" "${gen[@]}" ${cmake_extra[@]+"${cmake_extra[@]}"} "${cmake_args[@]}"',
            text,
        )
        # The one addition is keyed on the runner, not the event: a runner
        # whose platform is in ui_from_vellum_platforms builds in the Vellum UI
        # mode on every event alike. Control: the assembly line above is
        # present, so this count is the absence of per-event divergence and
        # not a missed search.
        self.assertIn(
            'tools/scripts/release_build_matrix.py --runner-ui-mode "$RUNNER_OS" "$RUNNER_ARCH"',
            text,
        )
        runner_gated = '          if [ "$ui_mode" = ON ]; then\n'
        self.assertIn('            export PULP_VELLUM=pinned\n', text)
        self.assertIn('            unset Vellum_DIR\n', text)
        # The shared staged SDK is reused (the resolver re-hashes it against
        # pulp.lock), so the gate deletes no SDK root and stages none afresh.
        self.assertNotIn('pulp-vellum-root', text)
        self.assertIn(runner_gated, text)
        # The mode itself is passed on every runner, before the ON-only options.
        mode = '          cmake_args+=("-DPULP_UI_FROM_VELLUM_IN_TREE=$ui_mode")\n'
        self.assertIn(mode, text)
        self.assertLess(text.index(mode), text.index(runner_gated))
        self.assertEqual(text.count("cmake_args+="), 2)

    def _gate_snippet(self) -> str:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        step = text.index("- name: Verify GPU-audio proof targets are configured and never run")
        start = text.index('          cache="$PULP_BUILD_DIR/CMakeCache.txt"\n', step)
        end = text.index('          eval "$(python3 tools/ci/ctest_gate_args.py', start)
        return "\n".join(line[10:] for line in text[start:end].splitlines())

    def _run_gate(self, cache_lines, labelled=""):
        import subprocess, tempfile
        with tempfile.TemporaryDirectory() as d:
            Path(d, "CMakeCache.txt").write_text("\n".join(cache_lines) + "\n", encoding="utf-8")
            script = "set -euo pipefail\n" + self._gate_snippet()
            return subprocess.run(["bash", "-c", script], env={"PULP_BUILD_DIR": d, "labelled": labelled, "PATH": "/usr/bin:/bin"},
                                  capture_output=True, text=True, encoding="utf-8")

    GOOD = ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON", "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=OFF",
            "_PULP_VELLUM_RESOLVED_DIR:INTERNAL=/sdk/v0.2.5/lib/cmake/Vellum",
            "Vellum_DIR:PATH=/sdk/v0.2.5/lib/cmake/Vellum"]

    def test_vellum_gate_runs_on_fixture_caches(self) -> None:
        # Control: the expected cache passes.
        self.assertEqual(self._run_gate(self.GOOD).returncode, 0, self._run_gate(self.GOOD).stdout)
        pinned = self._run_gate(self.GOOD + ["PULP_VELLUM:STRING=pinned"])
        self.assertEqual(pinned.returncode, 0, pinned.stdout)  # control: an explicit pinned cache
        cases = {
            "mode off": [l.replace("TREE:BOOL=ON", "TREE:BOOL=OFF") for l in self.GOOD],
            "mode missing": [l for l in self.GOOD if not l.startswith("PULP_UI_FROM")],
            "conflicting mode": self.GOOD + ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF"],
            "duplicate mode": self.GOOD + ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON"],
            "proof on": [l.replace("PROOF:BOOL=OFF", "PROOF:BOOL=ON") for l in self.GOOD],
            "runner-local SDK": [l if not l.startswith("Vellum_DIR") else "Vellum_DIR:PATH=/runner/vellum/lib/cmake/Vellum" for l in self.GOOD],
            "unresolved SDK": [l for l in self.GOOD if not l.startswith("_PULP_VELLUM_RESOLVED_DIR")],
            "cached latest selection": self.GOOD + ["PULP_VELLUM:STRING=latest"],
            "cached tag selection": self.GOOD + ["PULP_VELLUM:STRING=v0.2.4"],
        }
        for name, lines in cases.items():
            with self.subTest(case=name):
                self.assertNotEqual(self._run_gate(lines).returncode, 0, name)
        with self.subTest(case="nonempty roster"):
            self.assertNotEqual(self._run_gate(self.GOOD, labelled="pulp-gpu-proof-x").returncode, 0)

    def test_vellum_gate_requires_unambiguous_mode_records(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        for record in (
            "grep -c '^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON$'",
            "grep -c '^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF$'",
            "grep -c '^PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=ON$'",
            "grep -c '^PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=OFF$'",
        ):
            self.assertIn(record, text)
        self.assertIn('ui_on" -ne 1', text)
        self.assertIn('ui_off" -ne 0', text)
        self.assertIn('proof_on" -ne 0', text)
        self.assertIn('proof_off" -ne 1', text)

    def test_vellum_gate_refuses_nonempty_roster(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        roster = text[text.index('if ! diff -u /dev/null'):text.index('eval "$(python3 tools/ci/ctest_gate_args.py', text.index('if ! diff -u /dev/null'))]
        self.assertIn('diff -u /dev/null', roster)
        self.assertIn('labelled', roster)

    def test_build_workflow_fetches_event_pinned_capability_base(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")

        fetch_step = """- name: Fetch protected capability base
        if: github.event_name == 'pull_request' || github.event_name == 'workflow_dispatch'
        env:
          PULP_CAPABILITY_PR_BASE_SHA: ${{ github.event.pull_request.base.sha || steps.tested.outputs.merged_base }}
        shell: bash
        run: |
          if [ -n "$PULP_CAPABILITY_PR_BASE_SHA" ]; then
            git fetch --no-tags --depth=1 origin \\
              "+$PULP_CAPABILITY_PR_BASE_SHA:refs/remotes/origin/main"
          else
            git fetch --no-tags --depth=1 origin \\
              "+main:refs/remotes/origin/main"
          fi"""
        self.assertIn(fetch_step, text)
        self.assertLess(text.index(fetch_step), text.index("- name: Test (non-Windows)"))

    def test_macos_retarget_matches_required_gate_selection(self) -> None:
        text = BUILD_MACOS_WORKFLOW.read_text(encoding="utf-8")

        self.assertIn("pr_number:", text)
        self.assertIn("- name: Resolve exact pull request", text)
        self.assertIn("base_sha: ${{ steps.pr.outputs.base_sha }}", text)
        self.assertIn("head_sha: ${{ steps.pr.outputs.head_sha }}", text)
        self.assertIn("WORKFLOW_REF: ${{ github.ref_name }}", text)
        self.assertIn('if [ "$WORKFLOW_REF" != "main" ]', text)
        self.assertIn("ref: ${{ github.sha }}", text)
        self.assertIn("persist-credentials: false", text)
        self.assertIn("- name: Verify exact pull request head object", text)
        trusted_prefix = text.split(
            "- name: Export exact head into the untrusted account", 1
        )[0]
        self.assertNotIn('git checkout --detach "$EXPECTED_HEAD"', trusted_prefix)
        self.assertIn("- name: Fetch protected capability base", text)
        self.assertIn(
            '"+$EXPECTED_BASE:refs/remotes/origin/main"',
            text,
        )
        self.assertNotIn(
            '"+refs/heads/main:refs/remotes/origin/main"',
            text,
        )
        self.assertIn(
            '-LE "validation|slow|performance|bench|quality-lab|gpu-proof"',
            text,
        )
        self.assertIn("--repeat until-pass:2", text)
        self.assertLess(
            text.index("- name: Fetch protected capability base"),
            text.index("- name: Verify exact pull request head object"),
        )
        self.assertLess(
            text.index("- name: Verify exact pull request head object"),
            text.index("- name: Test"),
        )
        chrome_step = "Install pinned Chrome for browser-source fidelity (macOS ARM64)"
        retarget_chrome = workflow_named_step(
            BUILD_MACOS_WORKFLOW, "build-test", chrome_step
        )["run"]
        required_chrome = workflow_named_step(BUILD_WORKFLOW, "build", chrome_step)
        required_chrome = required_chrome["run"]
        for pinned_value in (
            "151.0.7922.47",
            "9529990b6afd9867a862c7a5bff2a4a8eef84614d910acac22e4c5fa5c24daee",
            "Chrome archive SHA-256 mismatch",
        ):
            with self.subTest(pinned_value=pinned_value):
                self.assertIn(pinned_value, retarget_chrome)
                self.assertIn(pinned_value, required_chrome)
        self.assertIn("$PULP_EPHEMERAL_ROOT", retarget_chrome)

    def test_installed_control_consumer_requests_cxx20(self) -> None:
        text = CONTROL_SDK_CONSUMER.read_text(encoding="utf-8")

        # Apple libc++ withholds std::jthread and std::stop_token, so the
        # consumer proves its language mode with the standard-version check.
        self.assertNotIn("std::jthread", text)
        self.assertNotIn("std::stop_token", text)
        self.assertIn("static_assert(__cplusplus >= 202002L", text)
        self.assertIn("set(CMAKE_CXX_STANDARD 20)", text)
        self.assertIn("CXX_STANDARD 20", text)
        self.assertIn("CXX_STANDARD_REQUIRED ON", text)
        self.assertIn("CMAKE_CXX_EXTENSIONS OFF", text)
        self.assertIn("set(CMAKE_EXPORT_COMPILE_COMMANDS ON)", text)
        self.assertIn(
            "set_target_properties(InstalledControlStandalone_Core PROPERTIES\n"
            "    CXX_STANDARD 20\n"
            "    CXX_STANDARD_REQUIRED ON\n"
            "    CXX_EXTENSIONS OFF)",
            text,
            "the generated plugin target must pin C++20 authoritatively; "
            "compile features alone can lose to a lower explicit target standard",
        )
        self.assertIn(
            "target_compile_features(InstalledControlStandalone_Core PRIVATE cxx_std_20)",
            text,
            "the generated consumer uses C++20 threading and must set a "
            "directory-wide language contract before importing Pulp",
        )
        self.assertIn(
            "target_compile_options(InstalledControlStandalone_Core PRIVATE -std=c++20)",
            text,
            "the generated child must carry an explicit compiler-mode option",
        )
        self.assertIn(
            'string(JSON _standalone_compile_command GET',
            text,
            "the fixture must inspect the generated child compile entry",
        )
        self.assertIn(
            'string(REGEX MATCHALL "(^|[ \\t])-std=[^ \\t]+"',
            text,
            "the fixture must enumerate language modes in the child command",
        )
        self.assertIn(
            "list(GET _standalone_language_modes -1 _standalone_effective_language_mode)",
            text,
            "the fixture must prove the final effective mode before building",
        )

    def test_event_pinned_fetch_repairs_a_shallow_pull_request_checkout(self) -> None:
        def git(
            repo: Path, *args: str, check: bool = True
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                ["git", *args],
                cwd=repo,
                text=True,
                capture_output=True,
                check=check,
            )

        with tempfile.TemporaryDirectory(prefix="pulp-capability-base-source-") as source_tmp:
            source = Path(source_tmp)
            git(source, "init", "-q", "-b", "main")
            git(source, "config", "user.name", "Pulp CI test")
            git(source, "config", "user.email", "ci-test@pulp.audio")
            (source / "fixture.txt").write_text("base\n", encoding="utf-8")
            git(source, "add", "fixture.txt")
            git(source, "commit", "-q", "-m", "base")
            base_sha = git(source, "rev-parse", "HEAD").stdout.strip()

            git(source, "switch", "-q", "-c", "feature")
            (source / "fixture.txt").write_text("feature\n", encoding="utf-8")
            git(source, "commit", "-qam", "feature")
            head_sha = git(source, "rev-parse", "HEAD").stdout.strip()
            git(source, "switch", "-q", "main")
            git(source, "merge", "-q", "--no-ff", "feature", "-m", "synthetic merge")
            merge_sha = git(source, "rev-parse", "HEAD").stdout.strip()

            with tempfile.TemporaryDirectory(
                prefix="pulp-capability-base-checkout-"
            ) as checkout_tmp:
                checkout = Path(checkout_tmp)
                git(checkout, "init", "-q")
                git(checkout, "remote", "add", "origin", source.as_uri())
                git(
                    checkout,
                    "fetch",
                    "--no-tags",
                    "--depth=1",
                    "origin",
                    f"+{merge_sha}:refs/remotes/pull/1/merge",
                )

                missing_base = git(
                    checkout,
                    "cat-file",
                    "-e",
                    f"{base_sha}^{{commit}}",
                    check=False,
                )
                self.assertNotEqual(missing_base.returncode, 0)

                # A warm checkout may carry a newer origin/main. The force in
                # the workflow is required to restore the event-pinned base.
                git(
                    checkout,
                    "fetch",
                    "--no-tags",
                    "--depth=1",
                    "origin",
                    f"+{head_sha}:refs/remotes/origin/main",
                )
                git(
                    checkout,
                    "fetch",
                    "--no-tags",
                    "--depth=1",
                    "origin",
                    f"+{base_sha}:refs/remotes/origin/main",
                )
                resolved = git(
                    checkout,
                    "rev-parse",
                    "refs/remotes/origin/main^0",
                ).stdout.strip()
                self.assertEqual(resolved, base_sha)

    def test_receipt_issuer_failure_is_announced_not_swallowed(self) -> None:
        """The receipt issue step is continue-on-error, so a failing issuer
        must name its reason where a PR reader sees it: a warning annotation
        and a job-summary line, on every non-success path; success also
        writes a notice so the absence of both is itself a signal."""
        step = workflow_named_step(BUILD_WORKFLOW, "build", "Issue exact protected-validation receipt")
        self.assertTrue(step.get("continue-on-error"))
        run = str(step["run"])
        self.assertIn("::warning title=protected receipt NOT issued", run)
        self.assertIn("::notice title=protected receipt issued", run)
        self.assertEqual(run.count("GITHUB_STEP_SUMMARY"), 2)
        # The issuer's stderr is what the warning carries.
        self.assertIn('2> "$issue_err"', run)
        self.assertIn('< "$issue_err"', run)
        # The failure path still ends the step non-success so Publish is skipped.
        self.assertIn("exit 1", run.split("::warning title=protected receipt NOT issued", 1)[1])

    def test_ios_gate_digest_skips_only_on_the_decide_verdict(self) -> None:
        """The Build step asks `ios_gate_digest.py decide` (trusted receipt,
        enforce mode, non-control run) and skips the gate only when it answers
        `skip`; its defaults before the decision are `run`, so a crashed or
        absent decision runs the gate. A run that executes the gate still
        annotates ran_ok / ran_failed, and a pass is recorded under its digest.
        The mode comes from a repository variable defaulting to enforce, so a
        revert to shadow needs no workflow edit."""
        build = workflow_named_step(BUILD_WORKFLOW, "build", "Build")
        run = str(build["run"])
        self.assertEqual(build["env"]["IOS_GATE_DIGEST_MODE"],
                         "${{ vars.PULP_IOS_GATE_DIGEST_MODE || 'enforce' }}")
        for needle in ("ios_gate_digest.py decide", '--run-id "$GITHUB_RUN_ID"',
                       '--mode "$IOS_GATE_DIGEST_MODE"', "--verdict ran_ok", "--verdict ran_failed",
                       'echo "ios_gate_digest=$ios_digest" >> "$GITHUB_OUTPUT"'):
            self.assertIn(needle, run, needle)
        decide = run.index("ios_gate_digest.py decide")
        defaults = run.rindex('ios_action=run', 0, decide)
        self.assertLess(defaults, decide, "the default action must be run before the decision")
        gate_call = run.index("bash test/cmake/test_ios_compile_gate.sh")
        between = run[decide:gate_call]
        self.assertIn('if [ "$ios_action" = skip ]; then', between)
        self.assertIn("else", between.split('if [ "$ios_action" = skip ]; then', 1)[1])
        self.assertNotRegex(between, r"\bexit\b|continue", "the skip must not end the step early")
        record = workflow_named_step(BUILD_WORKFLOW, "build", "Record iOS gate digest")
        # A pr_number dispatch runs a pull request's code and records no digest.
        self.assertEqual(record.get("if"),
                         "(steps.build.outputs.ios_gate_digest != '') && inputs.pr_number == ''")
        self.assertEqual(record["with"]["name"], "ios-gate-ok-${{ steps.build.outputs.ios_gate_digest }}")

    def test_merge_group_shadows_run_from_one_advisory_step(self) -> None:
        """The three merge-group shadow instruments run from ONE step through
        tools/ci/merge_group_shadows.py, gated on a merge group with a
        successful build, continue-on-error, after ctest; neither Build nor
        Test reads anything from them.

        The flake-exoneration GATE (tools/ci/flake_exoneration.py) is not a
        shadow instrument: it decides the merge-group macos job outcome, so it
        belongs in Test and is asserted by its own test below. What stays
        banned from Build and Test is the shadow module and its outputs. The
        gate imports pure classifier helpers from flake_exoneration_shadow, so
        an edit to that module can change the gate's verdict and is reviewed
        as a gate change."""
        step = workflow_named_step(BUILD_WORKFLOW, "build", "Merge-group shadow instruments")
        self.assertTrue(step.get("continue-on-error"))
        cond = " ".join(str(step.get("if")).split())
        for needle in ("always()", "github.event_name == 'merge_group'", "runner.os == 'macOS'",
                       "steps.build.outcome == 'success'"):
            self.assertIn(needle, cond)
        self.assertEqual(step["env"]["PULP_GH_CLI"], "gh")
        run = str(step["run"])
        self.assertIn("merge_group_shadows.py run", run)
        self.assertIn('--ctest-outcome "${{ steps.ctest.outcome }}"', run)
        self.assertIn("ctest-evidence/selected.json", run)
        # A red gate job does not wait on the exoneration shadow's API reads:
        # the required job defers it to the advisory job below.
        self.assertIn("--exoneration deferred", run)
        # Nor on the receipts instrument's history reads (~35 s a job).
        self.assertIn("--receipts-lookup deferred", run)
        for name in ("Build", "Test (non-Windows)"):
            body = str(workflow_named_step(BUILD_WORKFLOW, "build", name)["run"])
            for token in ("merge_group_shadows", "merge-group-shadows", "binary_identity",
                          "affected_tests_shadow", "flake_exoneration_shadow",
                          "test_receipts", "test-receipts"):
                self.assertNotIn(token, body)
            if name == "Build":
                self.assertNotIn("flake_exoneration", body)

    def test_flake_exoneration_shadow_runs_in_an_advisory_job_after_build(self) -> None:
        """The flake-exoneration shadow runs off the required `macos` job: in
        its own job that needs `build`, only for a failed merge group, never
        named like a required context, continue-on-error, reading the macOS
        leg's uploaded JUnit with a checkout that carries every module the
        shadow imports. Holding a red verdict for it cost about 95 s of gate
        VM per failed merge-group job."""
        try:
            import yaml
        except ImportError:  # pragma: no cover - workflow-lint installs PyYAML
            raise unittest.SkipTest("PyYAML not installed")
        jobs = yaml.safe_load(BUILD_WORKFLOW.read_text(encoding="utf-8"))["jobs"]
        job = jobs["flake-exoneration-shadow"]
        self.assertEqual(job["name"], "flake-exoneration-shadow (advisory)")
        self.assertEqual(job["needs"], ["build"])
        self.assertTrue(job.get("continue-on-error"))
        self.assertLessEqual(int(job["timeout-minutes"]), 15)
        self.assertEqual(job["runs-on"], "ubuntu-latest")
        cond = " ".join(str(job["if"]).split())
        for needle in ("!cancelled()", "github.event_name == 'merge_group'",
                       "needs.build.result == 'failure'"):
            self.assertIn(needle, cond)
        steps = job["steps"]
        sparse = str(steps[0]["with"]["sparse-checkout"]).split()
        for path in ("tools/ci", "tools/scripts", ".shipyard"):
            self.assertIn(path, sparse)
        download = next(s for s in steps if str(s.get("uses", "")).startswith("actions/download-artifact"))
        self.assertEqual(download["with"]["name"], "ctest-logs-macos")
        shadow = next(s for s in steps if s.get("name") == "Flake exoneration (shadow)")
        self.assertTrue(shadow.get("continue-on-error"))
        self.assertIn("flake_exoneration_shadow.py", str(shadow["run"]))
        self.assertIn("ctest.junit.xml", str(shadow["run"]))
        # The shadow cannot gate anything: it is the only step that runs it,
        # and the required build job no longer runs it in-job.
        for name, other in jobs.items():
            if name == "flake-exoneration-shadow":
                continue
            for step in other.get("steps", []):
                self.assertNotIn("flake_exoneration_shadow.py", str(step.get("run", "")), name)

    def test_receipts_lookup_runs_in_an_advisory_job_after_build(self) -> None:
        """The per-test receipts lookup runs off the required `macos` job: the
        macOS leg uploads its measurement as its own artifact, and an advisory
        hosted job that needs `build` judges it. No job that can produce a
        required context waits on either advisory shadow job, and no step of
        the gate job reads the receipt history."""
        try:
            import yaml
        except ImportError:  # pragma: no cover - workflow-lint installs PyYAML
            raise unittest.SkipTest("PyYAML not installed")
        jobs = yaml.safe_load(BUILD_WORKFLOW.read_text(encoding="utf-8"))["jobs"]
        job = jobs["test-receipts-shadow"]
        self.assertEqual(job["name"], "test-receipts-shadow (advisory)")
        self.assertEqual(job["needs"], ["build"])
        self.assertTrue(job.get("continue-on-error"))
        self.assertLessEqual(int(job["timeout-minutes"]), 15)
        self.assertEqual(job["runs-on"], "ubuntu-latest")
        cond = " ".join(str(job["if"]).split())
        for needle in ("!cancelled()", "github.event_name == 'merge_group'"):
            self.assertIn(needle, cond)
        steps = job["steps"]
        sparse = str(steps[0]["with"]["sparse-checkout"]).split()
        for path in ("tools/ci", "tools/scripts"):
            self.assertIn(path, sparse)
        download = next(s for s in steps if str(s.get("uses", "")).startswith("actions/download-artifact"))
        self.assertEqual(download["with"]["name"], "test-receipts-eval-macos")
        lookup = next(s for s in steps if s.get("name") == "Per-test receipts lookup (shadow)")
        self.assertTrue(lookup.get("continue-on-error"))
        self.assertIn("test_receipts_shadow.py evaluate", str(lookup["run"]))
        upload = workflow_named_step(BUILD_WORKFLOW, "build", "Upload per-test receipt measurement (shadow)")
        self.assertTrue(upload.get("continue-on-error"))
        self.assertEqual(upload["with"]["name"], download["with"]["name"])
        self.assertEqual(upload["with"]["path"],
                         "${{ runner.temp }}/merge-group-shadows/test-receipts-eval.json")
        for step in jobs["build"]["steps"]:
            self.assertNotIn("test_receipts_shadow.py evaluate", str(step.get("run", "")), step.get("name"))
        advisory = {"flake-exoneration-shadow", "test-receipts-shadow"}
        for name, other in jobs.items():
            needs = other.get("needs") or []
            needs = [needs] if isinstance(needs, str) else needs
            self.assertFalse(advisory & set(needs), f"{name} waits on an advisory shadow job")

    def test_flake_exoneration_gate_is_scoped_to_merge_group_macos(self) -> None:
        """Only a failed merge-group run of the required macos leg may consult
        the flake-exoneration gate, Build never does, and ctest's own exit code
        is recorded as evidence before the gate can replace it."""
        build = str(workflow_named_step(BUILD_WORKFLOW, "build", "Build")["run"])
        self.assertNotIn("flake_exoneration", build)
        run = str(workflow_named_step(BUILD_WORKFLOW, "build", "Test (non-Windows)")["run"])
        self.assertEqual(run.count("flake_exoneration.py gate"), 1)
        gate = run.index("flake_exoneration.py gate")
        guard = run.rindex("if ", 0, gate)
        condition = run[guard:gate]
        for needle in ('[ "$ctest_exit" -ne 0 ]', '[ "$GITHUB_EVENT_NAME" = merge_group ]',
                       '[ "${RUNNER_OS}" = "macOS" ]', '[ "${MATRIX_KEY:-}" = macos ]'):
            self.assertIn(needle, condition, needle)
        evidence = run.index('printf \'%s\\n\' "$ctest_exit" > "$evidence_dir/exit-code"')
        self.assertLess(evidence, gate, "the receipt evidence must keep ctest's own exit code")

    def test_per_test_receipts_are_uploaded_only_from_merge_group_macos(self) -> None:
        """The shadow's receipts are written by the merge-group macOS job only
        (the trusted writer the reader checks for), and uploading them can
        never fail the gate."""
        step = workflow_named_step(BUILD_WORKFLOW, "build", "Record per-test receipts (shadow)")
        self.assertTrue(step.get("continue-on-error"))
        cond = " ".join(str(step.get("if")).split())
        for needle in ("always()", "github.event_name == 'merge_group'", "runner.os == 'macOS'"):
            self.assertIn(needle, cond)
        self.assertEqual(step["with"]["name"], "test-receipts-macos")
        self.assertEqual(step["with"]["path"], "${{ runner.temp }}/merge-group-shadows/test-receipts.json")
        self.assertEqual(step["with"]["if-no-files-found"], "ignore")
        shadows = str(workflow_named_step(BUILD_WORKFLOW, "build", "Merge-group shadow instruments")["run"])
        self.assertIn('--work-dir "$RUNNER_TEMP/merge-group-shadows"', shadows)

    def test_failed_fast_pr_head_full_suite_is_announced(self) -> None:
        """The advisory fast-tier Test step is named where a PR reader sees it;
        an armed full-tier failure remains a required red check."""
        step = workflow_named_step(BUILD_WORKFLOW, "build", "Announce a failed PR-head full suite (diagnostic)")
        self.assertTrue(step.get("continue-on-error"))
        cond = " ".join(str(step.get("if")).split())
        for needle in ("github.event_name == 'pull_request'", "steps.ctest.outcome == 'failure'", "always()"):
            self.assertIn(needle, cond)
        run = str(step["run"])
        self.assertIn("::warning title=PR-head full suite failed::", run)
        self.assertIn("GITHUB_STEP_SUMMARY", run)
        self.assertIn("ctest.junit.xml", run)
        test = workflow_named_step(BUILD_WORKFLOW, "build", "Test (non-Windows)")
        self.assertEqual(
            str(test.get("continue-on-error")),
            "${{ github.event_name == 'pull_request' && steps.pr_suite.outputs.suite != 'full' }}",
        )

    def test_sanitizer_jobs_use_distinct_build_dirs(self) -> None:
        text = SANITIZERS_WORKFLOW.read_text(encoding="utf-8")

        expected_dirs = {
            "ASan": "build-asan",
            "TSan": "build-tsan",
            "UBSan": "build-ubsan",
            "RTSan": "build-rtsan",
        }
        for label, build_dir in expected_dirs.items():
            with self.subTest(label=label):
                self.assertIn(f"-B {build_dir}", text)
                self.assertIn(f"cmake --build {build_dir}", text)
                self.assertIn(f"ctest --test-dir {build_dir}", text)

        self.assertNotIn("-B build \\", text)
        self.assertNotIn("cmake --build build ", text)
        self.assertNotIn("ctest --test-dir build ", text)

    def test_jobs_use_canonical_sanitizer_configuration(self) -> None:
        """Named options own flags and test-only bundle-runtime classification."""
        text = SANITIZERS_WORKFLOW.read_text(encoding="utf-8")
        asan = text.split("  asan:", 1)[1].split("  tsan:", 1)[0]
        tsan = text.split("  tsan:", 1)[1].split("  ubsan:", 1)[0]
        ubsan = text.split("  ubsan:", 1)[1].split("  rtsan:", 1)[0]

        self.assertEqual(asan.count("-DPULP_SANITIZER=address"), 2)
        self.assertEqual(tsan.count("-DPULP_SANITIZER=thread"), 1)
        self.assertEqual(ubsan.count("-DPULP_SANITIZER=undefined"), 1)
        for job in (asan, tsan, ubsan):
            self.assertNotIn("-DCMAKE_CXX_FLAGS=", job)
            self.assertNotIn("-DCMAKE_C_FLAGS=", job)
            self.assertNotIn("-DCMAKE_OBJCXX_FLAGS=", job)
            self.assertNotIn("-DCMAKE_EXE_LINKER_FLAGS=", job)
            self.assertNotIn("-DCMAKE_SHARED_LINKER_FLAGS=", job)

    def test_ubsan_optimizes_instrumented_dsp_certifications(self) -> None:
        """UBSan keeps symbols without running production-scale DSP at O0."""
        text = SANITIZERS_WORKFLOW.read_text(encoding="utf-8")
        ubsan = text.split("  ubsan:", 1)[1].split("  rtsan:", 1)[0]

        self.assertIn("-DCMAKE_BUILD_TYPE=RelWithDebInfo", ubsan)
        self.assertIn("-DPULP_SANITIZER=undefined", ubsan)
        self.assertNotIn("-DCMAKE_BUILD_TYPE=Debug", ubsan)

    def test_tsan_selects_network_reader_thread_suites(self) -> None:
        text = SANITIZERS_WORKFLOW.read_text(encoding="utf-8")
        regex_line = next(
            line for line in text.splitlines() if "--tests-regex" in line
        )

        for suite in (
            "Osc",
            "WebSocket",
            "Channel",
            "Control",
            "Broker",
            "Grant",
            "Admission",
            "Receipt",
            "Artifact",
            "control protocol",
            "control artifact",
            "control service",
            "control client",
            "control main-thread",
            "per-call",
        ):
            with self.subTest(suite=suite):
                self.assertIn(suite, regex_line)

        self.assertNotIn("  pull_request:", text)
        self.assertIn("  schedule:", text)

    def test_fuzz_workflow_builds_and_runs_control_protocol_targets(self) -> None:
        text = TIMELINE_FUZZ_WORKFLOW.read_text(encoding="utf-8")

        self.assertIn("pulp-test-control-protocol-fuzz", text)
        self.assertIn("pulp-fuzz-control-protocol", text)
        self.assertIn("PULP_CONTROL_PROTOCOL_FUZZ_SEED:", text)
        self.assertIn("PULP_CONTROL_PROTOCOL_FUZZ_CASES:", text)
        self.assertIn("pulp-generate-control-protocol-fuzz-corpus", text)
        self.assertIn(
            "./build-libfuzzer/test/pulp-generate-control-protocol-fuzz-corpus",
            text,
        )
        self.assertIn("./build-libfuzzer/test/pulp-fuzz-control-protocol", text)
        self.assertRegex(
            text,
            r"pulp-fuzz-control-protocol \\\n\s+fuzz-corpus/control-protocol \\",
        )
        self.assertIn("fuzz-corpus/timeline", text)
        self.assertRegex(
            text,
            r"pulp-fuzz-control-protocol[\s\S]*?"
            r"-max_total_time=\$\{\{ inputs\.libfuzzer_seconds \|\| 600 \}\}",
        )
        self.assertIn("- 'inspect/include/pulp/inspect/control_protocol.hpp'", text)
        self.assertIn("- 'inspect/src/control_protocol*.cpp'", text)
        self.assertIn("- 'inspect/src/control_json_*.cpp'", text)

    def test_macos_build_runs_ios_compile_gate_after_configure(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        configure = 'cmake -S . -B "$PULP_BUILD_DIR"'
        compile_gate = (
            "bash test/cmake/test_ios_compile_gate.sh \\\n"
            '                  "$GITHUB_WORKSPACE" "$PULP_BUILD_DIR-ios"'
        )
        build = 'cmake --build "$PULP_BUILD_DIR" --config Release'

        self.assertIn(compile_gate, text)
        self.assertIn(
            "ios_compile_required: ${{ steps.classify.outputs.ios_compile_required }}",
            text,
        )
        self.assertIn(
            "IOS_COMPILE_REQUIRED: ${{ needs.classify.outputs.ios_compile_required }}",
            text,
        )
        self.assertIn('if [ "$IOS_COMPILE_REQUIRED" = false ]; then', text)
        self.assertIn(
            "iOS compile gate skipped by exact changed-surface authorization", text
        )
        self.assertLess(text.index(configure), text.index(compile_gate))
        self.assertLess(text.index(compile_gate), text.index(build))

    def test_installed_capability_proof_is_affected_and_non_windows(self) -> None:
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        self.assertIn(
            "agent_capability_installed_sdk_required: "
            "${{ steps.classify.outputs.agent_capability_installed_sdk_required }}",
            text,
        )
        self.assertIn(
            "Test installed SDK capability contract (affected changes)", text
        )
        self.assertIn(
            "runner.os != 'Windows'\n"
            "          && needs.classify.outputs.agent_capability_installed_sdk_required == 'true'",
            text,
        )
        self.assertIn("github.event_name == 'pull_request'", text)
        self.assertIn("github.event_name == 'merge_group'", text)
        self.assertIn("github.event_name == 'workflow_dispatch'", text)
        self.assertIn(
            'if [ "$candidate_agent_capability_installed_sdk_required" = false ]; then',
            text,
        )
        self.assertIn(
            "--no-tests=error -R '^agent-capability-installed-sdk$'", text
        )


class MacosNinjaGeneratorTests(unittest.TestCase):
    """The macOS build leg uses the Ninja generator.

    Ninja is faster than the default Makefile generator on the warm /
    incremental builds the self-hosted M1 mostly does. Because the
    self-hosted runners reuse `build-*` dirs (`clean: false`) and CMake
    refuses to reconfigure a dir created with a different generator, the
    Configure step must recreate the build dir when its cached generator
    is not Ninja — otherwise the first build after the switch fails on
    every warm runner with a generator-mismatch error.
    """

    def setUp(self) -> None:
        self.text = BUILD_WORKFLOW.read_text(encoding="utf-8")

    def test_macos_configure_uses_ninja(self) -> None:
        # The generator is scoped to macOS and passed to cmake configure.
        self.assertIn('if [ "${RUNNER_OS}" = "macOS" ]; then', self.text)
        self.assertIn("gen=()", self.text)
        self.assertIn("gen=(-G Ninja)", self.text)
        self.assertIn(
            'cmake -S . -B "$PULP_BUILD_DIR" "${gen[@]}" ${cmake_extra[@]+"${cmake_extra[@]}"} "${cmake_args[@]}"',
            self.text,
        )

    def test_windows_configure_uses_short_fetchcontent_base(self) -> None:
        # MSBuild still evaluates some FetchContent subbuild paths through
        # MAX_PATH-limited metadata. Keep Windows dependency subbuilds short.
        self.assertIn('if [ "${RUNNER_OS}" = "Windows" ]; then', self.text)
        self.assertIn('cmake_extra=(-DFETCHCONTENT_BASE_DIR="$PWD/fc")', self.text)
        self.assertIn(
            'cmake -S . -B "$PULP_BUILD_DIR" "${gen[@]}" ${cmake_extra[@]+"${cmake_extra[@]}"} "${cmake_args[@]}"',
            self.text,
        )

    def test_configure_recreates_build_dir_on_generator_change(self) -> None:
        # Warm self-hosted build dirs created with Make must be wiped so
        # the first Ninja configure does not hit a generator mismatch.
        self.assertIn(
            "grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' \"$cache\"", self.text
        )
        self.assertIn('rm -rf "$PULP_BUILD_DIR"', self.text)

    def test_ninja_availability_guard(self) -> None:
        # A runner missing ninja installs it rather than failing configure.
        self.assertIn(
            "command -v ninja >/dev/null 2>&1 || brew install ninja", self.text
        )


class CoverageWorkflowExampleGraphTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = COVERAGE_WORKFLOW.read_text(encoding="utf-8")

    def test_coverage_preserves_example_driven_tests_and_fetches_skia(self) -> None:
        self.assertIn(
            "-DPULP_BUILD_EXAMPLES=ON",
            self.text,
        )
        self.assertIn("fetch_skia_for_release.py darwin-arm64", self.text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
