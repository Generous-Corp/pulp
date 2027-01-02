#!/usr/bin/env python3
"""Tests for the source-only selftest lane (tools/ci/source_selftests.py).

The guard's job is to make one failure impossible to miss: a test that the
required macOS gate excludes and that the build-free required lane does not
run. Each case below builds the smallest inventory that produces one way of
getting there and asserts ``check`` names it; the clean fixture proves the
same instrument returns nothing when the lanes agree.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "scripts"))

import ctest_gate_args  # noqa: E402
import protected_merge_receipt  # noqa: E402
import source_selftests as lane  # noqa: E402

import atexit  # noqa: E402
import shutil  # noqa: E402

# A throwaway checkout: check() reads each entry's script to scan it.
REPO = pathlib.Path(tempfile.mkdtemp(prefix="source-selftest-repo-")).resolve()
atexit.register(shutil.rmtree, REPO, True)
(REPO / "tools" / "scripts").mkdir(parents=True)
(REPO / "tools" / "scripts" / "test_x.py").write_text("print('portable')\n")
BUILD = REPO / "build"
GATE = {"merge_group": "validation|slow|source-selftest"}
WIRED = (
    "run: python3 tools/ci/source_selftests.py run --min-count 130 --part shared\n"
    "shard: [1, 2]\n"
    "run: python3 tools/ci/source_selftests.py run --min-count 130 --part exclusive "
    "--shard ${{ matrix.shard }}/2\n"
)


def registration(name, argv, labels=("source-selftest",), **props):
    properties = [{"name": "LABELS", "value": list(labels)}]
    properties.append(
        {"name": "WORKING_DIRECTORY", "value": props.pop("cwd", str(BUILD / "test"))}
    )
    for key, value in props.items():
        properties.append({"name": key, "value": value})
    return {
        "name": name,
        "command": ["/usr/bin/python3"] + [str(a) for a in argv],
        "properties": properties,
    }


def entry(name, argv, **extra):
    return {"name": name, "argv": argv, **extra}


# Fixture manifests hold none of the real whole-machine entries.
NO_PLAN = ((),) * lane.EXCLUSIVE_SHARDS


def run_check(entries, tests, *, gate=GATE, workflow=WIRED, require_all=True):
    return lane.check(
        entries,
        {"tests": tests},
        repo=REPO,
        build_dir=BUILD,
        require_all=require_all,
        gate_label_excludes=gate,
        lane_workflow_text=workflow,
        shard_plan=NO_PLAN,
    )


SCRIPT = f"{REPO}/tools/scripts/test_x.py"


class CheckTests(unittest.TestCase):
    def test_agreeing_lanes_report_nothing(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"], timeout=60.0)],
            [registration("x", [SCRIPT], TIMEOUT=60)],
        )
        self.assertEqual(errors, [])

    def test_labelled_but_unlisted_test_runs_nowhere(self) -> None:
        errors = run_check([], [registration("orphan", [SCRIPT])])
        self.assertTrue(any("orphan" in e and "neither lane" in e for e in errors), errors)

    def test_listed_but_unlabelled_test_is_reported(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [registration("x", [SCRIPT], labels=("tools",))],
        )
        self.assertTrue(any("without the source-selftest label" in e for e in errors), errors)

    def test_missing_registration_fails_only_when_required(self) -> None:
        listed = [entry("gone", ["{repo}/tools/scripts/test_x.py"])]
        self.assertTrue(run_check(listed, [], require_all=True))
        self.assertEqual(run_check(listed, [], require_all=False), [])

    def test_command_drift_is_reported(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [registration("x", [SCRIPT, "--strict"])],
        )
        self.assertTrue(any("does not match the registered command" in e for e in errors), errors)

    def test_build_tree_argument_is_rejected(self) -> None:
        argv = [SCRIPT, "--build-dir", str(BUILD)]
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py", "--build-dir", "{repo}/build"])],
            [registration("x", argv)],
        )
        self.assertTrue(any("reaches the build tree" in e for e in errors), errors)

    def test_absolute_path_outside_the_checkout_is_rejected(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py", "--cmake", "/opt/bin/cmake"])],
            [registration("x", [SCRIPT, "--cmake", "/opt/bin/cmake"])],
        )
        self.assertTrue(any("outside the checkout" in e for e in errors), errors)

    def test_non_python_command_is_rejected(self) -> None:
        test = registration("x", [SCRIPT])
        test["command"][0] = str(BUILD / "test" / "pulp-test-x")
        errors = run_check([entry("x", ["{repo}/tools/scripts/test_x.py"])], [test])
        self.assertTrue(any("not a Python interpreter" in e for e in errors), errors)

    def test_pr_fast_member_cannot_move(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [registration("x", [SCRIPT], labels=("pr-fast", "source-selftest"))],
        )
        self.assertTrue(any("pr-fast" in e for e in errors), errors)

    def test_unreproduced_property_is_rejected(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [registration("x", [SCRIPT], FIXTURES_REQUIRED=["built"])],
        )
        self.assertTrue(any("FIXTURES_REQUIRED" in e for e in errors), errors)

    def test_timeout_env_cwd_and_lock_drift_are_reported(self) -> None:
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [
                registration(
                    "x",
                    [SCRIPT],
                    cwd=f"{REPO}/tools/scripts",
                    TIMEOUT=300,
                    ENVIRONMENT=["A=1"],
                    RESOURCE_LOCK=["lock"],
                )
            ],
        )
        for needle in ("WORKING_DIRECTORY", "TIMEOUT", "ENVIRONMENT", "RESOURCE_LOCK"):
            self.assertTrue(any(needle in e for e in errors), (needle, errors))
        errors = run_check(
            [entry("x", ["{repo}/tools/scripts/test_x.py"])],
            [registration("x", [SCRIPT], PROCESSORS=8)],
        )
        for needle in ("PROCESSORS",):
            self.assertTrue(any(needle in e for e in errors), (needle, errors))

    def test_gate_that_stops_excluding_the_label_is_reported(self) -> None:
        errors = run_check([], [], gate={"merge_group": "validation|slow"})
        self.assertTrue(any("does not exclude source-selftest" in e for e in errors), errors)

    def test_lane_that_stops_running_the_manifest_is_reported(self) -> None:
        errors = run_check([], [], workflow="run: echo nothing\n")
        self.assertTrue(any("would run on no required lane" in e for e in errors), errors)

    def test_lane_that_drops_one_part_of_the_split_is_reported(self) -> None:
        for dropped in WIRED.splitlines():
            workflow = WIRED.replace(dropped + "\n", "")
            errors = run_check([], [], workflow=workflow)
            self.assertTrue(
                any("would run on no required lane" in e for e in errors), (dropped, errors)
            )


class PortabilityTests(unittest.TestCase):
    """A test that skips its macOS half on Linux must not leave the gate."""

    CASES = {
        "skip_unless": "@unittest.skipUnless(sys.platform == 'darwin', 'mac')\n",
        "platform_system": "if platform.system() != 'Darwin':\n    raise SkipTest\n",
        "which_codesign": "if shutil.which('codesign') is None: return\n",
        "which_lipo": 'tool = shutil.which("lipo")\n',
        "mac_ver": "if platform.mac_ver()[0]: pass\n",
        "decorator": "@darwin_mutation_proof\ndef test_x(self): pass\n",
        "yaml": "try:\n    import yaml\nexcept ImportError:\n    yaml = None\n",
        "numpy": "import numpy as np\n",
    }

    def _errors(self, body: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "t.py").write_text("import sys, shutil, platform\n" + body)
            return lane.portability_errors(entry("t", ["{repo}/t.py"]), root)

    def test_each_marker_is_rejected(self) -> None:
        for case, body in self.CASES.items():
            with self.subTest(case=case):
                self.assertTrue(self._errors(body), case)

    def test_portable_source_passes(self) -> None:
        self.assertEqual(self._errors("print(sys.version)\n"), [])

    def test_unittest_module_entry_is_scanned(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "sub").mkdir()
            (root / "sub" / "test_m.py").write_text("X = 'darwin'\n")
            item = entry("m", ["-m", "unittest", "test_m"], cwd="{repo}/sub")
            self.assertTrue(lane.portability_errors(item, root))


class RunTests(unittest.TestCase):
    def _manifest(self, root: pathlib.Path, body: str, **extra) -> list[dict]:
        script = root / "t.py"
        script.write_text(body, encoding="utf-8")
        return [entry("t", ["{repo}/t.py"], **extra)]

    def test_pass_fail_and_timeout(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "ok.py").write_text("print('hi')\n")
            (root / "bad.py").write_text("raise SystemExit(3)\n")
            (root / "slow.py").write_text("import time; time.sleep(30)\n")
            entries = [
                entry("ok", ["{repo}/ok.py"]),
                entry("bad", ["{repo}/bad.py"]),
                entry("slow", ["{repo}/slow.py"], timeout=0.5),
            ]
            results = {
                r["name"]: r for r in lane.run(entries, repo=root, jobs=3, stream=io.StringIO())
            }
        self.assertEqual(results["ok"]["returncode"], 0)
        self.assertEqual(results["bad"]["returncode"], 3)
        self.assertEqual(results["bad"]["attempts"], lane.ATTEMPTS)
        self.assertIsNone(results["slow"]["returncode"])

    def test_whole_machine_entry_runs_alone(self) -> None:
        """PROCESSORS >= jobs must not overlap anything, as under ctest."""
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            log = root / "log"
            body = (
                "import sys, time\n"
                f"log = open({str(log)!r}, 'a')\n"
                "log.write(f'start {sys.argv[1]}\\n'); log.flush(); time.sleep(0.3)\n"
                "log.write(f'end {sys.argv[1]}\\n')\n"
            )
            (root / "t.py").write_text(body)
            entries = [entry(f"s{i}", ["{repo}/t.py", f"s{i}"]) for i in range(3)]
            entries.append(entry("big", ["{repo}/t.py", "big"], processors=8))
            lane.run(entries, repo=root, jobs=4, stream=io.StringIO())
            events = log.read_text().split("\n")
        start = events.index("start big")
        self.assertEqual(events[start + 1], "end big", events)

    def test_retry_absorbs_a_single_flake(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            marker = root / "seen"
            entries = self._manifest(
                root,
                "import pathlib, sys\n"
                f"m = pathlib.Path({str(marker)!r})\n"
                "if not m.exists():\n    m.write_text('1'); sys.exit(1)\n",
            )
            (result,) = lane.run(entries, repo=root, stream=io.StringIO())
        self.assertEqual((result["returncode"], result["attempts"]), (0, 2))

    def test_default_cwd_is_empty_scratch_not_the_checkout(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            entries = self._manifest(
                root, "import os, sys\nsys.exit(0 if not os.listdir('.') else 1)\n"
            )
            (result,) = lane.run(entries, repo=root, stream=io.StringIO())
        self.assertEqual(result["returncode"], 0, result.get("output"))

    def test_tests_run_without_git_maintenance(self) -> None:
        """Both runners switch it off and keep git settings the caller passed."""
        body = (
            "import subprocess\n"
            "for key in ('maintenance.auto', 'gc.auto', 'x.y'):\n"
            "    print(subprocess.run(['git', 'config', '--get', key], check=True,\n"
            "                         capture_output=True, text=True).stdout.strip())\n"
        )
        caller = {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "x.y", "GIT_CONFIG_VALUE_0": "kept"}
        expected = ["false", "0", "kept"]
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, caller):
            root = pathlib.Path(tmp)
            entries = self._manifest(root, body)
            (result,) = lane.run(entries, repo=root, stream=io.StringIO())
            self.assertEqual(result["output"].split(), expected)

            cmake = shutil.which("cmake")
            if cmake is None:
                self.skipTest("cmake is not on PATH")
            # ctest reads the include in script mode, as this does.
            (root / "t.cmake").write_text(
                f'include("{lane.REPO_ROOT.as_posix()}/tools/cmake/PulpTestGitMaintenance.cmake")\n'
                f'execute_process(COMMAND "{pathlib.Path(sys.executable).as_posix()}" '
                f'"{(root / "t.py").as_posix()}" COMMAND_ERROR_IS_FATAL ANY)\n',
                encoding="utf-8")
            done = subprocess.run([cmake, "-P", str(root / "t.cmake")], capture_output=True, encoding="utf-8",
                                  text=True, check=True)
            self.assertEqual(done.stdout.split(), expected)

    def test_env_and_explicit_cwd_expand_repo(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "sub").mkdir()
            entries = self._manifest(
                root,
                "import os, sys\n"
                "ok = os.environ['P'] == os.path.realpath(os.getcwd())\n"
                "sys.exit(0 if ok else 1)\n",
                cwd="{repo}/sub",
                env={"P": "{repo}/sub"},
            )
            real = pathlib.Path(tmp).resolve()
            (result,) = lane.run(entries, repo=real, stream=io.StringIO())
        self.assertEqual(result["returncode"], 0, result.get("output"))

    def test_min_count_rejects_a_shrunken_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "m.json"
            path.write_text(
                json.dumps({"schema_version": 1, "tests": [entry("a", ["{repo}/a.py"])]})
            )
            self.assertEqual(lane.main(["run", "--manifest", str(path), "--min-count", "2"]), 1)

    def test_a_gate_host_multiplies_every_time_limit_and_ci_keeps_it(self) -> None:
        tests = [entry("a", ["{repo}/a.py"]), {**entry("b", ["{repo}/b.py"]), "timeout": 300.0}]
        seen: list[dict] = []

        def fake_run(entries, **_kwargs):
            seen.append({e["name"]: e.get("timeout") for e in entries})
            return [{"name": e["name"], "returncode": 0} for e in entries]

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(lane, "run", fake_run), \
                contextlib.redirect_stdout(io.StringIO()):
            path = pathlib.Path(tmp) / "m.json"
            path.write_text(json.dumps({"schema_version": 1, "tests": tests}), encoding="utf-8")
            self.assertEqual(lane.main(["run", "--manifest", str(path)]), 0)
            self.assertEqual(lane.main(["run", "--manifest", str(path), "--time-limit-scale", "3"]), 0)
        self.assertEqual(seen[0]["b"], 300.0)
        self.assertEqual(seen[1], {"a": 3 * lane.DEFAULT_TIMEOUT, "b": 900.0})

    def test_a_time_limit_scale_below_one_is_refused(self) -> None:
        for bad in ("0", "0.5", "nan", "11"):
            with self.subTest(bad=bad), contextlib.redirect_stderr(io.StringIO()), \
                    self.assertRaises(SystemExit):
                lane.main(["run", "--time-limit-scale", bad])


class SkipAccountingTests(unittest.TestCase):
    """A skip is reported as a skip: never counted as passed, never a green
    run on its own."""

    def _report(self, root: pathlib.Path, entries: list[dict]) -> tuple[int, str]:
        args = argparse.Namespace(jobs=2, label_base_failures=False, changed_from=None)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = lane._run_and_report(args, argparse.ArgumentParser(), entries, time.monotonic())
        return rc, out.getvalue()

    def _tree(self, root: pathlib.Path) -> None:
        (root / "ok.py").write_text("print('ran')\n", encoding="utf-8")
        (root / "exit77.py").write_text("raise SystemExit(77)\n", encoding="utf-8")
        (root / "says_skip.py").write_text(
            "print('thing_skipped=no plan')\nraise SystemExit(1)\n", encoding="utf-8")

    def test_a_skip_return_code_is_skipped_not_passed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self._tree(root)
            (result,) = lane.run([entry("s", ["{repo}/exit77.py"], skip_return_code=77)],
                                 repo=root, stream=io.StringIO())
        self.assertEqual((result["returncode"], result["skipped"]), (0, True))

    def test_a_skip_regex_with_a_failing_exit_is_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self._tree(root)
            stream = io.StringIO()
            (result,) = lane.run([entry("s", ["{repo}/says_skip.py"],
                                        skip_regex=["thing_skipped="])],
                                 repo=root, stream=stream)
        self.assertEqual((result["returncode"], result["skipped"]), (0, True))
        self.assertIn("... Skipped", stream.getvalue())
        self.assertNotIn("Passed", stream.getvalue())

    def test_an_executed_pass_is_not_marked_skipped(self) -> None:
        # The control: without it the checks above could pass with every
        # result marked skipped.
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self._tree(root)
            (result,) = lane.run([entry("p", ["{repo}/ok.py"], skip_return_code=77)],
                                 repo=root, stream=io.StringIO())
        self.assertEqual((result["returncode"], result["skipped"]), (0, False))

    def test_summary_counts_skips_apart_from_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self._tree(root)
            rc, out = self._report(root, [
                entry("p", [str(root / "ok.py")]),
                entry("s", [str(root / "exit77.py")], skip_return_code=77),
            ])
        self.assertEqual(rc, 0, out)
        self.assertIn("1 passed, 1 skipped, 0 failed", out)

    def test_an_all_skipped_selection_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self._tree(root)
            rc, out = self._report(root, [
                entry("s1", [str(root / "exit77.py")], skip_return_code=77),
                entry("s2", [str(root / "says_skip.py")], skip_regex=["thing_skipped="]),
            ])
        self.assertEqual(rc, 1, out)
        self.assertIn("0 passed, 2 skipped", out)
        self.assertIn("nothing was executed", out)


def _locked(name, lock, **extra):
    return entry(name, [f"{{repo}}/{name}.py"], resource_lock=[lock], **extra)


class LanePartTests(unittest.TestCase):
    """The split across the required lane's jobs drops and doubles nothing."""

    ENTRIES = [
        entry("a", ["{repo}/a.py"]),
        entry("b", ["{repo}/b.py"], timeout=300.0),
        entry("big1", ["{repo}/big1.py"], processors=8, timeout=300.0),
        entry("big2", ["{repo}/big2.py"], processors=8, timeout=300.0),
        _locked("big3", "shared-lock", processors=8),
        _locked("small-locked", "shared-lock"),
        entry("big4", ["{repo}/big4.py"], processors=8),
    ]
    PLAN = (("big1", "big4"), ("big2", "big3"))

    def test_every_entry_lands_in_exactly_one_part(self) -> None:
        parts = lane.lane_parts(self.ENTRIES, plan=self.PLAN)
        names = [e["name"] for members in parts.values() for e in members]
        self.assertEqual(sorted(names), sorted(e["name"] for e in self.ENTRIES))
        self.assertEqual(lane.part_errors(self.ENTRIES, plan=self.PLAN), [])

    def test_the_plan_decides_each_shard(self) -> None:
        parts = lane.lane_parts(self.ENTRIES, plan=self.PLAN)
        self.assertEqual(sorted(e["name"] for e in parts["exclusive-1/2"]), ["big1", "big4"])
        self.assertEqual(sorted(e["name"] for e in parts["exclusive-2/2"]),
                         ["big2", "big3", "small-locked"])

    def test_an_unplanned_whole_machine_entry_still_runs_but_is_reported(self) -> None:
        plan = (("big1",), ("big2", "big3"))
        parts = lane.lane_parts(self.ENTRIES, plan=plan)
        exclusive = {e["name"] for key, members in parts.items()
                     if key != lane.SHARED_PART for e in members}
        self.assertIn("big4", exclusive)
        errors = lane.part_errors(self.ENTRIES, plan=plan)
        self.assertTrue(any(e.startswith("big4:") and "does not place" in e
                            for e in errors), errors)

    def test_a_plan_naming_a_shared_entry_is_reported(self) -> None:
        plan = (("big1", "big4", "a"), ("big2", "big3"))
        errors = lane.part_errors(self.ENTRIES, plan=plan)
        self.assertTrue(any(e.startswith("a:") and "not a whole-machine" in e
                            for e in errors), errors)

    def test_a_plan_that_splits_a_lock_group_is_reported(self) -> None:
        locked = self.ENTRIES + [_locked("big5", "shared-lock", processors=8)]
        plan = (("big1", "big4", "big5"), ("big2", "big3"))
        errors = lane.part_errors(locked, plan=plan)
        self.assertTrue(any(e.startswith("big3:") and "resource lock" in e
                            for e in errors), errors)

    def test_exclusive_entries_never_run_in_the_shared_part(self) -> None:
        shared = lane.lane_parts(self.ENTRIES, plan=self.PLAN)[lane.SHARED_PART]
        self.assertEqual([e["name"] for e in shared], ["a", "b"])

    def test_a_resource_lock_never_spans_two_jobs(self) -> None:
        parts = lane.lane_parts(self.ENTRIES, plan=self.PLAN)
        holding = [key for key, members in parts.items()
                   if {"big3", "small-locked"} & {e["name"] for e in members}]
        self.assertEqual(len(holding), 1, parts)
        members = {e["name"] for e in parts[holding[0]]}
        self.assertLessEqual({"big3", "small-locked"}, members)

    def test_the_split_is_a_function_of_the_manifest(self) -> None:
        forward = lane.lane_parts(self.ENTRIES, plan=self.PLAN)
        backward = lane.lane_parts(list(reversed(self.ENTRIES)), plan=self.PLAN)
        self.assertEqual(
            {k: sorted(e["name"] for e in v) for k, v in forward.items()},
            {k: sorted(e["name"] for e in v) for k, v in backward.items()},
        )

    def test_a_doubled_entry_is_reported(self) -> None:
        doubled = self.ENTRIES + [dict(self.ENTRIES[0])]
        self.assertTrue(any("not exactly one" in e
                            for e in lane.part_errors(doubled, plan=self.PLAN)))

    def test_bad_selectors_are_refused(self) -> None:
        for part, shard in (("exclusive", None), ("exclusive", "3/3"),
                            ("exclusive", "0/2"), ("shared", "1/2"), ("all", "1/2")):
            with self.assertRaises(ValueError, msg=(part, shard)):
                lane.select_part(self.ENTRIES, part, shard)

    def _run_part(self, root: pathlib.Path, entries, *argv) -> tuple[int, str]:
        for item in entries:
            (root / f"{item['name']}.py").write_text(
                f"open({str(root / 'ran')!r}, 'a', encoding='utf-8').write({item['name']!r} + '\\n')\n",
                encoding="utf-8",
            )
        manifest = root / "m.json"
        manifest.write_text(json.dumps({"schema_version": 1, "tests": [
            {**item, "argv": [f"{root}/{item['name']}.py"]} for item in entries]}),
            encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = lane.main(["run", "--manifest", str(manifest), *argv])
        ran = (root / "ran").read_text(encoding="utf-8").split() if (root / "ran").exists() else []
        return code, sorted(ran)

    def test_the_parts_run_every_entry_between_them(self) -> None:
        ran: list[str] = []
        for argv in (["--part", "shared"],
                     ["--part", "exclusive", "--shard", "1/2"],
                     ["--part", "exclusive", "--shard", "2/2"]):
            with tempfile.TemporaryDirectory() as tmp:
                code, names = self._run_part(pathlib.Path(tmp), self.ENTRIES, *argv)
            self.assertEqual(code, 0, argv)
            ran.extend(names)
        self.assertEqual(sorted(ran), sorted(e["name"] for e in self.ENTRIES))

    def test_min_count_still_counts_the_whole_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            code, ran = self._run_part(
                pathlib.Path(tmp), self.ENTRIES,
                "--part", "shared", "--min-count", str(len(self.ENTRIES) + 1))
        self.assertEqual((code, ran), (1, []))

    def test_an_empty_part_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            code, ran = self._run_part(
                pathlib.Path(tmp), [entry("a", ["{repo}/a.py"])],
                "--part", "exclusive", "--shard", "1/2")
        self.assertEqual((code, ran), (1, []))


def _workflow_job(text: str, job: str) -> str:
    start = text.index(f"\n  {job}:\n")
    rest = text[start + 1:]
    following = [i for i in (rest.find(f"\n  {name}:\n") for name in _job_ids(text))
                 if i > 0]
    return rest[:min(following)] if following else rest


def _job_ids(text: str) -> list[str]:
    body = text[text.index("\njobs:\n"):]
    return [line[2:-1] for line in body.splitlines()
            if line.startswith("  ") and not line.startswith("   ")
            and line.endswith(":") and not line.lstrip().startswith("#")]


def _run_block(job_text: str) -> str:
    lines = job_text.splitlines()
    start = next(i for i, line in enumerate(lines) if line.strip() == "run: |") + 1
    block = []
    for line in lines[start:]:
        if line.strip() and not line.startswith(" " * 10):
            break
        block.append(line[10:])
    return "\n".join(block) + "\n"


def aggregator_verdicts(script: str) -> dict[tuple[str, str], int]:
    """Exit code of the aggregator script for every pair of part results."""
    outcomes = ("success", "failure", "cancelled", "skipped", "")
    verdicts = {}
    for checks in outcomes:
        for exclusive in outcomes:
            env = {**os.environ, "CHECKS_RESULT": checks, "EXCLUSIVE_RESULT": exclusive}
            verdicts[(checks, exclusive)] = subprocess.run(
                ["bash", "-e", "-c", script], env=env, capture_output=True
            ).returncode
    return verdicts


class RequiredAggregatorTests(unittest.TestCase):
    """The required context passes only when every part of the lane passed."""

    TEXT = lane.LANE_WORKFLOW.read_text(encoding="utf-8")

    def test_the_required_name_sits_on_an_always_run_job_needing_every_other(self) -> None:
        job = _workflow_job(self.TEXT, "enforce")
        self.assertIn("    name: Enforce version & skill sync\n", job)
        self.assertEqual(self.TEXT.count("name: Enforce version & skill sync\n"), 1)
        self.assertIn("    if: always()\n", job)
        others = [name for name in _job_ids(self.TEXT) if name != "enforce"]
        self.assertEqual(sorted(others), ["exclusive-selftests", "version-skill-check"])
        self.assertIn(f"    needs: [{', '.join(others)}]\n", job)
        self.assertIn("CHECKS_RESULT: ${{ needs.version-skill-check.result }}", job)
        self.assertIn("EXCLUSIVE_RESULT: ${{ needs.exclusive-selftests.result }}", job)

    def test_only_two_successes_pass(self) -> None:
        verdicts = aggregator_verdicts(_run_block(_workflow_job(self.TEXT, "enforce")))
        passing = [pair for pair, code in verdicts.items() if code == 0]
        self.assertEqual(passing, [("success", "success")])

    def test_control_a_script_that_lets_a_skipped_part_pass_is_caught(self) -> None:
        script = _run_block(_workflow_job(self.TEXT, "enforce"))
        guard = 'if [ "$result" = "success" ]; then'
        self.assertIn(guard, script)
        mutant = script.replace(
            guard, 'if [ "$result" = "success" ] || [ "$result" = "skipped" ]; then')
        verdicts = aggregator_verdicts(mutant)
        self.assertEqual(verdicts[("success", "skipped")], 0)
        self.assertNotEqual(
            [pair for pair, code in verdicts.items() if code == 0], [("success", "success")])


class NeutralizerTests(unittest.TestCase):
    """A wired part must not be skippable or softened in place."""

    TEXT = lane.LANE_WORKFLOW.read_text(encoding="utf-8")
    EXCLUSIVE_RUN = "      - name: Exclusive source selftests\n"
    SHARED_RUN = "--part shared"

    def test_real_workflow_is_clean(self) -> None:
        self.assertEqual(lane.wiring_errors(self.TEXT), [])

    def test_step_level_if_false_on_the_exclusive_run_is_caught(self) -> None:
        self.assertIn(self.EXCLUSIVE_RUN, self.TEXT)
        for inserted in ("        if: false\n", "        continue-on-error: true\n"):
            with self.subTest(inserted=inserted):
                mutant = self.TEXT.replace(self.EXCLUSIVE_RUN, self.EXCLUSIVE_RUN + inserted, 1)
                self.assertNotEqual(mutant, self.TEXT)
                errors = lane.wiring_errors(mutant)
                self.assertTrue(any("--part exclusive" in e and inserted.strip() in e
                                    for e in errors), errors)

    def test_if_as_the_first_key_of_the_step_is_caught(self) -> None:
        mutant = self.TEXT.replace(self.EXCLUSIVE_RUN,
                                   "      - if: false\n        name: Exclusive source selftests\n", 1)
        self.assertNotEqual(mutant, self.TEXT)
        self.assertTrue(any("if: false" in e for e in lane.wiring_errors(mutant)))

    def test_step_level_if_on_the_shared_run_is_caught(self) -> None:
        lines = self.TEXT.splitlines(keepends=True)
        index = next(i for i, line in enumerate(lines) if self.SHARED_RUN in line)
        while not lines[index].lstrip().startswith("- "):
            index -= 1
        mutant = "".join(lines[:index + 1] + ["        if: github.event_name == 'push'\n"]
                         + lines[index + 1:])
        errors = lane.wiring_errors(mutant)
        self.assertTrue(any("--part shared" in e for e in errors), errors)

    def test_continue_on_error_on_a_lane_job_is_caught(self) -> None:
        for job, anchor in (("enforce", "    needs: [version-skill-check, exclusive-selftests]\n"),
                            ("exclusive-selftests", "    name: Exclusive source selftests ${{ matrix.shard }}/2\n")):
            with self.subTest(job=job):
                self.assertIn(anchor, self.TEXT)
                mutant = self.TEXT.replace(anchor, anchor + "    continue-on-error: true\n", 1)
                errors = lane.wiring_errors(mutant)
                self.assertTrue(any(f"job {job} sets" in e for e in errors), errors)

    def test_an_unrelated_step_may_still_use_continue_on_error(self) -> None:
        self.assertIn("continue-on-error: true", self.TEXT)


class RepositoryTests(unittest.TestCase):
    """The checked-in manifest and its two consumers agree."""

    def test_manifest_is_valid_and_points_at_real_scripts(self) -> None:
        entries = lane.load_manifest()
        self.assertGreaterEqual(len(entries), 130)
        for item in entries:
            argv = item["argv"]
            if argv[:2] == ["-m", "unittest"]:
                cwd = pathlib.Path(lane.expand(item["cwd"], lane.REPO_ROOT))
                script = cwd / f"{argv[2]}.py"
            else:
                script = pathlib.Path(lane.expand(argv[0], lane.REPO_ROOT))
            self.assertTrue(script.is_file(), item["name"])

    def test_no_entry_is_platform_gated(self) -> None:
        errors = [
            err
            for item in lane.load_manifest()
            for err in lane.portability_errors(item, lane.REPO_ROOT)
        ]
        self.assertEqual(errors, [])

    def test_gate_and_receipt_exclude_the_same_labels(self) -> None:
        self.assertIn("source-selftest", ctest_gate_args.GATE_LABEL_EXCLUDE.split("|"))
        self.assertEqual(
            protected_merge_receipt.REQUIRED_LABEL_EXCLUDE,
            ctest_gate_args.GATE_LABEL_EXCLUDE,
        )

    def test_wiring_on_the_real_tree(self) -> None:
        errors = lane.check(
            [],
            {"tests": []},
            repo=lane.REPO_ROOT,
            build_dir=lane.REPO_ROOT / "build",
            require_all=False,
            gate_label_excludes=lane._gate_label_excludes(),
            lane_workflow_text=lane.LANE_WORKFLOW.read_text(encoding="utf-8"),
            shard_plan=NO_PLAN,
        )
        self.assertEqual(errors, [])

    def test_the_real_manifest_splits_into_nonempty_parts(self) -> None:
        entries = lane.load_manifest()
        parts = lane.lane_parts(entries)
        self.assertEqual(lane.part_errors(entries), [])
        self.assertEqual(
            sum(len(members) for members in parts.values()), len(entries))
        self.assertEqual(len(parts), lane.EXCLUSIVE_SHARDS + 1)
        for key, members in parts.items():
            self.assertTrue(members, key)
        self.assertFalse(any(lane.is_exclusive(e) for e in parts[lane.SHARED_PART]))
        self.assertEqual(
            {key: sorted(e["name"] for e in members)
             for key, members in parts.items() if key != lane.SHARED_PART},
            {"exclusive-1/2": ["gpu-dpr-runner-selftest",
                               "gpu-first-visible-external-adapter-selftest"],
             "exclusive-2/2": ["agent-capability-manifest-selftest",
                               "agent-capability-rederive-selftest",
                               "agent-capability-store-selftest",
                               "gpu-dpr-v2-evidence-selftest"]},
        )

    def test_lane_workflow_reports_on_merge_group(self) -> None:
        text = lane.LANE_WORKFLOW.read_text(encoding="utf-8")
        self.assertIn("\n  merge_group:", text)
        self.assertIn("name: Enforce version & skill sync", text)


class DiffSelectionTests(unittest.TestCase):
    """--changed-from runs what a diff can reach, and all of it for a lane change."""

    def _tree(self, root: pathlib.Path) -> list[dict]:
        (root / "tools").mkdir()
        (root / "tools" / "test_hook.py").write_text(
            'HOOK = ROOT / ".githooks/pre-push"\n', encoding="utf-8")
        (root / "tools" / "test_helper_user.py").write_text(
            "import widget_math\n", encoding="utf-8")
        (root / "tools" / "test_unrelated.py").write_text(
            "print('nothing here')\n", encoding="utf-8")
        (root / "tools" / "test_self.py").write_text("pass\n", encoding="utf-8")
        return [
            entry("hook", ["{repo}/tools/test_hook.py"]),
            entry("helper", ["{repo}/tools/test_helper_user.py"]),
            entry("unrelated", ["{repo}/tools/test_unrelated.py"]),
            entry("self", ["{repo}/tools/test_self.py"]),
        ]

    def _names(self, changed: list[str]) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            entries = self._tree(root)
            return sorted(e["name"] for e in lane.select_for_changes(entries, changed, root))

    def test_a_referenced_file_selects_its_reader(self) -> None:
        self.assertEqual(self._names([".githooks/pre-push"]), ["hook"])

    def test_a_changed_module_selects_its_importer(self) -> None:
        self.assertEqual(self._names(["tools/scripts/widget_math.py"]), ["helper"])

    def test_a_changed_test_selects_itself(self) -> None:
        self.assertEqual(self._names(["tools/test_self.py"]), ["self"])

    def test_a_lane_change_selects_everything(self) -> None:
        self.assertEqual(len(self._names(["tools/ci/source_selftests.json"])), 4)

    def test_generic_basenames_do_not_select(self) -> None:
        self.assertEqual(self._names(["docs/unrelated/SKILL.md"]), [])

    def test_an_unrelated_change_selects_nothing(self) -> None:
        self.assertEqual(self._names(["core/audio/src/buffer.cpp"]), [])


class GatesWiringTests(unittest.TestCase):
    """gates.sh runs the diff-scoped lane and fails when it fails."""

    GATES = HERE.parent / "scripts" / "gates.sh"

    def _block(self) -> str:
        text = self.GATES.read_text(encoding="utf-8")
        start = text.index("# ── 7a-src.")
        end = text.index("# ── 7a-bis.", start)
        return text[start:end]

    def _run_block(self, stub_exit: int, gate_host: int = 0) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "tools" / "ci").mkdir(parents=True)
            (root / ".github" / "workflows").mkdir(parents=True)
            (root / ".github" / "workflows" / "workflow-lint.yml").write_text("", encoding="utf-8")
            calls = root / "calls"
            (root / "tools" / "ci" / "source_selftests.py").write_text(
                "import sys, pathlib\n"
                f"with open({str(calls)!r}, 'a') as f: f.write(' '.join(sys.argv[1:]) + '\\n')\n"
                "print('source-selftests: stub')\n"
                "print('source-selftests: NOT CHECKED locally: needs-build (needs a configured build)')\n"
                f"raise SystemExit({stub_exit})\n",
                encoding="utf-8",
            )
            log = root / "not-checked.log"
            self.not_checked = ""
            # gates.sh sets these before this block. `gate_host` here is the opt-out
            # (PULP_GATES_GATE_HOST_PYTHON=0 on a tartci gate host), the one way the
            # lanes are refused; a gate host runs them by default.
            script = (f'ROOT={str(root)!r}\nPYTHON={sys.executable!r}\nBASE=origin/main\nfail=0\nfailed_gates=()\n'
                      'gate_fail() { fail=1; failed_gates+=("$1"); }\n'
                      f'gate_host_builds_skipped={gate_host}\ngate_host_python_lanes={1 - gate_host}\n'
                      'gate_host_cap_s=600\ngate_python_runner=()\ngate_python_jobs=()\n'
                      f'not_checked_log={str(log)!r}\n: > "$not_checked_log"\n'
                      + self._block() + '\necho "fail=$fail"\n')
            env = {k: v for k, v in os.environ.items()
                   if k != "PULP_SKIP_SOURCE_SELFTESTS"
                   and k != "PULP_GATES_BUILD_DIR"
                   and k != "PULP_BUILD_JOBS"}  # a governed shell sets it; gates.sh would add --jobs  # the caller's build-dir override must not reach the fixture
            result = subprocess.run(
                ["bash", "-c", script], capture_output=True, text=True, env=env, timeout=60)
            argv = calls.read_text() if calls.exists() else ""
            self.not_checked = log.read_text() if log.exists() else ""
        return result.stdout.strip() + "|" + argv

    def test_a_failing_lane_fails_gates(self) -> None:
        out, argv = self._run_block(1).split("|", 1)
        self.assertEqual(out, "fail=1")
        calls = argv.splitlines()
        self.assertEqual(calls[0], "run --changed-from origin/main --label-base-failures")

    def test_a_gate_host_that_opted_out_runs_no_lane_and_records_nothing_here(self) -> None:
        # gates.sh records the refusal itself, once, before this block.
        out, argv = self._run_block(1, gate_host=1).split("|", 1)
        self.assertEqual(out, "fail=0")
        self.assertEqual(argv, "")
        self.assertEqual(self.not_checked, "")

    def test_both_lanes_run_and_a_passing_pair_stays_green(self) -> None:
        out, argv = self._run_block(0).split("|", 1)
        self.assertEqual(out, "fail=0")
        calls = argv.splitlines()
        self.assertEqual(len(calls), 4, calls)
        self.assertEqual(calls[0], "run --changed-from origin/main --label-base-failures")
        self.assertRegex(calls[1], r"^run --workflow \S+/\.github/workflows/workflow-lint\.yml "
                                   r"--changed-from origin/main --label-base-failures$")
        self.assertEqual(calls[2], "run --drift-fast --build-dir auto "
                                   "--changed-from origin/main --label-base-failures")
        # Every lane's NOT CHECKED lines reach the summary's list, tagged by lane.
        self.assertEqual(self.not_checked.count("NOT CHECKED locally: needs-build"), 4)
        self.assertIn("[pr-fast] NOT CHECKED", self.not_checked)
        self.assertEqual(calls[3], "run --ctest-python --changed-from origin/main "
                                   "--label-base-failures")


class SyncJobLaneTests(unittest.TestCase):
    """The sync-job lane: advisory steps report without failing; slow ones are diff-scoped."""

    def _report(self, entries):
        import argparse
        import contextlib
        import io
        args = argparse.Namespace(jobs=2, label_base_failures=False, changed_from=None)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = lane._run_and_report(args, argparse.ArgumentParser(), entries, 0.0)
        return code, out.getvalue()

    def _entry(self, root: pathlib.Path, name: str, exit_code: int, advisory: bool):
        script = root / f"{name}.py"
        script.write_text(f"raise SystemExit({exit_code})\n", encoding="utf-8")
        return {"name": name, "argv": [str(script)], "cwd": str(root), "advisory": advisory}

    def test_an_advisory_failure_is_reported_and_does_not_fail_the_run(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            root = pathlib.Path(raw)
            code, out = self._report([self._entry(root, "ok", 0, False),
                                      self._entry(root, "soft", 1, True)])
        self.assertEqual(code, 0)
        self.assertIn("ADVISORY (CI continues on error): soft", out)
        self.assertIn("1 advisory failure(s) reported above", out)

    def test_a_required_failure_still_fails_the_run(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            root = pathlib.Path(raw)
            code, _ = self._report([self._entry(root, "hard", 1, False),
                                    self._entry(root, "soft", 1, True)])
        self.assertEqual(code, 1)


class WorkflowEntriesTests(unittest.TestCase):
    """The workflow-lint list is read from the workflow, and scoped like the lane."""

    def _workflow(self, root: pathlib.Path) -> pathlib.Path:
        for name in ("test_contract.py", "test_other.py", "portability.py"):
            (root / "tools" / "scripts").mkdir(parents=True, exist_ok=True)
            (root / "tools" / "scripts" / name).write_text("pass\n", encoding="utf-8")
        (root / "tools" / "scripts" / "test_contract.py").write_text(
            'MANIFEST = ROOT / "test" / "cmake" / "design_import_tool_cli_tests.cmake"\n',
            encoding="utf-8")
        (root / "tools" / "ci").mkdir(parents=True, exist_ok=True)
        workflow = root / "workflow-lint.yml"
        workflow.write_text(
            "      - run: |\n"
            "          python3 -m pip install --quiet 'pyyaml>=6'\n"
            "          python3 tools/scripts/test_contract.py\n"
            "          python3 tools/scripts/test_other.py\n"
            "          python3 tools/scripts/portability.py tools/ci tools/scripts\n"
            "          python3 tools/scripts/test_missing.py\n"
            "          python3 - <<'PY'\n",
            encoding="utf-8")
        return workflow

    def test_every_repo_script_line_becomes_an_entry(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            entries = lane.workflow_entries(self._workflow(root), root)
        self.assertEqual(
            [e["name"] for e in entries],
            ["tools/scripts/test_contract.py", "tools/scripts/test_other.py",
             "tools/scripts/portability.py tools/ci tools/scripts"])
        self.assertTrue(all(e["cwd"] == "{repo}" for e in entries))

    def test_a_ctest_property_change_selects_the_contract_that_pins_it(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            entries = lane.workflow_entries(self._workflow(root), root)
            picked = lane.select_for_changes(
                entries, ["test/cmake/design_import_tool_cli_tests.cmake"], root)
        self.assertEqual([e["name"] for e in picked], ["tools/scripts/test_contract.py"])

    def test_a_checker_handed_a_directory_is_selected_by_a_change_inside_it(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            entries = lane.workflow_entries(self._workflow(root), root)
            picked = lane.select_for_changes(entries, ["tools/ci/new_runner.sh"], root)
        self.assertEqual([e["name"] for e in picked],
                         ["tools/scripts/portability.py tools/ci tools/scripts"])

    def test_every_local_skip_names_a_real_workflow_suite(self) -> None:
        # A skip for a suite the workflow no longer runs would hide nothing and
        # rot silently; a skip must name a live entry.
        names = {e["name"] for e in lane.workflow_entries()}
        names |= {e["name"] for e in lane.python_ctest_entries()}
        for skipped in lane.WORKFLOW_LOCAL_SKIPS:
            self.assertIn(skipped, names)

    def test_the_real_workflow_yields_its_contract_suites(self) -> None:
        # Control: the parser sees the real workflow, not an empty list.
        entries = lane.workflow_entries()
        self.assertGreaterEqual(len(entries), 40)
        self.assertIn("tools/scripts/test_ci_throughput_workflows.py",
                      [e["name"] for e in entries])


class BaseFailureTests(unittest.TestCase):
    """A red main is labelled pre-existing; a branch's own new failure still fails."""

    UNITTEST_A = "FAIL: test_a (suite.T.test_a)\n"
    UNITTEST_AB = "FAIL: test_a (suite.T.test_a)\nERROR: test_b (suite.T.test_b)\n"

    def test_failing_test_names_reads_unittest_pytest_and_plain_output(self) -> None:
        self.assertEqual(lane.failing_test_names(self.UNITTEST_AB),
                         {"suite.T.test_a", "suite.T.test_b"})
        self.assertEqual(lane.failing_test_names("FAILED tests/x.py::test_y - boom\n"),
                         {"tests/x.py::test_y"})
        self.assertEqual(lane.failing_test_names("FAIL: slow output bypasses capture\n"),
                         {"slow output bypasses capture"})

    def _r(self, rc, out):
        return {"name": "s", "returncode": rc, "output": out}

    def test_same_failures_on_base_are_pre_existing(self) -> None:
        on_base, _ = lane.base_verdict(self._r(1, self.UNITTEST_A), self._r(1, self.UNITTEST_AB))
        self.assertTrue(on_base)

    def test_a_new_failing_test_is_the_branch(self) -> None:
        on_base, why = lane.base_verdict(self._r(1, self.UNITTEST_AB), self._r(1, self.UNITTEST_A))
        self.assertFalse(on_base)
        self.assertIn("suite.T.test_b", why)

    def test_unprovable_cases_stay_failures(self) -> None:
        for branch, base in (
            (self._r(1, self.UNITTEST_A), self._r(0, "")),          # passes on base
            (self._r(1, self.UNITTEST_A), None),                    # absent on base
            (self._r(1, "Traceback, no names"), self._r(1, "x")),   # unnamed
            (self._r(None, self.UNITTEST_A), self._r(1, self.UNITTEST_A)),  # timeout
        ):
            with self.subTest(branch=branch, base=base):
                self.assertFalse(lane.base_verdict(branch, base)[0])

    def test_timeout_near_the_cap_is_reported_as_host_load(self) -> None:
        branch = self._r(None, "\nTIMEOUT after 120s\n")
        branch.update(timeout=120, seconds=120.0)
        base = self._r(0, "")
        base["seconds"] = 101.0
        on_base, why = lane.base_verdict(branch, base)
        self.assertFalse(on_base)
        self.assertIn("load timeout", why)

    def test_timeout_with_a_quick_base_fails_without_blaming_the_branch(self) -> None:
        branch = self._r(None, "\nTIMEOUT after 120s\n")
        branch.update(timeout=120, seconds=120.0)
        base = self._r(0, "")
        base["seconds"] = 20.0
        on_base, why = lane.base_verdict(branch, base)
        self.assertFalse(on_base)
        self.assertTrue(why.startswith("unexplained timeout: over its 120s cap here, 20.00s on the base"), why)
        # Control: a failure that is not a timeout keeps the plain attribution.
        self.assertEqual(lane.base_verdict(self._r(1, self.UNITTEST_A), base), (False, "passes on the base"))

    def test_an_unnamed_failure_identical_on_base_is_pre_existing(self) -> None:
        branch = self._r(1, "[Errno 2] No such file: /work/branch/planning/plan.md (0.08s)")
        base = self._r(1, "[Errno 2] No such file: /work/base/planning/plan.md (0.11s)")
        self.assertTrue(lane.base_verdict(branch, base, "/work/branch", "/work/base")[0])
        other = self._r(1, "[Errno 2] No such file: /work/base/planning/other.md (0.11s)")
        self.assertFalse(lane.base_verdict(branch, other, "/work/branch", "/work/base")[0])

    def test_a_shared_build_path_in_the_base_output_still_matches(self) -> None:
        out = "ERROR: 2 duplicates\n  /work/branch/build/test/a x\n"
        branch, base = self._r(1, out), self._r(1, out)
        self.assertTrue(lane.base_verdict(branch, base, "/work/branch", "/work/base")[0])

    def _git(self, repo: pathlib.Path, *args: str) -> str:
        return subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True,
                              text=True).stdout.strip()

    def _suite(self, failing: list[str]) -> str:
        body = "import unittest\nclass T(unittest.TestCase):\n"
        for name in ("a", "b"):
            body += f"    def test_{name}(self):\n        self.assertTrue({name not in failing})\n"
        return body + "unittest.main()\n"

    def _repo(self, root: pathlib.Path, base_failing: list[str], head_failing: list[str]):
        repo = root / "repo"
        repo.mkdir()
        self._git(repo, "init", "-q", "-b", "main")
        self._git(repo, "config", "user.email", "t@example.com")
        self._git(repo, "config", "user.name", "t")
        self._git(repo, "config", "commit.gpgsign", "false")
        (repo / "suite.py").write_text(self._suite(base_failing), encoding="utf-8")
        self._git(repo, "add", "suite.py")
        self._git(repo, "commit", "-q", "-m", "base")
        base = self._git(repo, "rev-parse", "HEAD")
        (repo / "suite.py").write_text(self._suite(head_failing), encoding="utf-8")
        (repo / "other.txt").write_text("x", encoding="utf-8")
        self._git(repo, "add", "suite.py", "other.txt")
        self._git(repo, "commit", "-q", "-m", "head")
        entries = [entry("suite", ["{repo}/suite.py"])]
        failed = [r for r in lane.run(entries, repo=repo, stream=io.StringIO())
                  if r["returncode"] != 0]
        self.assertEqual(len(failed), 1)
        return lane.rerun_on_base(failed, entries, base, repo=repo)["suite"], repo

    def test_a_red_base_is_labelled_and_leaves_no_checkout(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            (on_base, why), repo = self._repo(pathlib.Path(tmp), ["a"], ["a"])
            worktrees = self._git(repo, "worktree", "list")
        self.assertTrue(on_base, why)
        self.assertEqual(len(worktrees.splitlines()), 1, worktrees)

    def test_control_a_failure_the_branch_added_still_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            (on_base, why), _ = self._repo(pathlib.Path(tmp), ["a"], ["a", "b"])
        self.assertFalse(on_base)
        self.assertIn("test_b", why)


class CtestLaneTests(unittest.TestCase):
    """The pr-fast and ctest-Python lanes run what ctest registered, as ctest would."""

    def test_verdict_honours_ctest_properties(self) -> None:
        self.assertEqual(lane.ctest_verdict({"skip_return_code": 77}, 77, ""), 0)
        self.assertEqual(lane.ctest_verdict({"pass_regex": ["a.*b"]}, 3, "a\nb"), 0)
        self.assertEqual(lane.ctest_verdict({"pass_regex": ["zzz"]}, 0, "ok"), 1)
        self.assertEqual(lane.ctest_verdict({"will_fail": True}, 1, ""), 0)
        self.assertEqual(lane.ctest_verdict({"will_fail": True}, 0, ""), 1)
        self.assertEqual(lane.ctest_verdict({}, 2, ""), 2)
        # SKIP_REGULAR_EXPRESSION is a skip whatever the exit code or pass regex.
        skip = {"skip_regex": ["thing_skipped="], "pass_regex": ["thing_verified="]}
        self.assertEqual(lane.ctest_verdict(skip, 1, "thing_skipped=no plan"), 0)
        self.assertEqual(lane.ctest_verdict(skip, 1, "thing_failed"), 1)
        self.assertEqual(lane.ctest_verdict(skip, 0, "thing_verified=1"), 0)

    def test_build_paths_stay_absolute_for_a_base_rerun(self) -> None:
        repo = pathlib.Path("/work/branch")
        build = repo / "build"
        entry = lane._entry_from_command(
            "inv", ["/usr/bin/python3", "/work/branch/tools/inv.py", "--build-dir",
                    "/work/branch/build"], {"WORKING_DIRECTORY": "/work/branch/build/test"},
            repo, build)
        # Checkout paths follow the run to the base; the build tree does not.
        self.assertEqual(entry["argv"][1:], ["{repo}/tools/inv.py", "--build-dir", "/work/branch/build"])
        self.assertEqual(entry["cwd"], "/work/branch/build/test")

    def test_a_build_older_than_the_manifests_is_stale(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "test" / "cmake").mkdir(parents=True)
            (root / "build").mkdir()
            manifest = root / "test" / "cmake" / "x_tests.cmake"
            stamp = root / "build" / "CTestTestfile.cmake"
            manifest.write_text("")
            stamp.write_text("")
            os.utime(manifest, (1000, 1000))
            os.utime(stamp, (2000, 2000))
            self.assertFalse(lane.build_is_stale(root / "build", root))
            os.utime(manifest, (3000, 3000))
            self.assertTrue(lane.build_is_stale(root / "build", root))

    def test_any_cmake_input_newer_than_the_configure_makes_it_stale(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "inspect").mkdir()
            (root / "build").mkdir()
            cmake = root / "inspect" / "CMakeLists.txt"
            cmake.write_text("")
            outside = pathlib.Path(tmp).resolve().parent / "not-in-checkout.cmake"
            (root / "build" / "build.ninja").write_text(
                "build build.ninja /x/y: RERUN_CMAKE | "
                f"{cmake} {root}/build/CMakeCache.txt {outside} || cmake_object_order\n")
            stamp = root / "build" / "CTestTestfile.cmake"
            stamp.write_text("")
            os.utime(cmake, (1000, 1000))
            os.utime(stamp, (2000, 2000))
            self.assertEqual(lane.cmake_inputs(root / "build", root),
                             [cmake, root / "build" / "CMakeCache.txt"])
            self.assertFalse(lane.build_is_stale(root / "build", root))
            # A checkout switch rewrites the file after the configure: the
            # build now describes another tree (not a test manifest at all).
            os.utime(cmake, (3000, 3000))
            self.assertTrue(lane.build_is_stale(root / "build", root))

    def test_a_missing_working_directory_is_a_failure_not_a_crash(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            results = lane.run([{"name": "x", "raw": True, "argv": ["true"],
                                 "cwd": "{repo}/absent"}],
                               repo=pathlib.Path(tmp), stream=io.StringIO())
        self.assertEqual(results[0]["returncode"], 1)
        self.assertIn("working directory does not exist", results[0]["output"])

    def _tree(self, root: pathlib.Path) -> None:
        (root / "test" / "cmake").mkdir(parents=True)
        (root / "tools" / "ci").mkdir(parents=True)
        (root / "tools" / "ci" / "source_selftests.json").write_text(
            json.dumps({"schema_version": 1, "tests": [{"name": "m", "argv": ["{repo}/tools/moved.py"]}]}))
        (root / "test" / "cmake" / "pr_fast_tests.cmake").write_text(
            "add_test(NAME fast-one COMMAND ${Python3_EXECUTABLE}\n"
            '    "${CMAKE_SOURCE_DIR}/tools/fast.py" --flag)\n'
            "set_tests_properties(fast-one PROPERTIES TIMEOUT 42 SKIP_RETURN_CODE 77\n"
            "    # A host without the plan skips.\n"
            '    SKIP_REGULAR_EXPRESSION "fast_skipped=")\n'
            "add_test(NAME fast-needs-build COMMAND ${Python3_EXECUTABLE}\n"
            '    "${CMAKE_SOURCE_DIR}/tools/inv.py" --build-dir "${CMAKE_BINARY_DIR}")\n'
            "set(PULP_PR_FAST_TESTS\n    fast-one\n    fast-needs-build  # comment\n)\n")
        (root / "test" / "cmake" / "other_tests.cmake").write_text(
            "add_test(NAME contract COMMAND ${Python3_EXECUTABLE}\n"
            '    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/contract.py")\n'
            "add_test(NAME moved COMMAND ${Python3_EXECUTABLE} \"${CMAKE_SOURCE_DIR}/tools/moved.py\")\n"
            "add_test(NAME binary COMMAND pulp-test-thing)\n")
        for name in ("fast.py", "inv.py", "contract.py", "moved.py"):
            (root / "tools" / name).write_text("pass\n")

    def test_pr_fast_members_are_read_from_the_manifests(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            entries, not_checked = lane.ctest_label_entries_from_source("pr-fast", root)
        self.assertEqual([e["name"] for e in entries], ["fast-one"])
        self.assertEqual(entries[0]["argv"][1:], ["{repo}/tools/fast.py", "--flag"])
        self.assertEqual((entries[0]["timeout"], entries[0]["skip_return_code"]), (42.0, 77))
        self.assertEqual(entries[0]["skip_regex"], ["fast_skipped="])
        self.assertIn("CMAKE_BINARY_DIR", not_checked["fast-needs-build"])

    def test_a_configure_time_timeout_falls_back_to_the_default(self) -> None:
        # pulp_scaled_test_timeout() leaves TIMEOUT as a variable, which a
        # source read cannot evaluate; float() on it used to raise.
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            (root / "test" / "cmake" / "scaled_tests.cmake").write_text(
                "pulp_scaled_test_timeout(_scaled_timeout 60)\n"
                "add_test(NAME scaled COMMAND ${Python3_EXECUTABLE}\n"
                '    "${CMAKE_SOURCE_DIR}/tools/contract.py")\n'
                "set_tests_properties(scaled PROPERTIES TIMEOUT ${_scaled_timeout})\n",
                encoding="utf-8")
            entries, not_checked = lane.static_ctest_entries(["scaled", "fast-one"], root)
        by_name = {e["name"]: e for e in entries}
        self.assertEqual(sorted(by_name), ["fast-one", "scaled"], not_checked)
        self.assertNotIn("timeout", by_name["scaled"])
        # Control: a literal TIMEOUT beside it is still read.
        self.assertEqual(by_name["fast-one"]["timeout"], 42.0)

    def test_python_ctests_exclude_the_other_lanes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            entries = lane.python_ctest_entries(root)
        # Not the pr-fast member, not the manifest's script, not a binary; the
        # current source dir resolves to test/, as the include() gives it.
        self.assertEqual([e["name"] for e in entries], ["contract"])
        self.assertEqual(entries[0]["argv"][1], "{repo}/test/../tools/contract.py")

    def test_a_directory_walking_contract_is_selected_by_a_change_inside(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "test" / "cmake").mkdir(parents=True)
            (root / "tools").mkdir()
            (root / "tools" / "walker.py").write_text(
                'for p in (REPO / "test").rglob("*.cmake"): pass\n')
            (root / "tools" / "reader.py").write_text('open("test/x.cmake")\n')
            entries = [entry("walker", ["{repo}/tools/walker.py"]),
                       entry("reader", ["{repo}/tools/reader.py"])]
            picked = lane.select_for_changes(entries, ["test/cmake/new_tests.cmake"], root)
        # The walker reads everything under test/; the reader names one other file.
        self.assertEqual([e["name"] for e in picked], ["walker"])


class ImportClosureSelectionTests(unittest.TestCase):
    """A changed module selects every suite that loads it through repo imports."""

    def _repo(self, root: pathlib.Path) -> list[dict]:
        scripts = root / "tools" / "scripts"
        scripts.mkdir(parents=True)
        (scripts / "census.py").write_text("def header_names(): return []\n")
        (scripts / "batch_attr.py").write_text("import census\n")
        (scripts / "test_batch.py").write_text(
            "import sys, pathlib\nsys.path.insert(0, str(pathlib.Path(__file__).parent))\n"
            "import batch_attr\n")
        (scripts / "test_ns.py").write_text("from tools.scripts import batch_attr\n")
        (scripts / "test_other.py").write_text("import json\n")
        subprocess.run(["git", "init", "-q"], cwd=root, check=True)
        return [entry("batch", ["{repo}/tools/scripts/test_batch.py"]),
                entry("ns", ["{repo}/tools/scripts/test_ns.py"]),
                entry("other", ["{repo}/tools/scripts/test_other.py"])]

    def test_a_module_two_imports_away_selects_its_suites(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            entries = self._repo(root)
            picked = lane.select_for_changes(entries, ["tools/scripts/census.py"], root)
        # Neither suite names census; each loads it through batch_attr, one by a
        # sys.path sibling import, one through the repo-root namespace.
        self.assertEqual([e["name"] for e in picked], ["batch", "ns"])

    def test_control_an_unimported_module_selects_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            entries = self._repo(root)
            (root / "tools" / "scripts" / "unused.py").write_text("x = 1\n")
            picked = lane.select_for_changes(entries, ["tools/scripts/unused.py"], root)
        self.assertEqual(picked, [])


class GateHostSafetyTests(unittest.TestCase):
    """A gate host leaves out suites that compile, and a capped base re-run leaves nothing behind."""

    def test_compiling_suites_are_dropped_and_named_not_the_rest(self) -> None:
        entries = [{"name": "tools/ci/test_object_deps.py", "argv": ["python3", "tools/ci/test_object_deps.py"]},
                   {"name": "ccache-pch", "argv": ["python3", "tools/scripts/test_ccache_pch_isolation.py"]},
                   {"name": "tools/scripts/test_check_installed_rpaths.py", "argv": []},
                   {"name": "tools/scripts/test_plain.py", "argv": ["python3", "tools/scripts/test_plain.py"]}]
        dropped = lane.drop_compiling(entries)
        self.assertEqual(sorted(dropped), ["ccache-pch", "tools/ci/test_object_deps.py",
                                           "tools/scripts/test_check_installed_rpaths.py"])
        self.assertEqual([e["name"] for e in entries], ["tools/scripts/test_plain.py"])

    def test_every_compiling_suite_named_in_the_review_is_listed(self) -> None:
        self.assertEqual(sorted(lane.COMPILING_SUITES), [
            "test_ccache_pch_isolation.py", "test_check_installed_rpaths.py", "test_commit_bound_cmake.py",
            "test_forge_catalog_install.py", "test_macos_bundle_otool.py", "test_object_deps.py",
            "test_vellum_sdk_consumer.py"])

    def test_the_real_registrations_of_the_ninja_suites_are_left_out(self) -> None:
        # On a host that refuses ninja they failed, and so did origin/main: "pre-existing on base".
        entries = lane.python_ctest_entries()
        dropped = lane.drop_compiling(entries)
        kept = {e["name"] for e in entries}
        for name in ("commit-bound-cmake-selftest", "cmake-forge-catalog-install"):
            self.assertIn(name, dropped)
            self.assertNotIn(name, kept)

    def test_the_lane_leaves_out_the_labels_the_required_gate_leaves_out(self) -> None:
        sys.path.insert(0, str(HERE))
        import ctest_gate_args  # noqa: PLC0415
        self.assertEqual(lane.shared_host_labels(), frozenset(ctest_gate_args.SHARED_HOST_LABEL_EXCLUDE.split("|")))
        self.assertTrue({"validation", "slow", "performance", "bench", "quality-lab"} <= lane.shared_host_labels())
        # And the gate's own set is the shared one plus source-selftest, so the lane never excludes less.
        self.assertTrue(lane.shared_host_labels() <= frozenset(ctest_gate_args.GATE_LABEL_EXCLUDE.split("|")))

    def test_a_performance_labelled_timing_test_is_excluded_on_the_real_tree_and_kept_without_the_filter(self) -> None:
        name = "graph-paced-timing-matrix-wall-clock"
        everything = [e["name"] for e in lane.python_ctest_entries()]
        filtered = [e["name"] for e in lane.python_ctest_entries(exclude_labels=lane.shared_host_labels())]
        self.assertIn(name, everything, "control: the unfiltered lane does contain it")
        self.assertNotIn(name, filtered)
        entry = next(e for e in lane.python_ctest_entries() if e["name"] == name)
        self.assertIn("performance", entry["labels"])
        # An unlabelled-for-load test stays.
        self.assertTrue(set(filtered) < set(everything) and len(filtered) > 100)

    def test_a_registration_environment_that_names_the_source_dir_points_at_the_checkout_being_run(self) -> None:
        # PYTHONPATH=${CMAKE_SOURCE_DIR} stayed literal, so the suite could not import from the repo
        # root: it failed in this lane (and on origin/main) while passing on its own.
        entry = next(e for e in lane.python_ctest_entries() if e["name"] == "harness-differential-contract-selftest")
        self.assertEqual(entry["env"], {"PYTHONPATH": "{repo}"})
        result = lane.run([entry], stream=__import__("io").StringIO())[0]
        self.assertEqual(result["returncode"], 0, result.get("output"))
        # Control: the literal the lane used to pass really does fail this suite.
        broken = {**entry, "env": {"PYTHONPATH": "${CMAKE_SOURCE_DIR}"}}
        self.assertNotEqual(lane.run([broken], stream=__import__("io").StringIO())[0]["returncode"], 0)

    def _repo(self, tmp: pathlib.Path) -> pathlib.Path:
        repo = tmp / "repo"
        repo.mkdir()
        for cmd in (["git", "init", "-q", "-b", "main"],
                    ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q",
                     "--allow-empty", "-m", "x"]):
            subprocess.run(cmd, cwd=repo, check=True, capture_output=True)
        return repo

    def _holders(self, tmp: pathlib.Path) -> list[str]:
        return sorted(p.name for p in tmp.glob(".source-selftests-base-*"))

    def _enter_and_wait(self, repo: pathlib.Path) -> subprocess.Popen:
        code = ("import sys,time,pathlib\n"
                f"sys.path.insert(0, {str(HERE)!r})\n"
                "import source_selftests as l\n"
                f"with l.base_checkout('HEAD', pathlib.Path({str(repo)!r})) as b:\n"
                "    print('ready', flush=True)\n"
                "    time.sleep(60)\n")
        proc = subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.PIPE, text=True, encoding="utf-8")
        self.assertEqual(proc.stdout.readline().strip(), "ready")
        return proc

    def test_a_term_during_the_base_rerun_removes_the_checkout_and_its_registration(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            repo = self._repo(root)
            proc = self._enter_and_wait(repo)
            self.assertEqual(len(self._holders(root)), 1)
            proc.terminate()
            proc.wait(timeout=30)
            self.assertEqual(self._holders(root), [])
            listed = subprocess.run(["git", "worktree", "list"], cwd=repo, capture_output=True, text=True,
                                encoding="utf-8").stdout
            self.assertEqual(len(listed.strip().splitlines()), 1, listed)

    def test_control_a_leaked_checkout_is_what_the_old_code_left(self) -> None:
        # Killing with SIGKILL cannot run any cleanup, so this proves the harness sees a leftover at all.
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            repo = self._repo(root)
            proc = self._enter_and_wait(repo)
            proc.kill()
            proc.wait(timeout=30)
            self.assertEqual(len(self._holders(root)), 1)


class BuildDirChoiceTests(unittest.TestCase):
    """The pr-fast lane reads the build that is current, not the one named build/."""

    def _build(self, root: pathlib.Path, name: str, generator: str, mtime: float) -> pathlib.Path:
        build = root / name
        build.mkdir()
        (build / "CMakeCache.txt").write_text(f"CMAKE_GENERATOR:INTERNAL={generator}\n")
        stamp = build / "CTestTestfile.cmake"
        stamp.write_text("")
        os.utime(stamp, (mtime, mtime))
        return build

    def _tree(self, root: pathlib.Path) -> None:
        (root / "test" / "cmake").mkdir(parents=True)
        manifest = root / "test" / "cmake" / "x_tests.cmake"
        manifest.write_text("")
        os.utime(manifest, (2000, 2000))

    def test_a_stale_makefiles_build_loses_to_a_current_build_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            # build/ is even the NEWER configure; only its generator disqualifies it.
            self._build(root, "build", "Unix Makefiles", 3500)
            gate = self._build(root, "build-gate", "Ninja", 3000)
            chosen, why = lane.choose_build_dir(root, {})
        self.assertEqual(chosen, gate)
        self.assertIn("build: generator is Unix Makefiles, not Ninja", why)

    def test_a_stale_ninja_build_is_passed_over(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            self._build(root, "build", "Ninja", 1000)
            chosen, why = lane.choose_build_dir(root, {})
        self.assertIsNone(chosen)
        self.assertIn("configured before its CMake inputs last changed", why)

    def test_the_newest_of_two_current_builds_wins(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            self._build(root, "build", "Ninja", 3000)
            newer = self._build(root, "build-macos", "Ninja", 4000)
            self.assertEqual(lane.choose_build_dir(root, {})[0], newer)

    def test_the_declared_build_dir_wins(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            self._build(root, "build-gate", "Ninja", 4000)
            mine = self._build(root, "elsewhere", "Unix Makefiles", 1000)
            env = {lane.GATES_BUILD_DIR_ENV: str(mine)}
            self.assertEqual(lane.choose_build_dir(root, env), (mine, "from PULP_GATES_BUILD_DIR"))

    def test_a_declared_temporary_configure_only_tree_is_never_adopted(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            temp = self._build(root, lane.CONFIGURE_ONLY_PREFIX + "abc123", "Ninja", 4000)
            alias = root / "mine"
            alias.symlink_to(temp)
            for declared in (str(temp), temp.name, str(alias)):
                with self.subTest(declared=declared):
                    chosen, why = lane.choose_build_dir(root, {lane.GATES_BUILD_DIR_ENV: declared})
                    self.assertIsNone(chosen)
                    self.assertIn("temporary configure_only.py tree", why)

    def _vellum(self, build: pathlib.Path, option: str = "PULP_ENABLE_PULP_VELLUM", value: str = "ON") -> None:
        with (build / "CMakeCache.txt").open("a", encoding="utf-8") as cache:
            cache.write(f"{option}:BOOL={value}\n")

    def test_a_vellum_enabled_build_is_passed_over_for_the_default_profile(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            # The Vellum tree is the NEWER configure; only its options disqualify it.
            self._vellum(self._build(root, "build-vellum", "Ninja", 4000), "PULP_ENABLE_PULP_VELLUM_GRAPH")
            plain = self._build(root, "build", "Ninja", 3000)
            chosen, why = lane.choose_build_dir(root, {})
        self.assertEqual(chosen, plain)
        self.assertIn("build-vellum: Vellum options on (PULP_ENABLE_PULP_VELLUM_GRAPH)", why)

    def test_a_vellum_only_checkout_has_no_usable_build(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            self._vellum(self._build(root, "build", "Ninja", 3000), "PULP_ENABLE_RMLUI_ADAPTER")
            chosen, why = lane.choose_build_dir(root, {})
        self.assertIsNone(chosen)
        self.assertIn("Vellum options on", why)

    def test_control_vellum_switches_that_are_off_do_not_disqualify(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._tree(root)
            build = self._build(root, "build", "Ninja", 3000)
            self._vellum(build, "PULP_ENABLE_PULP_VELLUM", "OFF")
            self._vellum(build, "VELLUM_ENABLE_MIRROR", "ON")  # the Vellum repo's own switch, not Pulp's
            self.assertEqual(lane.choose_build_dir(root, {})[0], build)

    def test_no_build_says_so(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            chosen, why = lane.choose_build_dir(pathlib.Path(tmp), {})
        self.assertIsNone(chosen)
        self.assertIn("no build*/CMakeCache.txt", why)


class GatesVerdictTests(unittest.TestCase):
    """A NOT CHECKED suite can never read as a plain green verdict."""

    GATES = HERE.parent / "scripts" / "gates.sh"

    def _verdict(self, fail: int, not_checked: str, gate_host: int = 0) -> subprocess.CompletedProcess:
        text = self.GATES.read_text(encoding="utf-8")
        summary = text[text.index("# ── Summary"):]
        with tempfile.TemporaryDirectory() as tmp:
            log = pathlib.Path(tmp) / "nc.log"
            log.write_text(not_checked, encoding="utf-8")
            script = (f"fail={fail}\ngate_host_builds_skipped={gate_host}\n"
                      f"not_checked_log={str(log)!r}\n" + summary)
            return subprocess.run(["bash", "-c", script], capture_output=True, text=True,
                                  timeout=60)

    def test_control_nothing_skipped_is_a_plain_pass(self) -> None:
        r = self._verdict(0, "")
        self.assertEqual(r.returncode, 0)
        self.assertIn("gates: ✓ all gates pass", r.stderr)

    def test_diff_coverage_hint_follows_the_gate_host_flag(self) -> None:
        plain = self._verdict(0, "")
        self.assertIn("Diff-coverage NOT run (slow)", plain.stderr)
        refused = self._verdict(0, "[gate-host] NOT CHECKED: suites\n", gate_host=1)
        self.assertIn("refused on this gate host", refused.stderr)
        self.assertNotIn("Diff-coverage NOT run (slow)", refused.stderr)

    def test_not_checked_items_are_listed_and_qualify_the_verdict(self) -> None:
        r = self._verdict(0, "[pr-fast] NOT CHECKED locally: a (x)\n"
                             "[pr-fast] NOT CHECKED locally: b (y)\n")
        self.assertEqual(r.returncode, 0)
        self.assertIn("NOT CHECKED here (2)", r.stderr)
        self.assertIn("[pr-fast] NOT CHECKED locally: b (y)", r.stderr)
        self.assertIn("gates: ✓ PASSED WITH 2 NOT CHECKED", r.stderr)
        self.assertNotIn("all gates pass", r.stderr)

    def test_no_usable_build_is_named_in_the_verdict(self) -> None:
        r = self._verdict(0, "[pr-fast] NO USABLE BUILD: build: generator is Unix Makefiles, "
                             "not Ninja; members that need a configured build are not checked\n")
        self.assertIn("gates: no usable configured build: build: generator is Unix Makefiles", r.stderr)
        self.assertNotIn("all gates pass", r.stderr)

    def test_a_failure_still_fails(self) -> None:
        r = self._verdict(1, "[pr-fast] NOT CHECKED locally: a (x)\n")
        self.assertEqual(r.returncode, 1)
        self.assertIn("one or more gates failed", r.stderr)


class CensusProfileTests(unittest.TestCase):
    """Census checks run only against a build of the scope the census measured."""

    FEATURES = {"PULP_HAS_SKIA": "ON", "PULP_ENABLE_JS": "ON"}

    def _repo(self, root: pathlib.Path) -> None:
        scripts = root / "tools" / "scripts"
        scripts.mkdir(parents=True)
        for name in ("consumption_census.py", "json_schema_lite.py"):
            (scripts / name).write_text((HERE.parent / "scripts" / name).read_text())
        (root / "docs" / "status").mkdir(parents=True)
        key = "darwin-arm64-js+skia"
        (root / lane.CENSUS_FILE).write_text(json.dumps({"profiles": {key: {
            "features": self.FEATURES,
            "build_scope": {"PULP_BUILD_TESTS": "ON", "PULP_BUILD_EXAMPLES": "OFF"}}}}))
        (root / "test" / "cmake").mkdir(parents=True)
        manifest = root / "test" / "cmake" / "x_tests.cmake"
        manifest.write_text("")
        os.utime(manifest, (1000, 1000))

    def _build(self, root: pathlib.Path, name: str, examples: str, mtime: float,
               system: str = "Darwin") -> pathlib.Path:
        build = root / name
        build.mkdir()
        (build / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n")
        stamp = build / "CTestTestfile.cmake"
        stamp.write_text("")
        os.utime(stamp, (mtime, mtime))
        (build / lane.CENSUS_FACTS).write_text(json.dumps({
            "system_name": system, "system_processor": "arm64",
            "features": {**self.FEATURES, "PULP_BUILD_TESTS": "ON",
                         "PULP_BUILD_EXAMPLES": examples}}))
        return build

    def test_examples_on_is_named_as_the_difference(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._repo(root)
            build = self._build(root, "build-gate", "ON", 2000)
            profile, diffs = lane.census_mismatch(build, root)
        self.assertEqual(profile, "darwin-arm64-js+skia")
        self.assertEqual(diffs, ["PULP_BUILD_EXAMPLES=ON (profile OFF)"])

    def test_control_a_profile_build_matches(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._repo(root)
            self.assertIsNone(lane.census_mismatch(self._build(root, "b", "OFF", 2000), root))

    def test_an_unrecorded_profile_is_left_to_the_census(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._repo(root)
            build = self._build(root, "b", "ON", 2000, system="Linux")
            self.assertIsNone(lane.census_mismatch(build, root))

    def test_census_tests_are_set_aside_and_the_rest_kept(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._repo(root)
            build = self._build(root, "b", "ON", 2000)
            entries = [
                {"name": "consumption-census-drift", "argv": [
                    "py", "{repo}/tools/scripts/consumption_census.py", "--check",
                    "--build-dir", str(build)]},
                {"name": "consumption-census-schema", "argv": [
                    "py", "{repo}/tools/scripts/consumption_census.py", "--validate-only"]},
                {"name": "other", "argv": ["py", "{repo}/x.py", "--build-dir", str(build)]},
            ]
            aside = lane.set_aside_census_tests(entries, build, root)
        self.assertEqual(list(aside), ["consumption-census-drift"])
        self.assertIn("PULP_BUILD_EXAMPLES=ON (profile OFF)", aside["consumption-census-drift"])
        self.assertEqual([e["name"] for e in entries], ["consumption-census-schema", "other"])

    def test_auto_prefers_the_build_the_census_measured(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            self._repo(root)
            gate = self._build(root, "build-gate", "OFF", 2000)
            self._build(root, "build-examples", "ON", 3000)
            chosen, why = lane.choose_build_dir(root, {})
        self.assertEqual(chosen, gate)
        self.assertIn("matches the census profile", why)


class DefaultWorkersTests(unittest.TestCase):
    def test_governor_share_wins(self):
        self.assertEqual(lane.default_workers({"PULP_BUILD_JOBS": "2"}, cpus=10), 2)

    def test_unset_is_bounded_not_whole_machine(self):
        self.assertEqual(lane.default_workers({}, cpus=10), 2)
        self.assertEqual(lane.default_workers({}, cpus=64), 16)
        self.assertEqual(lane.default_workers({"PULP_BUILD_JOBS": "x"}, cpus=64), 16)


class ImpactScopeTests(unittest.TestCase):
    """--impact-scope narrows only a docs-only diff, and fails closed."""

    REAL = lane.REPO_ROOT

    def entries(self):
        return lane.load_manifest(self.REAL / "tools" / "ci" / "source_selftests.json")

    def test_code_diff_runs_every_entry(self):
        # Positive control: a code change keeps the whole manifest.
        entries = self.entries()
        for files in (["core/view/src/widgets.cpp"],
                      ["tools/scripts/classify_changes.py", "docs/guides/local-ci.md"],
                      [".github/workflows/build.yml"]):
            kept, change_class = lane.impact_scope(entries, "unused", self.REAL, files=files)
            self.assertNotEqual(change_class, "docs-only", files)
            self.assertEqual(len(kept), len(entries), files)

    def test_docs_only_diff_runs_a_subset_that_includes_its_readers(self):
        entries = self.entries()
        kept, change_class = lane.impact_scope(
            entries, "unused", self.REAL,
            files=["docs/reports/a9-edit-replay-evidence-20261112.md"])
        self.assertEqual(change_class, "docs-only")
        self.assertLess(len(kept), len(entries))
        names = {e["name"] for e in kept}
        # framework_neutrality_check walks docs/: it can read the change.
        self.assertIn("framework-neutrality-selftest", names)

    def test_entry_naming_a_changed_doc_is_selected(self):
        entries = self.entries()
        kept, _ = lane.impact_scope(entries, "unused", self.REAL, files=["planning"])
        self.assertIn("planning-gitlink-guard-selftest", {e["name"] for e in kept})

    def test_unreadable_diff_runs_every_entry(self):
        entries = self.entries()
        with mock.patch.object(lane, "diff_names", return_value=None):
            kept, change_class = lane.impact_scope(entries, "bogus", self.REAL)
        self.assertEqual(change_class, "code:unknown")
        self.assertEqual(len(kept), len(entries))

    def test_classifier_error_runs_every_entry(self):
        entries = self.entries()
        with mock.patch.object(lane, "_load_classifier", side_effect=RuntimeError("boom")):
            with contextlib.redirect_stdout(io.StringIO()):
                kept, change_class = lane.impact_scope(
                    entries, "unused", self.REAL, files=["docs/a.md"])
        self.assertEqual(change_class, "code:unknown")
        self.assertEqual(len(kept), len(entries))

    def test_whole_tree_scan_that_mentions_docs_is_selected(self):
        script = REPO / "tools" / "scripts" / "test_scan_docs.py"
        script.write_text("import pathlib\nfor p in pathlib.Path('.').rglob('*.md'):\n    pass\n", encoding="utf-8")
        other = REPO / "tools" / "scripts" / "test_scan_code.py"
        other.write_text("import pathlib\nfor p in pathlib.Path('.').rglob('*.cpp'):\n    pass\n", encoding="utf-8")
        entries = [{"name": "scan-docs", "argv": ["{repo}/tools/scripts/test_scan_docs.py"]},
                   {"name": "scan-code", "argv": ["{repo}/tools/scripts/test_scan_code.py"]}]
        kept = lane.select_for_docs_only(entries, ["docs/new.md"], REPO)
        self.assertEqual([e["name"] for e in kept], ["scan-docs"])

    def test_cli_rejects_impact_scope_with_another_selector(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            lane.main(["run", "--impact-scope", "HEAD^1", "--changed-from", "origin/main"])

    def test_lane_workflow_passes_the_impact_scope_to_both_parts(self):
        text = lane.LANE_WORKFLOW.read_text(encoding="utf-8")
        # Pull requests only: a merge group lands every entry ahead of it.
        self.assertEqual(
            text.count("IMPACT_BASE: ${{ github.event_name == 'pull_request' && 'HEAD^1' || '' }}"), 2)
        self.assertNotIn("merge_group.base_sha || github.event_name == 'pull_request'", text)
        for needle in ("--part shared ${IMPACT_BASE:+--impact-scope",
                       "--shard ${{ matrix.shard }}/2 ${IMPACT_BASE:+--impact-scope"):
            self.assertIn(needle, text)


import prepush_fixtures as prepush  # noqa: E402


def _sample_path(glob: str) -> str:
    """One concrete path a repo glob matches."""
    return (glob.replace("**/", "a/").replace("**", "a/b.txt")
            .replace("*", "a").replace("?", "a"))


class PrepushTriggerTests(unittest.TestCase):
    """Each declared read in tools/ci/prepush_triggers.json selects its test."""

    @classmethod
    def setUpClass(cls) -> None:
        repo = lane.REPO_ROOT
        cls.repo = repo
        cls.workflow = repo / ".github" / "workflows" / "version-skill-check.yml"
        cls.triggers = prepush.load_triggers(prepush.TRIGGERS)
        cls.entries, _ = prepush.candidates(repo, cls.workflow, lane.MANIFEST, cls.triggers)

    def _selected_keys(self, changed: list[str]) -> set[str]:
        return {prepush.source_key(e, self.repo)
                for e in prepush.select(self.entries, changed, self.repo, self.workflow)}

    def test_every_key_names_a_candidate(self) -> None:
        keys = {prepush.source_key(e, self.repo) for e in self.entries}
        self.assertEqual(sorted(set(self.triggers) - keys), [])

    def test_each_trigger_selects_its_test(self) -> None:
        for script, globs in self.triggers.items():
            for glob in globs:
                path = _sample_path(glob)
                with self.subTest(script=script, glob=glob, path=path):
                    self.assertTrue(lane.glob_match(glob, path))
                    self.assertIn(script, self._selected_keys([path]))

    def test_new_forge_catalog_files_select_the_registry_in_both_lanes(self) -> None:
        # Use names outside the current catalog. Deleting a trigger must
        # not silently delete the corresponding coverage from this test.
        key = "tools/scripts/test_dsp_capability_registry.py"
        # The source lane has no pre-push 'reads' attached to its manifest.
        source = [e for e in lane.load_manifest() if prepush.source_key(e, self.repo) == key]
        push = [e for e in self.entries if prepush.source_key(e, self.repo) == key]
        self.assertTrue(source)
        self.assertTrue(push)
        for path, expected in (
            ("core/host/include/pulp/host/forge_zz_new_catalog.hpp", True),
            ("core/host/include/pulp/host/detail/forge_zz_new_catalog_descriptor.hpp", True),
            ("core/host/src/forge_zz_new_catalog.cpp", True),
            ("core/host/include/pulp/host/forge_zz_unrelated.hpp", False),
        ):
            with self.subTest(path=path, lane="source"):
                self.assertEqual(bool(lane.select_for_changes(source, [path], self.repo)), expected)
            with self.subTest(path=path, lane="pre-push"):
                self.assertEqual(bool(prepush.select(push, [path], self.repo, self.workflow)), expected)

    def test_a_new_cmake_module_selects_the_surfaces_suite(self) -> None:
        # test_version_bump_surfaces.py runs inside test_gates.py; the aggregate
        # is split so its module, not the two-minute aggregate, is selected.
        picked = self._selected_keys(["tools/cmake/PulpBrandNewModule.cmake"])
        self.assertIn("tools/scripts/test_version_bump_surfaces.py", picked)
        self.assertNotIn("tools/scripts/test_gates.py", picked)

    def test_any_file_under_tools_cmake_selects_the_surfaces_suite(self) -> None:
        # The explicit tools/cmake/** read: a file no Pulp*.cmake glob names.
        self.assertIn("tools/cmake/**",
                      self.triggers["tools/scripts/test_version_bump_surfaces.py"])
        picked = self._selected_keys(["tools/cmake/templates/zz-new.in"])
        self.assertIn("tools/scripts/test_version_bump_surfaces.py", picked)

    def test_an_untouched_path_runs_nothing_extra(self) -> None:
        self.assertEqual(self._selected_keys(["zz-untouched/notes-q7.dat"]), set())

    def test_a_trigger_does_not_fire_outside_its_glob(self) -> None:
        picked = self._selected_keys(["integrations/zz/notes.txt"])
        self.assertNotIn("tools/scripts/test_version_bump_surfaces.py", picked)


class PrepushSelectionRuleTests(unittest.TestCase):
    """The two selector rules the pre-push step added to select_for_changes."""

    def _tree(self, root: pathlib.Path) -> list[dict]:
        (root / "tools").mkdir()
        (root / "tools" / "test_globber.py").write_text(
            'MODULES = ("tools/cmake/Pulp*.cmake",)\n', encoding="utf-8")
        (root / "tools" / "test_builder.py").write_text(
            'P = ROOT / "tools" / "cmake"\n', encoding="utf-8")
        return [entry("globber", ["{repo}/tools/test_globber.py"]),
                entry("builder", ["{repo}/tools/test_builder.py"], reads=["tools/cmake/**"])]

    def _names(self, changed: list[str]) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            return sorted(e["name"] for e in lane.select_for_changes(self._tree(root), changed, root))

    def test_a_glob_literal_selects_on_a_new_matching_file(self) -> None:
        self.assertEqual(self._names(["tools/cmake/PulpNew.cmake"]), ["builder", "globber"])

    def test_declared_reads_select_what_the_glob_literal_does_not(self) -> None:
        self.assertEqual(self._names(["tools/cmake/sub/helper.txt"]), ["builder"])

    def test_control_an_unrelated_path_selects_neither(self) -> None:
        self.assertEqual(self._names(["core/audio/src/buffer.cpp"]), [])

    def test_glob_match_semantics(self) -> None:
        self.assertTrue(lane.glob_match("**/*.cmake", "a.cmake"))
        self.assertTrue(lane.glob_match("**/*.cmake", "x/y/a.cmake"))
        self.assertTrue(lane.glob_match("core/*/include/**", "core/view/include/p/a.hpp"))
        self.assertFalse(lane.glob_match("core/*/include/**", "core/view/src/include/a.hpp"))
        self.assertFalse(lane.glob_match("tools/cmake/Pulp*.cmake", "tools/cmake/sub/Pulp.cmake"))


class PrepushAggregateTests(unittest.TestCase):
    """An aggregate suite is split into the classes it imports, per module."""

    def test_split_keeps_exactly_the_imported_classes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            scripts = root / "tools" / "scripts"
            scripts.mkdir(parents=True)
            for name in ("test_alpha", "test_beta"):
                (scripts / f"{name}.py").write_text("import unittest\n", encoding="utf-8")
            (scripts / "test_all.py").write_text(
                "from test_alpha import A  # noqa: E402,F401\n"
                "from test_beta import (  # noqa: E402,F401\n"
                "    B1,\n    B2 as Renamed,\n)\n", encoding="utf-8")
            out = prepush.expand_aggregates(
                [entry("tools/scripts/test_all.py", ["{repo}/tools/scripts/test_all.py"],
                       cwd="{repo}")], root)
        self.assertEqual([e["argv"] for e in out], [
            ["-m", "unittest", "test_alpha.A"],
            ["-m", "unittest", "test_beta.B1", "test_beta.B2"],
        ])
        self.assertEqual(out[0]["cwd"], "{repo}/tools/scripts")

    def test_a_suite_with_its_own_tests_is_not_split(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "test_a.py").write_text("x = 1\n", encoding="utf-8")
            (root / "test_b.py").write_text("x = 1\n", encoding="utf-8")
            (root / "test_own.py").write_text(
                "from test_a import A\nfrom test_b import B\n"
                "class T:\n    def test_x(self): pass\n", encoding="utf-8")
            self.assertEqual(prepush.aggregate_members(root / "test_own.py"), {})


class _FakeClock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now


class PrepushCapTests(unittest.TestCase):
    """The cap holds, and every test it stops or skips is named."""

    def test_the_cap_stops_and_names_what_it_did_not_run(self) -> None:
        clock = _FakeClock()

        def runner(item, repo, python, deadline, clk):
            # Each fake test takes 10 s; one the deadline interrupts reports None.
            if clk() + 10 > deadline:
                clock.now = deadline
                return {"name": item["name"], "returncode": None, "output": "", "seconds": 0}
            clock.now += 10
            return {"name": item["name"], "returncode": 0, "output": "", "seconds": 10.0}

        items = [entry(n, ["{repo}/x.py"]) for n in ("a", "b", "c")]
        finished, not_checked = prepush.run_budgeted(
            items, pathlib.Path("/"), budget=15, workers=1, clock=clock, runner=runner,
            stream=io.StringIO())
        self.assertEqual([e["name"] for e, _ in finished], ["a"])
        self.assertEqual([(e["name"], why) for e, why in not_checked],
                         [("b", "stopped by the cap"), ("c", "not started before the cap")])
        line = prepush.not_checked_line(not_checked, 15, pathlib.Path("/r"))
        self.assertIn("NOT CHECKED within the 15 s cap (2); CI runs them; to run them now: "
                      "b (stopped by the cap): python3 x.py; c (", line)
        # gates.sh skips these suites on a gate host, so it is not the remedy.
        self.assertNotIn("gates.sh", line)

    def test_a_test_measured_over_what_is_left_is_skipped_not_started(self) -> None:
        clock = _FakeClock()
        started = []

        def runner(item, repo, python, deadline, clk):
            started.append(item["name"])
            return {"name": item["name"], "returncode": 0, "output": "", "seconds": 1.0}

        items = [entry("slow", ["{repo}/x.py"], seconds=90.0), entry("quick", ["{repo}/y.py"])]
        _, not_checked = prepush.run_budgeted(
            items, pathlib.Path("/"), budget=60, workers=1, clock=clock, runner=runner,
            stream=io.StringIO())
        self.assertEqual(started, ["quick"])
        self.assertEqual([e["name"] for e, _ in not_checked], ["slow"])

    def test_a_real_overrunning_test_is_killed_at_the_cap(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "test_sleep.py").write_text("import time\ntime.sleep(30)\n", encoding="utf-8")
            start = time.monotonic()
            finished, not_checked = prepush.run_budgeted(
                [entry("sleep", ["{repo}/test_sleep.py"], cwd="{repo}")], root,
                budget=1.0, workers=1, stream=io.StringIO())
            elapsed = time.monotonic() - start
        self.assertEqual(finished, [])
        self.assertEqual([why for _, why in not_checked], ["stopped by the cap"])
        self.assertLess(elapsed, 10)

    def test_a_whole_machine_test_is_deferred_and_named(self) -> None:
        picked = [entry("own", ["{repo}/a.py"], seconds=40.0),
                  entry("locked", ["{repo}/d.py"], resource_lock=["x"])]
        runnable, deferred = prepush.plan(picked)
        self.assertEqual([e["name"] for e in runnable], ["own"])
        self.assertEqual([(e["name"], why) for e, why in deferred],
                         [("locked", "needs the machine to itself")])

    def test_a_test_whose_child_leaves_the_group_cannot_hold_the_cap(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            # The grandchild starts its own session (setsid), so the group kill
            # misses it, and it keeps the inherited output pipe open.
            (root / "test_escape.py").write_text(
                "import subprocess, sys, time\n"
                "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(25)'],"
                " start_new_session=True)\n"
                "time.sleep(25)\n", encoding="utf-8")
            start = time.monotonic()
            finished, not_checked = prepush.run_budgeted(
                [entry("escape", ["{repo}/test_escape.py"], cwd="{repo}")], root,
                budget=2.0, workers=1, stream=io.StringIO())
            elapsed = time.monotonic() - start
        self.assertEqual(finished, [])
        self.assertEqual([why for _, why in not_checked], ["stopped by the cap"])
        self.assertLess(elapsed, 2.0 + 2 * prepush.REAP_SECONDS + 1.0)

    def test_selection_that_overruns_the_cap_is_not_checked(self) -> None:
        def slow(*_args):
            time.sleep(5)
            return []

        start = time.monotonic()
        picked, error = prepush.select_within([], [], pathlib.Path("/"), pathlib.Path("/w"),
                                              0.2, selector=slow)
        self.assertEqual((picked, error), (None, None))
        self.assertLess(time.monotonic() - start, 2)
        picked, error = prepush.select_within([], [], pathlib.Path("/"), pathlib.Path("/w"),
                                              5, selector=lambda *a: ["x"])
        self.assertEqual((picked, error), (["x"], None))

    def test_the_whole_step_ends_inside_its_cap(self) -> None:
        # End to end: a selected test that would run 30 s, a 3 s cap.
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "tools" / "scripts").mkdir(parents=True)
            (root / "tools" / "scripts" / "test_sleepy.py").write_text(
                "import time\ntime.sleep(30)\n", encoding="utf-8")
            (root / ".github" / "workflows").mkdir(parents=True)
            (root / ".github" / "workflows" / "version-skill-check.yml").write_text(
                "jobs:\n  version-skill-check:\n    steps:\n      - name: Gate-script fixture tests\n"
                "        run: |\n          python3 tools/scripts/test_sleepy.py\n",
                encoding="utf-8")
            git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "base"], cwd=root, check=True)
            subprocess.run(["git", "add", "-A"], cwd=root, check=True)
            subprocess.run([*git, "commit", "-q", "-m", "head"], cwd=root, check=True)
            out = io.StringIO()
            start = time.monotonic()
            with contextlib.redirect_stdout(out):
                rc = prepush.main(["--repo", str(root), "--base", "HEAD~1", "--budget", "3",
                                   "--triggers", str(root / "none.json")])
            elapsed = time.monotonic() - start
        self.assertEqual(rc, prepush.EXIT_NOT_CHECKED)
        self.assertLess(elapsed, 3.0)
        self.assertIn("NOT CHECKED within the 3 s cap (1); CI runs them; to run them now: "
                      "tools/scripts/test_sleepy.py (", out.getvalue())

    def test_the_cap_is_never_raised_past_sixty_seconds(self) -> None:
        with mock.patch.dict(os.environ, {"PULP_PREPUSH_FIXTURE_BUDGET": "600"}):
            self.assertEqual(prepush.cap_seconds(None), 60.0)
            self.assertEqual(prepush.cap_seconds(900), 60.0)
        with mock.patch.dict(os.environ, {"PULP_PREPUSH_FIXTURE_BUDGET": "20"}):
            self.assertEqual(prepush.cap_seconds(None), 20.0)


class PrepushFailureLineTests(unittest.TestCase):
    """One line per failure: the check, its first failing item, the repro."""

    UNITTEST_OUT = (
        "test_ok (test_mod.C.test_ok) ... ok\n"
        "test_bad (test_mod.C.test_bad) ... FAIL\n\n"
        "======================================================================\n"
        "FAIL: test_bad (test_mod.C.test_bad)\n"
        "----------------------------------------------------------------------\n"
        "AssertionError: 1 != 2\n\nFAILED (failures=1)\n")

    def test_the_line_names_check_item_and_repro(self) -> None:
        item = {"name": "tools/scripts/test_mod.py (in test_gates.py)",
                "argv": ["-m", "unittest", "test_mod.C"], "cwd": "{repo}/tools/scripts"}
        line = prepush.failure_line(item, {"returncode": 1, "output": self.UNITTEST_OUT},
                                    pathlib.Path("/r"))
        self.assertEqual(line, (
            "✗ fixture test tools/scripts/test_mod.py (in test_gates.py): "
            "FAIL: test_bad (test_mod.C.test_bad) | repro: "
            "(cd tools/scripts && python3 -m unittest test_mod.C)"))
        self.assertNotIn("\n", line)

    def test_a_script_check_names_its_marked_line(self) -> None:
        item = {"name": "tools/scripts/win32_include_lint.py",
                "argv": ["{repo}/tools/scripts/win32_include_lint.py"], "cwd": "{repo}"}
        out = "scanning\n✗ core/x/include/a.hpp:3 includes <windows.h>\n1 violation\n"
        self.assertEqual(
            prepush.failure_line(item, {"returncode": 1, "output": out}, pathlib.Path("/r")),
            "✗ fixture test tools/scripts/win32_include_lint.py: "
            "✗ core/x/include/a.hpp:3 includes <windows.h> | repro: "
            "python3 tools/scripts/win32_include_lint.py")

    def test_a_traceback_reports_its_exception_not_the_source_line(self) -> None:
        out = ("Traceback (most recent call last):\n  File \"t.py\", line 9, in <module>\n"
               "    raise AssertionError(message)\n"
               "AssertionError: core/x.hpp is installed but not documented\n")
        self.assertEqual(prepush.first_failure(out, 1),
                         "AssertionError: core/x.hpp is installed but not documented")

    def test_a_real_failing_suite_reports_its_first_failure(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "test_real.py").write_text(
                "import unittest\nclass K(unittest.TestCase):\n"
                "    def test_one(self):\n        self.assertEqual(1, 2)\n"
                "unittest.main()\n", encoding="utf-8")
            item = entry("test_real.py", ["{repo}/test_real.py"], cwd="{repo}")
            finished, _ = prepush.run_budgeted([item], root, budget=30, workers=1,
                                               stream=io.StringIO())
        (_, result), = finished
        self.assertEqual(result["returncode"], 1)
        self.assertEqual(prepush.first_failure(result["output"], 1),
                         "FAIL: test_one (__main__.K.test_one)")



def _fixture_repo(root: pathlib.Path, base_test: str, head_test: str) -> None:
    """A two-commit repo whose CI fixture step runs tools/scripts/test_t.py."""
    (root / "tools" / "scripts").mkdir(parents=True)
    (root / ".github" / "workflows").mkdir(parents=True)
    (root / ".github" / "workflows" / "version-skill-check.yml").write_text(
        "jobs:\n  version-skill-check:\n    steps:\n      - name: Gate-script fixture tests\n"
        "        run: |\n          python3 tools/scripts/test_t.py\n", encoding="utf-8")
    git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    test = root / "tools" / "scripts" / "test_t.py"
    test.write_text(base_test, encoding="utf-8")
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)
    subprocess.run([*git, "commit", "-q", "-m", "base"], cwd=root, check=True)
    test.write_text(head_test, encoding="utf-8")
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)
    subprocess.run([*git, "commit", "-q", "-m", "head"], cwd=root, check=True)


FAILING = ("import unittest\nclass T(unittest.TestCase):\n"
           "    def test_red(self):\n        self.assertEqual(1, 2)\nunittest.main()\n")
PASSING = "import unittest\nclass T(unittest.TestCase):\n    def test_ok(self): pass\nunittest.main()\n"


class PrepushOutcomeTests(unittest.TestCase):
    """Exit codes and lines the hook reads: pass, NOT CHECKED, failure, base-red."""

    def _main(self, base_test: str, head_test: str, *extra: str) -> tuple[int, str]:
        with tempfile.TemporaryDirectory() as tmp:
            parent = pathlib.Path(tmp).resolve()
            root = parent / "repo"
            root.mkdir()
            _fixture_repo(root, base_test, head_test)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = prepush.main(["--repo", str(root), "--base", "HEAD~1",
                                   "--triggers", str(root / "none.json"), *extra])
            # The base checkout is removed in the background after the step.
            for _ in range(50):
                if not any(parent.glob(".prepush-fixtures-base-*")):
                    break
                time.sleep(0.1)
            subprocess.run(["git", "worktree", "prune"], cwd=root, check=False)
        return rc, out.getvalue()

    def test_a_clean_run_exits_zero_and_prints_no_not_checked(self) -> None:
        rc, out = self._main(PASSING, PASSING + "# edit\n")
        self.assertEqual(rc, 0)
        self.assertNotIn("NOT CHECKED", out)

    def test_a_new_failure_blocks_with_the_base_verdict(self) -> None:
        rc, out = self._main(PASSING, FAILING)
        self.assertEqual(rc, 1)
        self.assertIn("✗ fixture test tools/scripts/test_t.py: FAIL: test_red", out)
        self.assertIn("(base: passes on the base)", out)

    def test_a_failure_red_on_the_base_too_does_not_block(self) -> None:
        rc, out = self._main(FAILING, FAILING + "# unrelated edit\n")
        self.assertEqual(rc, 0)
        self.assertIn("PRE-EXISTING ON BASE, not blocking: tools/scripts/test_t.py", out)
        self.assertNotIn("✗ fixture test", out)


class PrepushBaseCleanupTests(unittest.TestCase):
    """A base checkout the cap interrupted (left locked) is still removed."""

    def test_an_interrupted_checkout_leaves_no_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            parent = pathlib.Path(tmp).resolve()
            root = parent / "repo"
            root.mkdir()
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            holder = parent / ".prepush-fixtures-base-z"
            checkout = holder / "base"
            checkout.mkdir(parents=True)
            # A slow fake checkout: it and a child in its group keep writing
            # files until killed, as git's checkout does after the add starts.
            loop = ("import os, sys, time\n"
                    "for i in range(10**6):\n"
                    "    try:\n"
                    "        os.makedirs(sys.argv[1], exist_ok=True)\n"
                    "        open(os.path.join(sys.argv[1], sys.argv[2] + str(i)), 'w').close()\n"
                    "    except OSError:\n"
                    "        pass\n"
                    "    time.sleep(0.005)\n")
            writer = ("import subprocess, sys\n"
                      f"loop = {loop!r}\n"
                      "subprocess.Popen([sys.executable, '-c', loop, sys.argv[1], 'c'])\n"
                      "exec(compile(loop, 'w', 'exec'), {'__name__': 'w'})\n")
            with self.assertRaises(prepush.BaseCheckoutInterrupted):
                prepush.add_base_checkout(root, checkout, "HEAD", 0.5,
                                          command=[sys.executable, "-c", writer, str(checkout), "p"])
            self.assertTrue(prepush.remove_base_now(root, holder, checkout))
            time.sleep(0.5)  # nothing still running may recreate it
            self.assertFalse(holder.exists())

    def test_cleanup_removes_a_locked_base_worktree(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            parent = pathlib.Path(tmp).resolve()
            root = parent / "repo"
            root.mkdir()
            _fixture_repo(root, PASSING, PASSING + "# edit\n")
            holder = parent / ".prepush-fixtures-base-x"
            holder.mkdir()
            checkout = holder / "base"
            subprocess.run(["git", "worktree", "add", "-q", "--detach", "--lock",
                            str(checkout), "HEAD~1"], cwd=root, check=True)
            subprocess.run(["sh", "-c", prepush.BASE_CLEANUP, "_", str(checkout), str(holder)],
                           cwd=root, check=False)
            listed = subprocess.run(["git", "worktree", "list"], cwd=root,
                                    capture_output=True, text=True, encoding="utf-8",
                                    check=True).stdout
            self.assertFalse(holder.exists())
            self.assertNotIn(str(checkout), listed)

    def test_cleanup_removes_a_locked_base_the_add_never_finished(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            parent = pathlib.Path(tmp).resolve()
            root = parent / "repo"
            root.mkdir()
            _fixture_repo(root, PASSING, PASSING + "# edit\n")
            holder = parent / ".prepush-fixtures-base-y"
            holder.mkdir()
            checkout = holder / "base"
            subprocess.run(["git", "worktree", "add", "-q", "--detach", "--lock",
                            str(checkout), "HEAD~1"], cwd=root, check=True)
            (checkout / ".git").unlink()  # as when the cap stops the add early
            subprocess.run(["sh", "-c", prepush.BASE_CLEANUP, "_", str(checkout), str(holder)],
                           cwd=root, check=False)
            listed = subprocess.run(["git", "worktree", "list"], cwd=root,
                                    capture_output=True, text=True, encoding="utf-8",
                                    check=True).stdout
            self.assertFalse(holder.exists())
            self.assertNotIn(str(checkout), listed)


class PrepushDeadlineTests(unittest.TestCase):
    """One deadline covers setup, selection, the base checkout and its cleanup."""

    SLACK = 1.5

    def _slow_main(self, patched: str, delay: float, budget: str = "1") -> tuple[int, str, float]:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve() / "repo"
            root.mkdir()
            _fixture_repo(root, PASSING, PASSING + "# edit\n")
            real = getattr(prepush, patched)

            def slow(*args, **kwargs):
                time.sleep(delay)
                return real(*args, **kwargs)

            out = io.StringIO()
            began = time.monotonic()
            with mock.patch.object(prepush, patched, slow), contextlib.redirect_stdout(out):
                rc = prepush.main(["--repo", str(root), "--base", "HEAD~1",
                                   "--triggers", str(root / "none.json"), "--budget", budget])
            return rc, out.getvalue(), time.monotonic() - began

    def test_slow_diff_discovery_is_not_checked_within_the_cap(self) -> None:
        rc, out, elapsed = self._slow_main("changed_in_range", 6.0)
        self.assertEqual(rc, prepush.EXIT_NOT_CHECKED)
        self.assertIn("NOT CHECKED", out)
        self.assertLess(elapsed, 1.0 + self.SLACK)

    def test_slow_candidate_construction_is_not_checked_within_the_cap(self) -> None:
        rc, out, elapsed = self._slow_main("candidates", 6.0)
        self.assertEqual(rc, prepush.EXIT_NOT_CHECKED)
        self.assertLess(elapsed, 1.0 + self.SLACK)

    def test_slow_revision_resolution_is_not_checked_within_the_cap(self) -> None:
        rc, out, elapsed = self._slow_main("_rev", 6.0)
        self.assertEqual(rc, prepush.EXIT_NOT_CHECKED)
        self.assertLess(elapsed, 1.0 + self.SLACK)

    def test_slow_git_in_cleanup_stops_at_the_deadline(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            holder = pathlib.Path(tmp).resolve() / "holder"
            (holder / "base").mkdir(parents=True)
            seen: list[float] = []

            def slow_git(command, **kwargs):
                seen.append(kwargs.get("timeout"))
                time.sleep(min(kwargs.get("timeout") or 6.0, 6.0))
                raise subprocess.TimeoutExpired(command, kwargs.get("timeout") or 6.0)

            began = time.monotonic()
            with mock.patch.object(prepush.subprocess, "run", slow_git):
                gone = prepush.remove_base_now(pathlib.Path(tmp), holder, holder / "base",
                                               deadline=time.monotonic() + 0.5)
            self.assertLess(time.monotonic() - began, 0.5 + self.SLACK)
            self.assertFalse(gone)
            self.assertTrue(all(t is not None and t <= 0.5 for t in seen))

    def test_slow_tree_removal_stops_at_the_deadline(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            parent = pathlib.Path(tmp).resolve()
            root = parent / "repo"
            root.mkdir()
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            holder = parent / "holder"
            (holder / "base").mkdir(parents=True)

            def slow_rmtree(*args, **kwargs):
                time.sleep(6.0)

            began = time.monotonic()
            with mock.patch.object(prepush.shutil, "rmtree", slow_rmtree):
                gone = prepush.remove_base_now(root, holder, holder / "base",
                                               deadline=time.monotonic() + 1.0)
            self.assertLess(time.monotonic() - began, 1.0 + self.SLACK)
            self.assertFalse(gone)

    def test_an_interrupted_base_checkout_does_not_hold_the_hook_past_the_cap(self) -> None:
        def interrupted(repo, checkout, commit, seconds, command=None):
            raise prepush.BaseCheckoutInterrupted()

        def slow_remove(repo, holder, checkout, *args, **kwargs):
            time.sleep(0.3)
            return False

        detached: list[pathlib.Path] = []
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve() / "repo"
            root.mkdir()
            _fixture_repo(root, PASSING, FAILING)
            entry = {"name": "t", "argv": ["x"]}
            began = time.monotonic()
            with mock.patch.object(prepush, "add_base_checkout", interrupted), \
                    mock.patch.object(prepush, "remove_base_now", slow_remove), \
                    mock.patch.object(prepush, "_detach_cleanup",
                                      lambda repo, checkout, holder: detached.append(holder)):
                verdicts = prepush.base_verdicts([(entry, {})], "HEAD~1", root,
                                                 time.monotonic() + 2.0, time.monotonic)
            self.assertLess(time.monotonic() - began, 2.0 + prepush.CAP_RESERVE + self.SLACK)
            self.assertFalse(verdicts["t"][0])
            self.assertEqual(len(detached), 1)  # leftovers go to a detached cleanup


class PrepushNameMatchTests(unittest.TestCase):
    """Only own-script, import and declared-read matches run before a push."""

    def test_a_test_that_only_names_the_changed_file_is_not_selected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "tools").mkdir()
            (root / "tools" / "test_names.py").write_text(
                'NOTE = "see .githooks/pre-push"\n', encoding="utf-8")
            (root / "tools" / "test_declares.py").write_text("x = 1\n", encoding="utf-8")
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            items = [entry("names", ["{repo}/tools/test_names.py"]),
                     entry("declares", ["{repo}/tools/test_declares.py"],
                           reads=[".githooks/**"])]
            # The shared selector still reaches both; the pre-push step keeps one.
            self.assertEqual(len(lane.select_for_changes(items, [".githooks/pre-push"], root)), 2)
            kept = prepush.select(items, [".githooks/pre-push"], root, root / "wf.yml")
        self.assertEqual([e["name"] for e in kept], ["declares"])

    def test_a_lane_change_runs_everything_with_direct_matches_first(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp).resolve()
            (root / "tools").mkdir()
            for name in ("test_cheap.py", "test_declares.py"):
                (root / "tools" / name).write_text("x = 1\n", encoding="utf-8")
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            items = [entry("cheap", ["{repo}/tools/test_cheap.py"], seconds=0.1),
                     entry("declares", ["{repo}/tools/test_declares.py"], seconds=30.0,
                           reads=[".shipyard/**"])]
            kept = prepush.select(items, ["tools/ci/source_selftests.py", ".shipyard/x.toml"],
                                  root, root / "wf.yml")
        self.assertEqual([e["name"] for e in kept], ["declares", "cheap"])


class PrepushHookWiringTests(unittest.TestCase):
    """The hook records NOT CHECKED as such and repeats it in its verdict."""

    HOOK = lane.REPO_ROOT / ".githooks" / "pre-push"

    def test_exit_three_is_noted_and_named_in_the_verdict(self) -> None:
        text = self.HOOK.read_text(encoding="utf-8")
        block = text[text.index('PREPUSH_FIXTURES="'):text.index("# Screenshot-sync.")]
        self.assertIn("prepush_receipt_note skipped fixture-tests", block)
        self.assertRegex(block, r"\n\s+3\)\n")
        self.assertIn('"$_prepush_source_update_mode" = "no-source"', block)
        verdict = text[text.index("_prepush_final_verdict_line() {"):]
        verdict = verdict[:verdict.index("\n}\n")]
        self.assertIn('fixture tests: $_prepush_fixtures_not_checked NOT CHECKED', verdict)
        self.assertIn("gates passed except $skipped", verdict)
        # "gates clean" is only printed when nothing was skipped.
        self.assertEqual(verdict.count('gates clean.'), 1)
        self.assertIn('elif [ -n "$skipped" ]', verdict)


if __name__ == "__main__":
    unittest.main()
