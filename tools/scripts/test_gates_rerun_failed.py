#!/usr/bin/env python3
"""Tests for gates.sh timeout reruns and fail-closed summary validation."""
from __future__ import annotations
import json, os, shlex, shutil, subprocess, tempfile, unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / "tools/scripts/gates_rerun_failed.py"

class RerunTests(unittest.TestCase):
    def setUp(self):
        self.head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, encoding="utf-8").strip()
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name)
        self.build = self.path / "build"
        self.build.mkdir()
        self.summary = self.path / "summary.json"
        self.bin = self.path / "bin"
        self.bin.mkdir()
        (self.bin / "ctest").write_text("#!/bin/sh\nprintf '%s\\n' \"$*\" > \"$CTEST_ARGS\"\n", encoding="utf-8")
        (self.bin / "ctest").chmod(0o755)
        self.summary = self.path / "summary.json"
    def tearDown(self): self.tmp.cleanup()
    def execute(self, failures, head=None):
        failed_gates = sorted({failure.get("suite") for failure in failures if failure.get("suite")})
        self.summary.write_text(json.dumps({"base":"origin/main", "head":head or self.head,
            "suites":[{"name":gate,"type":"ctest","result":"failed"} for gate in failed_gates],
            "failed_gates":failed_gates, "ctest_failures":failures,
            "result":"failed"}), encoding="utf-8")
        return self.run_rerun()

    def run_rerun(self):
        env = {**os.environ, "PATH":f"{self.bin}:{os.environ['PATH']}", "CTEST_ARGS":str(self.path / "args"),
               "PULP_GATES_BUILD_DIR":str(self.build)}
        return subprocess.run(["/bin/bash", str(ROOT / "tools/scripts/gates.sh"), "--rerun-failed", str(self.summary)],
                              cwd=ROOT, env=env, capture_output=True, encoding="utf-8")

    def record_ctest_log(self, output, rc=1, source=None):
        log = self.path / "ctest.log"
        log.write_text(output, encoding="utf-8")
        source = source or (ROOT / "tools/scripts/gates.sh").read_text(encoding="utf-8")
        functions = []
        for name in ("record_ctest_failures", "write_gate_summary"):
            start = source.index(f"\n{name}() {{") + 1
            end = source.index("\n}\n", start) + len("\n}")
            functions.append(source[start:end])
        command = "\n".join([*functions, """
ROOT="$1"
BASE=origin/main
PYTHON=python3
ctest_failure_log="$ROOT/ctest-failures"
: >"$ctest_failure_log"
ctest_failure_recording_error_log="$ROOT/ctest-recording-errors"
: >"$ctest_failure_recording_error_log"
failed_gates=(source-selftests)
record_ctest_failures source-selftests "$2" "$3"
write_gate_summary failed
"""])
        subprocess.run(["/bin/bash", "-c", command, "gates", str(self.path), str(log), str(rc)],
                       cwd=ROOT, check=True, capture_output=True, encoding="utf-8")
        self.summary = self.build / "gates-last-run.json"
        return json.loads(self.summary.read_text(encoding="utf-8"))["ctest_failures"]

    def test_ctest_non_timeout_results_are_recorded(self):
        cases = {
            "GpuMultiConvolver status declares silence with no fallback":
                "    1/26183 Test  #9643: GpuMultiConvolver status declares silence with no fallback ......   ***Failed  0.01 sec",
            "abort": "3/5 Test #3: abort ............................Subprocess aborted***Exception:   0.00 sec",
            "missing": "4/5 Test #4: missing ..........................***Not Run   0.00 sec",
            "long-name": "5/5 Test #5: long-name***Not Run   0.00 sec",
            "b": "6/7 Test #6: b ................................***Exception: SegFault  0.00 sec",
        }
        for name, line in cases.items():
            with self.subTest(name=name):
                self.assertEqual(self.record_ctest_log(line + "\n50% tests passed, 1 tests failed out of 2\n"), [
                    {"suite": "source-selftests", "name": name, "status": "failed"},
                ])

    def test_padded_timeout_name_is_exact(self):
        self.assertEqual(self.record_ctest_log(
            "13/14 Test #13: foo-bar ..........   ***Timeout  30.0 sec\n"
            "93% tests passed, 1 tests failed out of 14\n"), [
                {"suite": "source-selftests", "name": "foo-bar", "status": "timeout"},
            ])

    def test_padded_number_negative_control_fails_without_spacing_fix(self):
        source = (ROOT / "tools/scripts/gates.sh").read_text(encoding="utf-8")
        weakened = source.replace("Test[[:space:]]+#", "Test #", 1)
        failures = self.record_ctest_log(
            "    1/26183 Test  #9643: GpuMultiConvolver status declares silence with no fallback ......   ***Failed  0.01 sec\n"
            "50% tests passed, 1 tests failed out of 2\n",
            source=weakened,
        )
        self.assertNotEqual(failures, [{
            "suite": "source-selftests",
            "name": "GpuMultiConvolver status declares silence with no fallback",
            "status": "failed",
        }])

    def test_timeout_and_segfault_in_same_suite_refuse_rerun(self):
        self.record_ctest_log(
            "1/3 Test #1: a ...***Timeout 60.0 sec\n"
            "2/3 Test #2: b ...***Exception: SegFault  0.1 sec\n"
            "33% tests passed, 2 tests failed out of 3\n"
        )
        result = self.run_rerun()
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("summary contains a non-timeout failure", result.stderr)
        self.assertFalse((self.path / "args").exists())

    def test_incomplete_ctest_log_refuses_rerun(self):
        for summary, diagnostic in (
            ("33% tests passed, 2 tests failed out of 3\n", "reported 2 failed tests but recorded 1"),
            ("", 'without an "N tests failed out of M" summary'),
        ):
            with self.subTest(summary=summary):
                self.record_ctest_log("1/3 Test #1: only-one ..........***Timeout  1.0 sec\n" + summary)
                result = self.run_rerun()
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(diagnostic, result.stderr)
                self.assertFalse((self.path / "args").exists())

    def test_timeout_entries_are_selected_exactly_and_anchored(self):
        self.record_ctest_log(
            "1/3 Test #1: combined-installer-selftest ..........***Timeout   0.10 sec\n"
            "2/3 Test #2: cxx-library-portability .............***Timeout   0.10 sec\n"
            "3/3 Test #3: pass .............................   Passed    0.00 sec\n"
            "\n33% tests passed, 2 tests failed out of 3\n"
        )
        result = self.run_rerun()
        self.assertEqual(result.returncode, 0, result.stderr)
        args = (self.path / "args").read_text(encoding="utf-8")
        self.assertIn("-R ^(combined\\-installer\\-selftest|cxx\\-library\\-portability)$", args)

    @unittest.skipUnless(shutil.which("ctest"), "CTest is unavailable")
    def test_real_ctest_selects_only_the_exact_test(self):
        (self.build / "CTestTestfile.cmake").write_text(
            'add_test("foo-bar" "python3" "-c" "pass")\n'
            'add_test("foo-bar-extra" "python3" "-c" "raise SystemExit(1)")\n',
            encoding="utf-8")
        ctest = shlex.quote(shutil.which("ctest"))
        (self.bin / "ctest").write_text(f'#!/bin/sh\nexec {ctest} -LE gui "$@"\n', encoding="utf-8")
        self.record_ctest_log(
            "13/14 Test #13: foo-bar ..........   ***Timeout  30.0 sec\n"
            "93% tests passed, 1 tests failed out of 14\n")
        result = self.run_rerun()
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn("1/1 Test #1: foo-bar ", result.stdout)

    def test_head_mismatch_refuses(self):
        result = self.execute([{"name":"x", "status":"timeout"}], head="0" * 40)
        self.assertEqual(result.returncode, 2)
    def test_real_failure_refuses(self):
        result = self.execute([{"name":"x", "status":"failed"}])
        self.assertEqual(result.returncode, 2)
    def test_non_ctest_gate_with_timeout_refuses(self):
        failure = {"suite":"source-selftests", "name":"x", "status":"timeout"}
        self.summary.write_text(json.dumps({"head": self.head,
            "failed_gates":["source-selftests", "lint"], "ctest_failures":[failure]}), encoding="utf-8")
        env = {**os.environ, "PATH":f"{self.bin}:{os.environ['PATH']}",
               "CTEST_ARGS":str(self.path / "args"), "PULP_GATES_BUILD_DIR":str(self.build)}
        result = subprocess.run(["/bin/bash", str(ROOT / "tools/scripts/gates.sh"),
                                 "--rerun-failed", str(self.summary)], cwd=ROOT,
                                env=env, capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 2)
        self.assertIn("every failed gate must be a CTest suite", result.stderr)
    def test_head_check_is_present_and_revert_control_is_explicit(self):
        source = HELPER.read_text(encoding="utf-8")
        self.assertIn('summary.get("head") != head', source)
        self.assertIn('return refuse(f"summary head', source)
        weakened = source.replace('if summary.get("head") != head:', 'if False:')
        candidate = self.path / "weakened.py"
        candidate.write_text(weakened, encoding="utf-8")
        self.summary.write_text(json.dumps({"head": "0" * 40, "failed_gates":["source-selftests"],
            "ctest_failures":[{"suite":"source-selftests", "name": "x", "status": "timeout"}]}), encoding="utf-8")
        env = {**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}",
               "CTEST_ARGS": str(self.path / "args"), "PULP_GATES_BUILD_DIR": str(self.build)}
        result = subprocess.run(["python3", str(candidate), str(self.summary), "--repo-root", str(ROOT)],
                                cwd=ROOT, env=env, capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0, "the negative control must demonstrate why the head check matters")

    def test_failed_gate_refusal_has_a_revert_check(self):
        source = HELPER.read_text(encoding="utf-8")
        self.assertIn("set(failures_by_suite) != set(failed_gates)", source)
        weakened = source.replace("if set(failures_by_suite) != set(failed_gates):", "if False:")
        candidate = self.path / "weakened-non-ctest.py"
        candidate.write_text(weakened, encoding="utf-8")
        failure = {"suite":"source-selftests", "name":"x", "status":"timeout"}
        self.summary.write_text(json.dumps({"head": self.head,
            "failed_gates":["source-selftests", "lint"], "ctest_failures":[failure]}), encoding="utf-8")
        env = {**os.environ, "PATH":f"{self.bin}:{os.environ['PATH']}",
               "CTEST_ARGS":str(self.path / "args"), "PULP_GATES_BUILD_DIR":str(self.build)}
        result = subprocess.run(["python3", str(candidate), str(self.summary),
                                 "--repo-root", str(ROOT)], cwd=ROOT, env=env,
                                capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0,
                         "the negative control must demonstrate why failed_gates validation matters")

if __name__ == "__main__": unittest.main()
