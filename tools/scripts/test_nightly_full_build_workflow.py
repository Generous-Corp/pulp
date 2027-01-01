#!/usr/bin/env python3
"""Structure tests for the nightly full build and the stale-run reaper.

The nightly is the only run of the test labels the per-PR gate excludes. It
was cancelled in 20 of 30 runs because its serial ctest outgrew the reaper's
240-minute cutoff, and a single 3-core runner still could not finish it at
-j3. These tests hold the properties that keep that from recurring: the suite
is split into ctest shards on separate runners that together run every test,
each shard runs in parallel at the governed share with a per-test timeout and
a budget under the reaper's cutoff, one report job combines the shards, and
the freshness alarm exists and reads the nightly.
"""
from __future__ import annotations

import datetime
import json
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile
import unittest

import yaml

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"


def load(name: str) -> dict:
    return yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))


def steps(workflow: dict, job: str) -> dict:
    return {step.get("id") or step.get("name") or step.get("uses"): step for step in workflow["jobs"][job]["steps"]}


class NightlyBudgetTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["full-build"]
        self.steps = steps(self.nightly, "full-build")

    def test_a_branch_dispatch_checks_out_the_history_main_is_compared_with(self):
        checkout = self.steps["actions/checkout@v7.0.1"]
        self.assertEqual(checkout["with"]["fetch-depth"],
                         "${{ github.ref == 'refs/heads/main' && 1 || 0 }}")

    def test_files_written_while_ctest_runs_leave_the_checkout_clean(self) -> None:
        scripts = "\n".join(step.get("run", "") for step in self.steps.values())
        for name in ("build-nightly.log", "ctest-nightly.log", "ctest-index.txt", "ctest-inventory.json",
                     "ctest-junit-shard-1.xml"):
            self.assertIn(name.replace("shard-1", "shard-${CTEST_SHARD}"), scripts)
            ignored = subprocess.run(["git", "check-ignore", "--no-index", "-q", name], cwd=ROOT)
            self.assertEqual(ignored.returncode, 0, f"{name} is not ignored")

    def test_the_file_api_query_exists_before_the_first_configure(self) -> None:
        run = next(s["run"] for n, s in self.steps.items() if n.startswith("Configure"))
        self.assertLess(run.index(".cmake/api/v1/query/codemodel-v2"), run.index("cmake -S . -B"))

    def test_a_failed_gallery_comparison_keeps_its_renders(self) -> None:
        self.assertIn('PULP_GALLERY_RENDER_DIR="${RUNNER_TEMP}/gallery-renders"', self.steps["test"]["run"])
        upload = self.steps["Upload gallery renders"]
        self.assertEqual(upload["if"], "always()")
        self.assertEqual(upload["with"]["path"], "${{ runner.temp }}/gallery-renders/*.png")

    def test_picture_tests_get_their_python_packages_before_ctest(self) -> None:
        names = list(self.steps)
        step = self.steps["Install visual-analysis Python dependencies"]
        self.assertLess(names.index("Install visual-analysis Python dependencies"), names.index("test"))
        self.assertIn("tools/ci/install_visual_python_deps.sh", step["run"])
        # A pip outage must not cancel the night's test run.
        self.assertTrue(step["continue-on-error"])

    def test_cmake_picks_a_python_the_locked_packages_support(self) -> None:
        names = list(self.steps)
        select = self.steps["Select Python"]
        self.assertTrue(select["uses"].startswith("actions/setup-python@"))
        version = str(select["with"]["python-version"])
        self.assertIn(version, ("3.12", "3.13", "3.14"))
        configure = next(n for n in names if n.startswith("Configure"))
        self.assertLess(names.index("Select Python"), names.index(configure))

    def test_job_budget_is_below_the_reaper_cutoff(self):
        reaper = (WORKFLOWS / "stale-run-reaper.yml").read_text(encoding="utf-8")
        cutoff = int(re.search(r"github\.event\.inputs\.in_progress_max_minutes \|\| '(\d+)'", reaper).group(1))
        self.assertLess(self.job["timeout-minutes"], cutoff)
        # Setup (checkout, deps, configure) took about 7 minutes; allow 13.
        # Five more cover recording the result and uploading the diagnostics.
        limits = {name: step["timeout-minutes"] for name, step in self.steps.items() if "timeout-minutes" in step}
        self.assertLessEqual({"build", "test", "Install visual-analysis Python dependencies"}, set(limits))
        budget = sum(limits.values()) + 13 + 5
        self.assertLessEqual(budget, self.job["timeout-minutes"])
        # The reaper counts from the run's start, and the report job starts
        # after the slowest shard: a shard that runs out its budget must still
        # leave the report job, plus 10 minutes of queueing, under the cutoff,
        # or the run is reaped before the tracking issue is written.
        # Every job that can run after the shards counts, not just the report:
        # the tracker job runs after it, so the whole `needs` chain is summed.
        chain = self.longest_needs_chain()
        self.assertEqual(chain, ["full-build", "report", "tracker"])
        total = sum(self.nightly["jobs"][name]["timeout-minutes"] for name in chain)
        self.assertLessEqual(total + 10, cutoff, f"chain {chain} totals {total} min")
        # A calling tier budgets 229 minutes for the longest needs chain.
        self.assertLessEqual(total, 229, f"chain {chain} totals {total} min")

    def longest_needs_chain(self):
        jobs = self.nightly["jobs"]

        def need_list(name):
            needs = jobs[name].get("needs") or []
            return [needs] if isinstance(needs, str) else list(needs)

        def best(name):
            tails = [best(parent) for parent in need_list(name)]
            return max(tails, key=lambda chain: sum(jobs[j]["timeout-minutes"] for j in chain), default=[]) + [name]

        return max((best(name) for name in jobs),
                   key=lambda chain: sum(jobs[j]["timeout-minutes"] for j in chain))

    def test_each_shard_uploads_its_ctest_junit(self):
        run = self.steps["test"]["run"]
        self.assertIn('--output-junit "${GITHUB_WORKSPACE}/ctest-junit-shard-${CTEST_SHARD}.xml"', run)
        upload = self.steps["Upload ctest JUnit"]
        self.assertEqual(upload["if"], "always()")
        self.assertEqual(upload["with"]["name"], "nightly-ctest-junit-shard-${{ matrix.shard }}")
        self.assertEqual(upload["with"]["path"], "ctest-junit-shard-${{ matrix.shard }}.xml")

    def test_only_the_scheduled_run_on_main_leaves_a_compiler_cache(self):
        restore = self.steps["Restore the last night's compiler cache"]
        pack = self.steps["pack_ccache"]
        upload = self.steps["Upload the compiler cache"]
        direct = "format('{0}', inputs.report_issue) == ''"
        self.assertEqual(restore["if"], direct)
        self.assertEqual(pack["if"].split(" && "), [
            "always()", "matrix.shard == 1", "steps.build.outcome != 'skipped'",
            "github.event_name == 'schedule'", "github.ref == 'refs/heads/main'", direct])
        self.assertEqual(upload["if"], "always() && steps.pack_ccache.outcome == 'success'")
        self.assertEqual(self.job["permissions"], {"actions": "read", "contents": "read"})
        self.assertLessEqual(upload["with"]["retention-days"], 3)
        # The script looks for this name, and unpacks this file into the
        # directory the build uses.
        sys.path.insert(0, str(ROOT / "tools" / "ci"))
        import nightly_ccache
        self.assertEqual(upload["with"]["name"], nightly_ccache.ARTIFACT)
        self.assertEqual(self.steps["build"]["env"]["CCACHE_DIR"], "${{ runner.temp }}/nightly-ccache")
        self.assertIn('--dir "${RUNNER_TEMP}/nightly-ccache"', restore["run"])
        self.assertIn('--dir "${RUNNER_TEMP}/nightly-ccache" --output "${RUNNER_TEMP}/ccache.tar"', pack["run"])
        self.assertEqual(upload["with"]["path"], "${{ runner.temp }}/ccache.tar")
        names = [step.get("id") or step.get("name") for step in self.job["steps"]]
        order = [names.index(name) for name in ("Install ccache", restore["name"], "build", "test", "pack_ccache")]
        self.assertEqual(order, sorted(order))

    def test_the_timing_tests_are_packed_whole_and_run_from_the_archive(self):
        names = list(self.steps)
        step, upload = self.steps["Pack the timing tests"], self.steps["Upload the timing tests"]
        # After the suite, so that a renamed program cannot cost the night its test run.
        self.assertLess(names.index("Record shard result"), names.index("Pack the timing tests"))
        self.assertEqual(step["if"], upload["if"])
        self.assertIn("steps.build.outputs.status == 'pass'", step["if"])
        self.assertEqual(upload["with"]["path"], "${{ runner.temp }}/timing-tests.tar.gz")
        self.assertEqual(upload["with"]["if-no-files-found"], "error")
        targets = re.findall(r"\$\{BUILD_DIR\}/test/([a-z-]+)", step["run"])
        self.assertEqual(len(targets), 2)
        cmake = "\n".join(f.read_text(encoding="utf-8") for f in (ROOT / "test" / "cmake").glob("*.cmake"))
        with tempfile.TemporaryDirectory() as tmp:
            work, unpacked = pathlib.Path(tmp, "work"), pathlib.Path(tmp, "unpacked")
            (work / "b" / "test").mkdir(parents=True)
            unpacked.mkdir()
            (work / "tools").symlink_to(ROOT / "tools")
            for target in targets:
                self.assertRegex(cmake, rf"pulp_add_test_suite\({target}\s")
                program = work / "b" / "test" / target
                program.write_text("#!/bin/sh\n", encoding="utf-8")
                program.chmod(0o755)
                if sys.platform == "darwin":
                    subprocess.run(["xattr", "-w", "com.example.note", "x", program], check=True)
            env = {"PATH": "/usr/bin:/bin", "RUNNER_TEMP": tmp, "BUILD_DIR": "b", "GITHUB_SHA": "c" * 40}
            pack = lambda: subprocess.run(["/bin/bash", "-c", step["run"]], cwd=work, env=env, capture_output=True,
                                          text=True, encoding="utf-8")
            proc = pack()
            self.assertEqual(proc.returncode, 0, proc.stderr)
            subprocess.run(["tar", "-xzf", pathlib.Path(tmp, "timing-tests.tar.gz"), "-C", unpacked], check=True)
            pack_dir = unpacked / "timing-tests"
            # macOS tar writes a `._` file beside each file that has an extended attribute.
            with tarfile.open(pathlib.Path(tmp, "timing-tests.tar.gz")) as archive:
                self.assertEqual([n for n in archive.getnames() if "._" in n], [])
            self.assertEqual((pack_dir / "COMMIT").read_text(encoding="utf-8").strip(), "c" * 40)
            sums = subprocess.run(["shasum", "-a", "256", "-c", "SHA256SUMS"], cwd=pack_dir, capture_output=True,
                                  text=True, encoding="utf-8")
            self.assertEqual(sums.returncode, 0, sums.stdout + sums.stderr)
            files = {str(f.relative_to(pack_dir)) for f in pack_dir.rglob("*") if f.is_file()}
            self.assertEqual({line.split("./", 1)[1] for line in sums.stdout.replace(": OK", "").splitlines()},
                             files - {"SHA256SUMS"})
            for target in targets:
                subprocess.run([pack_dir / "bin" / target], check=True)
            # The paced test finds its modules inside the archive.
            paced = subprocess.run([sys.executable, "-I", "tools/test_graph_paced_timing_matrix.py", "--help"],
                                   cwd=pack_dir, capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(paced.returncode, 0, paced.stderr)
            # A program the build no longer makes stops the step.
            (work / "b" / "test" / targets[0]).unlink()
            self.assertNotEqual(pack().returncode, 0)

    def test_the_shard_summary_reports_skip_reasons_and_unlisted_failures(self):
        summary = self.steps["Record shard result"]["run"]
        self.assertIn('--junit "ctest-junit-shard-${CTEST_SHARD}.xml"', summary)
        self.assertIn("cat ctest-unlisted.txt", summary)

    def test_ctest_is_parallel_governed_and_bounded_per_test(self):
        run = self.steps["test"]["run"]
        self.assertRegex(run, r"ctest --test-dir[^\n]*-j\"?\$\{jobs\}\"?")
        self.assertIn("--timeout 120", run)
        self.assertIn("governed-build.sh --probe-jobs", run)
        # No whole-machine core count.
        self.assertNotRegex(run, r"hw\.ncpu|nproc|_NPROCESSORS_ONLN")
        # The one run of the excluded label groups: nothing is excluded.
        self.assertNotRegex(run, r"-LE|--label-exclude")

    def test_suite_is_split_into_shards_that_cover_every_test(self):
        shards = int(self.job["env"]["CTEST_SHARDS"])
        self.assertGreaterEqual(shards, 2)
        # A shard runs the tests whose names hash to it. Not `-I k,,N`: two
        # runners number the same tests differently.
        self.assertEqual(self.job["strategy"]["matrix"]["shard"], list(range(1, shards + 1)))
        self.assertEqual(self.job["env"]["CTEST_SHARD"], "${{ matrix.shard }}")
        self.assertIs(self.job["strategy"]["fail-fast"], False)
        run = self.steps["test"]["run"]
        self.assertIn('nightly_shard.py select', run)
        self.assertIn('--shard "${CTEST_SHARD}" --of "${CTEST_SHARDS}"', run)
        self.assertEqual(re.findall(r"-I (\S+)", run), ['"${GITHUB_WORKSPACE}/ctest-index.txt"'])
        self.assertIn('nightly_shard.py ran --inventory ctest-inventory.json --junit "${junit}"', run)
        self.assertIn("ctest-inventory.json", self.steps["Upload build + test logs"]["with"]["path"])
        report = steps(self.nightly, "report")["report"]["run"]
        self.assertRegex(report, r'nightly_shard\.py covered --of "\$\{CTEST_SHARDS\}"')
        self.assertIn("result=failure", report)
        self.assertLess(report.index("nightly_ctest_report.py decide"), report.index("nightly_shard.py covered"))
        self.assertEqual(int(self.nightly["jobs"]["report"]["env"]["CTEST_SHARDS"]), shards)

    def test_ctest_status_comes_from_the_results_not_the_exit_code_alone(self):
        run = self.steps["test"]["run"]
        self.assertIn('pipe_rc=("${PIPESTATUS[@]}")', run)
        self.assertIn("ctest_rc=${pipe_rc[0]}", run)
        # Both pipeline members are read: a failed tee means a log that may be cut short.
        self.assertIn("tee_rc=${pipe_rc[1]}", run)
        self.assertRegex(run, r'if \[ "\$\{tee_rc\}" -ne 0 \]; then[\s\S]*?ctest_status=incomplete')
        self.assertIn('nightly_ctest_report.py classify "${junit}" --exit-code "${ctest_rc}"', run)
        self.assertIn('echo "status=${ctest_status}"', run)
        self.assertNotRegex(run, r"if ctest ")

    def run_status_block(self, results, ctest_rc, tee_ok=True, listed="b", picked=("a", "b")):
        """Run the real status block of the test step with a stub ctest and tee."""
        import json, subprocess, sys, tempfile
        run = self.steps["test"]["run"]
        block = run[run.index("set +e"):run.index('echo "status=${ctest_status}"') + len('echo "status=${ctest_status}"')]
        # Keep only the ctest pipeline and the status logic: drop the long comment-only parts.
        with tempfile.TemporaryDirectory() as tmp:
            inventory = {"shard": 1, "tests": list(picked), "picked": {str(n): t for n, t in enumerate(picked, 1)}}
            (pathlib.Path(tmp) / "ctest-inventory.json").write_text(json.dumps(inventory), encoding="utf-8")
            out = pathlib.Path(tmp) / "out"  # GITHUB_OUTPUT target; the block's echo is read from stdout
            tee = "tee() { cat > /dev/null; return 3; }" if not tee_ok else 'tee() { command tee "$@"; }'
            known = pathlib.Path(tmp) / "known.json"
            # Dated by the clock the script under test reads: it runs as a child, which the future-clock
            # canary does not shift. Ending tomorrow keeps the entry live across UTC midnight.
            today, tomorrow = subprocess.run(
                [sys.executable, "-I", "-c", "import datetime as d; n = d.datetime.now(d.timezone.utc).date(); "
                 "print(n, n + d.timedelta(days=1))"],
                capture_output=True, text=True, encoding="utf-8", check=True).stdout.split()
            known.write_text(json.dumps({"entries": [{
                "test": listed, "added": today, "until": tomorrow,
                "issue": "https://github.com/Generous-Corp/pulp/issues/1"}]}), encoding="utf-8")
            block = block.replace("--list tools/ci/nightly_known_failures.json", f"--list {known}")
            script = "\n".join([
                "set -eo pipefail", f"ln -s {ROOT}/tools tools",
                # Like ctest, the stub writes the file named after --output-junit.
                "ctest() { while [ $# -gt 0 ]; do [ \"$1\" = --output-junit ] && printf '%s' \"$FAKE_JUNIT\" > \"$2\";"
                " shift; done; return \"$FAKE_RC\"; }", tee,
                f'GITHUB_OUTPUT="{out}"', f'GITHUB_WORKSPACE="{tmp}"',
                "CTEST_SHARD=1 CTEST_SHARDS=2 BUILD_DIR=b", "jobs=2", block])
            env = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin", "ROOT": str(ROOT), "FAKE_JUNIT": self.junit(results) if results is not None else "",
                   "FAKE_RC": str(ctest_rc), "HOME": tmp}
            proc = subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True, encoding="utf-8", cwd=tmp)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return proc.stdout.strip().splitlines()[-1]

    GOOD = (("a", "run", ""), ("b", "fail", '<failure message="Failed"/>'))

    @staticmethod
    def junit(results):
        if results is None:
            return ""
        body = "".join(f'<testcase name="{n}" status="{s}">{child}</testcase>' for n, s, child in results)
        return f'<testsuite tests="{len(results)}">{body}</testsuite>'

    def test_status_block_reports_a_complete_failing_run_as_fail(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8), "status=fail")

    def test_status_block_reports_unrun_when_a_picked_test_has_no_result(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8, picked=("a", "b", "c")), "status=unrun")

    def test_the_shard_summary_names_a_picked_test_that_is_not_in_the_results(self):
        import subprocess, tempfile
        with tempfile.TemporaryDirectory() as tmp:
            (pathlib.Path(tmp) / "tools").symlink_to(ROOT / "tools")
            (pathlib.Path(tmp) / "ctest-ran.txt").write_text("1 picked test(s) have no result: gamma\n",
                                                             encoding="utf-8")
            env = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin", "HOME": tmp, "BUILD_STATUS": "pass",
                   "TEST_STATUS": "unrun", "RELOAD_OUTCOME": "success", "CTEST_SHARD": "1", "CTEST_SHARDS": "2", "GITHUB_WORKSPACE": tmp,
                   "GITHUB_STEP_SUMMARY": str(pathlib.Path(tmp) / "summary")}
            subprocess.run(["bash", "-e", "-o", "pipefail", "-c", self.steps["Record shard result"]["run"]],
                           env=env, cwd=tmp, check=True, capture_output=True)
            summary = (pathlib.Path(tmp) / "ctest-summary.md").read_text(encoding="utf-8")
            self.assertIn("have no result: gamma", summary)

    def test_status_block_reports_unrun_when_a_test_was_not_run(self):
        missing = (("a", "run", ""), ("b", "notrun", '<skipped message="Build Dependencies Missing"/>'))
        self.assertEqual(self.run_status_block(missing, 8), "status=unrun")

    def test_status_block_reports_incomplete_when_ctest_wrote_no_results(self):
        self.assertEqual(self.run_status_block(None, 8), "status=incomplete")
    def test_status_block_reports_an_unlisted_failing_test(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8, listed="a"), "status=unlisted")


    def report_block(self, inventories, shard_status="build=pass\ntest=pass\nown_ui_reload=success\n"):
        """Run the real report step on two shards' records; return (outputs, summary)."""
        import json, subprocess, tempfile
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "tools").symlink_to(ROOT / "tools")
            for shard, inventory in inventories.items():
                folder = root / f"shards/nightly-full-build-logs-shard-{shard}"
                folder.mkdir(parents=True)
                (folder / "shard-status.txt").write_text(shard_status, encoding="utf-8")
                if inventory is not None:
                    (folder / "ctest-inventory.json").write_text(json.dumps(inventory), encoding="utf-8")
            env = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin", "HOME": tmp, "CTEST_SHARDS": "2",
                   "GITHUB_OUTPUT": str(root / "out"), "GITHUB_STEP_SUMMARY": str(root / "summary")}
            run = steps(self.nightly, "report")["report"]["run"]
            proc = subprocess.run(["bash", "-e", "-o", "pipefail", "-c", run], env=env, cwd=tmp,
                                  capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            # GitHub keeps the last value written for a name.
            outputs = dict(line.split("=", 1) for line in (root / "out").read_text(encoding="utf-8").splitlines())
            return outputs, (root / "summary").read_text(encoding="utf-8")

    @staticmethod
    def shard_list(shard, picked, tests=("a", "b", "c")):
        return {"shard": shard, "tests": list(tests), "picked": {str(n): t for n, t in enumerate(picked, 1)}}

    def test_report_passes_only_when_the_shards_cover_every_test_once(self):
        whole = {1: self.shard_list(1, ["a"]), 2: self.shard_list(2, ["b", "c"])}
        outputs, summary = self.report_block(whole)
        self.assertEqual(outputs["result"], "success")
        self.assertIn("cover all 3 test names once", summary)
        for name, second in {"gap": self.shard_list(2, ["b"]), "overlap": self.shard_list(2, ["a", "b", "c"]),
                             "a test only one build has": self.shard_list(2, ["b", "c"], ("a", "b", "c", "d")),
                             "no list": None}.items():
            with self.subTest(name):
                outputs, summary = self.report_block({1: whole[1], 2: second})
                self.assertEqual(outputs["result"], "failure")
                self.assertIn("ctest split: ", outputs["reason"])
                self.assertNotIn("cover all", summary)

    def test_report_fails_when_the_own_ui_reload_suites_did_not_pass(self):
        whole = {1: self.shard_list(1, ["a"]), 2: self.shard_list(2, ["b", "c"])}
        for line in ("own_ui_reload=failure\n", "own_ui_reload=\n", ""):
            with self.subTest(line):
                outputs, _ = self.report_block(whole, "build=pass\ntest=pass\n" + line)
                self.assertEqual(outputs["result"], "failure")
                self.assertIn("reload suites", outputs["reason"])

    def test_the_own_ui_reload_suites_run_once_before_the_long_test_step(self):
        step = self.steps["own_ui_reload"]
        names = list(self.steps)
        self.assertLess(names.index("build"), names.index("own_ui_reload"))
        self.assertLess(names.index("own_ui_reload"), names.index("test"))
        self.assertEqual(step["if"], "matrix.shard == 1")
        self.assertIn('own_ui_reload_suites.py "${BUILD_DIR}"', step["run"])
        # A failure is judged at the end; it must not cancel the night's tests.
        self.assertIs(step["continue-on-error"], True)
        for name in ("Record shard result", "Fail the shard on a broken build or an incomplete ctest"):
            self.assertEqual(self.steps[name]["env"]["RELOAD_OUTCOME"], "${{ steps.own_ui_reload.outcome }}")

    def test_the_shard_fails_with_its_reload_suites(self):
        import subprocess
        run = self.steps["Fail the shard on a broken build or an incomplete ctest"]["run"]
        for shard, outcome, code in (("1", "success", 0), ("1", "failure", 1), ("1", "", 1), ("2", "skipped", 0)):
            with self.subTest(shard=shard, outcome=outcome):
                env = {"PATH": "/usr/bin:/bin", "BUILD_STATUS": "pass", "TEST_STATUS": "pass",
                       "CTEST_SHARD": shard, "RELOAD_OUTCOME": outcome}
                done = subprocess.run(["bash", "-e", "-c", run], env=env, capture_output=True)
                self.assertEqual(done.returncode, code)

    def test_report_keeps_the_reason_of_a_broken_build(self):
        outputs, _ = self.report_block({1: None, 2: None}, "build=fail\ntest=\n")
        self.assertEqual(outputs["result"], "failure")
        self.assertIn("build fail", outputs["reason"])

    def test_status_block_reports_incomplete_when_tee_fails_even_with_whole_results(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8, tee_ok=False), "status=incomplete")

    def test_status_block_reports_incomplete_for_an_empty_selection_and_startup_error(self):
        self.assertEqual(self.run_status_block((), 0, picked=()), "status=incomplete")
        self.assertEqual(self.run_status_block(None, 8), "status=incomplete")

    def test_a_failed_build_or_incomplete_ctest_fails_the_shard_after_the_uploads(self):
        names = list(self.steps)
        final = self.steps["Fail the shard on a broken build or an incomplete ctest"]
        self.assertEqual(names[-1], "Fail the shard on a broken build or an incomplete ctest")
        self.assertLess(names.index("Upload ctest JUnit"), len(names) - 1)
        self.assertEqual(final["if"], "always()")
        run = final["run"]
        self.assertIn('"${BUILD_STATUS}" = "pass"', run)
        # Only listed failing tests leave a completed run passing.
        self.assertRegex(run, r"pass\|fail\) ;;")
        self.assertRegex(run, r'unrun\) echo "[^\n]*did not run[^\n]*exit 1')
        self.assertRegex(run, r"unlisted\) .*exit 1")
        self.assertIn("exit 1", run)

    def test_each_shard_records_its_statuses_for_the_report(self):
        record = self.steps["Record shard result"]
        self.assertEqual(record["if"], "always()")
        self.assertIn("steps.build.outputs.status", record["env"]["BUILD_STATUS"])
        self.assertIn("steps.test.outputs.status", record["env"]["TEST_STATUS"])
        self.assertIn("shard-status.txt", record["run"])
        upload = self.steps["Upload build + test logs"]
        self.assertEqual(upload["if"], "always()")
        self.assertIn("matrix.shard", upload["with"]["name"])
        self.assertIn("shard-status.txt", upload["with"]["path"])


class KnownFailureGateScopeTests(unittest.TestCase):
    def test_the_gate_cannot_run_on_a_pull_request(self):
        nightly = load("nightly-full-build.yml")
        triggers = nightly.get("on", nightly.get(True))
        self.assertEqual(set(triggers), {"schedule", "workflow_dispatch", "workflow_call"})

    def test_a_caller_that_is_not_the_nightly_keeps_its_verdict(self):
        step = load("nightly-full-build.yml")["jobs"]["full-build"]["steps"]
        test = next(s for s in step if s.get("id") == "test")
        self.assertIn("inputs.report_issue", test["env"]["KNOWN_GATE"])
        self.assertIn('[ "${KNOWN_GATE:-true}" != false ]', test["run"])


    def test_a_callers_schedule_does_not_advance_the_pass_streaks(self):
        steps = load("nightly-full-build.yml")["jobs"]["report"]["steps"]
        save = next(s for s in steps if s.get("name") == "Save the pass streaks")
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", save["if"])
        self.assertIn("github.event_name == 'schedule'", save["if"])


class NightlyCallableTests(unittest.TestCase):
    """Other CI tiers call the nightly as a reusable workflow."""

    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        # PyYAML reads the bare `on` key as True.
        self.on = self.nightly.get(True, self.nightly.get("on"))

    def test_workflow_is_callable_with_report_issue_defaulting_on(self):
        call = self.on["workflow_call"]
        report_issue = call["inputs"]["report_issue"]
        self.assertEqual(report_issue["type"], "boolean")
        self.assertIs(report_issue["default"], True)
        self.assertIn("schedule", self.on)
        self.assertIn("workflow_dispatch", self.on)

    def test_call_result_is_the_aggregate_verdict(self):
        # A called workflow whose jobs all skipped reports success, so the
        # caller reads the report job's computed result instead.
        self.assertEqual(self.on["workflow_call"]["outputs"]["result"]["value"], "${{ jobs.report.outputs.result }}")
        self.assertEqual(self.nightly["jobs"]["report"]["outputs"]["result"], "${{ steps.report.outputs.result }}")

    def test_tracking_issue_is_gated_on_report_issue(self):
        step = self.nightly["jobs"]["tracker"]
        # Schedule and dispatch runs have a null input. Actions expressions
        # coerce null and false both to 0, so `inputs.report_issue != false`
        # (or `== null`) is false there and would silence the nightly's own
        # tracker. Only a string comparison tells null from false.
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", " ".join(step["if"].split()))

    def test_concurrency_group_is_not_inherited_by_a_caller(self):
        group = self.nightly["concurrency"]["group"]
        self.assertIn("${{ github.workflow }}", group)
        self.assertIs(self.nightly["concurrency"]["cancel-in-progress"], False)


class NightlyTrackerTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["tracker"]

    def test_only_primary_main_runs_write_the_tracker_and_writes_are_serialized(self):
        condition = " ".join(self.job["if"].split())
        self.assertIn("github.ref == 'refs/heads/main'", condition)
        self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", condition)
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", condition)
        self.assertEqual(self.job["needs"], "report")
        self.assertIs(self.job["concurrency"]["cancel-in-progress"], False)
        self.assertIn("github.repository", self.job["concurrency"]["group"])

    def test_the_report_job_does_not_write_the_tracker(self):
        self.assertNotIn("Maintain tracking issue", steps(self.nightly, "report"))
        self.assertIn("Maintain tracking issue", steps(self.nightly, "tracker"))
        self.assertEqual(self.nightly["jobs"]["report"]["outputs"]["reason"], "${{ steps.report.outputs.reason }}")


class NightlyReportTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["report"]
        self.steps = steps(self.nightly, "report")

    def test_report_runs_after_every_shard_whatever_happened(self):
        self.assertEqual(self.job["needs"], "full-build")
        self.assertTrue(self.job["if"].startswith("always()"))
        for step in self.steps.values():
            if "uses" in step and step["uses"].startswith("actions/checkout"):
                continue
            self.assertTrue(step.get("if", "").startswith("always()"), step.get("name"))

    def test_unfinished_ctest_in_any_shard_is_reported_not_passed(self):
        compute = self.steps["report"]["run"]
        self.assertIn("nightly_ctest_report.py decide", compute)
        # Every shard is read, and a missing record still passes an empty status.
        self.assertIn('seq 1 "${CTEST_SHARDS}"', compute)
        self.assertIn('--build "${build}" --test "${test}"', compute)

    def test_only_the_report_job_owns_the_tracking_issue(self):
        tracker = steps(self.nightly, "tracker")["Maintain tracking issue"]
        self.assertIn("ctest-summary.md", tracker["run"])
        self.assertIn("needs.report.outputs.test", tracker["env"]["TEST_STATUS"])
        shard_steps = steps(self.nightly, "full-build")
        self.assertNotIn("Maintain tracking issue", shard_steps)
        self.assertNotIn("Fail the run on broken build or tests", shard_steps)


class FreshnessAlarmTests(unittest.TestCase):
    def test_alarm_reads_the_nightly_on_main_with_a_36_hour_default(self):
        alarm = load("nightly-freshness-check.yml")
        job = alarm["jobs"]["check"]
        scan = steps(alarm, "check")["scan"]["run"]
        self.assertIn("nightly-full-build.yml/runs?branch=main", scan)
        self.assertEqual(job["env"]["MAX_AGE_HOURS"], "${{ github.event.inputs.max_age_hours || '36' }}")
        self.assertIn("schedule", alarm.get(True, alarm.get("on", {})))


if __name__ == "__main__":
    unittest.main()
