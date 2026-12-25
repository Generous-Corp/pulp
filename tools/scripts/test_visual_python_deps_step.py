#!/usr/bin/env python3
"""The visual-analysis install step resolves the interpreter CMake configured.

The step installs the hash-pinned resolution of
tools/motion/visual/requirements.txt (requirements.lock) into the interpreter
ctest will launch, so a wrong answer here is silent: the install lands in some
other interpreter, every visual test goes on skipping, and the step reports
success. That makes a structural assertion on the step's text worthless — it
would only restate the extraction it is meant to check. So these cases run the
step's real script out of build.yml against fixture CMake caches, with a stub
interpreter standing in for the resolved one.

The shapes that matter are the two a configure can actually produce:

  _Python3_EXECUTABLE:INTERNAL=...   find_package(Python3 COMPONENTS Interpreter)
                                     writes this and leaves the public name a
                                     normal variable. Every configure that does
                                     not pin an interpreter looks like this,
                                     which is every GitHub Actions leg here.
  Python3_EXECUTABLE:UNINITIALIZED=  a configure that passed
                                     -DPython3_EXECUTABLE, as the local
                                     Shipyard lane does.

Reading only the public name resolves the pinned shape and finds nothing in the
unpinned one, so the step passes local validation and fails every hosted leg.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import re
import textwrap
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "tools/ci/install_visual_python_deps.sh"
STEP_NAME = "Install visual-analysis Python dependencies"
# Every workflow that runs a broad ctest, and the build directory each such job
# tests: each must install the set into that tree's interpreter.
CTEST_JOBS = {
    ".github/workflows/build.yml": ["$PULP_BUILD_DIR"],
    ".github/workflows/nightly-full-build.yml": ["${BUILD_DIR}"],
    ".github/workflows/sanitizers.yml": ["build-asan", "build-tsan", "build-ubsan", "build-rtsan"],
    # The two Linux legs of the nightly; both name their tree in $PULP_BUILD_DIR.
    ".github/workflows/cross-platform-check.yml": ["$PULP_BUILD_DIR", "$PULP_BUILD_DIR"],
    ".github/workflows/nightly-full-build.yml": ["${BUILD_DIR}"],
}
REQUIREMENTS = REPO / "tools/motion/visual/requirements.txt"
LOCK = REPO / "tools/motion/visual/requirements.lock"

# Entries a real cache carries that share the prefix but are not the
# interpreter. A fixture that omitted them could not catch a loosened pattern.
DECOYS = "\n".join(
    (
        "_Python3_Compiler_REASON_FAILURE:INTERNAL=",
        "_Python3_Development_REASON_FAILURE:INTERNAL=",
        "_Python3_INTERPRETER_SIGNATURE:INTERNAL=91e9a1eb6550ec9c57aea51c53bd7c63",
        "Python3_NumPy_INCLUDE_DIR:PATH=Python3_NumPy_INCLUDE_DIR-NOTFOUND",
    )
)


def _canonical(name: str) -> str:
    return re.sub(r"[-_.]+", "-", name).lower()


def _version(text: str) -> tuple[int, ...]:
    return tuple(int(part) for part in re.findall(r"\d+", text)[:3])


def _step_script() -> str:
    """The install script every ctest-running job calls, run as those jobs run
    it: with the build directory in PULP_BUILD_DIR."""
    return SCRIPT.read_text(encoding="utf-8")


class EveryCtestJobInstallsTest(unittest.TestCase):
    """The sanitizer jobs ran ctest without the set, so visual-python-deps-present
    failed in every one of them; each job that runs ctest must call the script."""

    def test_each_ctest_job_installs_into_the_tree_it_tests(self) -> None:
        for workflow, build_dirs in CTEST_JOBS.items():
            text = (REPO / workflow).read_text(encoding="utf-8")
            calls = re.findall(
                r"(?m)^\s+run: bash tools/ci/install_visual_python_deps\.sh (\S+)\s*$", text)
            self.assertEqual(sorted(c.strip('"') for c in calls), sorted(build_dirs), workflow)
            for build_dir in build_dirs:
                if build_dir.startswith("$"):
                    continue
                self.assertIn(f"ctest --test-dir {build_dir}", text, workflow)
                install = text.index(f"install_visual_python_deps.sh {build_dir}")
                first_test = text.index(f"ctest --test-dir {build_dir}")
                self.assertLess(install, first_test, f"{workflow}: {build_dir} tests before installing")

    def test_the_local_mac_lane_installs_into_the_tree_it_tests(self) -> None:
        # The Shipyard `mac` lane runs ctest outside any workflow, so it must
        # call the script itself or visual-python-deps-present fails there.
        import tomllib
        config = tomllib.loads((REPO / ".shipyard/config.toml").read_text(encoding="utf-8"))
        configure = config["validation"]["default"]["overrides"]["macos"]["configure"]
        self.assertTrue(configure.endswith("&& bash tools/ci/install_visual_python_deps.sh build"),
                        configure)
        test = config["validation"]["default"]["test"]
        self.assertIn("ctest --test-dir build", test)

    def test_no_workflow_keeps_its_own_copy_of_the_install(self) -> None:
        for workflow in (REPO / ".github/workflows").glob("*.yml"):
            text = workflow.read_text(encoding="utf-8")
            self.assertNotIn("requirements.lock", text, f"{workflow.name} inlines the install")


class ShallowFetchOrderTest(unittest.TestCase):
    """A depth-1 fetch of origin/main after GPU provenance hydration writes a
    new shallow boundary at main's tip and cuts the history hydration
    reconnected, so the history-reading GPU selftests see one commit. Every
    job that does both must fetch the capability base first, as build.yml does."""

    def test_capability_base_fetch_precedes_hydration(self) -> None:
        for workflow in ("build.yml", "cross-platform-check.yml"):
            text = (REPO / ".github/workflows" / workflow).read_text(encoding="utf-8")
            for job in re.split(r"\n  (?=[a-z][a-z0-9_-]*:\n)", text):
                fetch = job.find("name: Fetch protected capability base")
                hydrate = job.find("name: Hydrate bounded GPU provenance commits")
                if fetch < 0 or hydrate < 0:
                    continue
                self.assertLess(fetch, hydrate, f"{workflow}: {job.split(':', 1)[0]}")

    def test_both_nightly_linux_jobs_are_checked(self) -> None:
        text = (REPO / ".github/workflows/cross-platform-check.yml").read_text(encoding="utf-8")
        jobs = [job for job in re.split(r"\n  (?=[a-z][a-z0-9_-]*:\n)", text)
                if "name: Fetch protected capability base" in job
                and "name: Hydrate bounded GPU provenance commits" in job]
        self.assertEqual(len(jobs), 2)


class VisualPythonDepsStepTest(unittest.TestCase):
    """Run the real step against each cache shape a configure can produce."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.script = _step_script()

    def _run(
        self,
        cache_body: str,
        *,
        pep668: bool = False,
        satisfied: bool = False,
        index_failures: int = 0,
        wheelhouse: str | None = None,
        wheelhouse_ok: bool = True,
    ):
        """Run the step with a fixture cache. Returns (proc, install_argv_lines).

        `cache_body` may contain {py}, replaced by the stub interpreter's path.
        The step first probes with `pip install --dry-run --no-index`; the stub
        answers that probe per `satisfied` (default: NOT satisfied, so the
        install paths stay exercised). Probes are excluded from the returned
        lines; every pip invocation, probes included and in order, is kept on
        `self.pip_calls`. The stub answers the step's PEP 668 probe per
        `pep668`, fails the first `index_failures` index installs, and fails a
        --no-index install unless `wheelhouse_ok`. `wheelhouse` is "present",
        "missing" or None (unset).
        """
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            build_dir = tmp_path / "build-fixture"
            build_dir.mkdir()
            argv_log = tmp_path / "argv.log"
            counter = tmp_path / "index-attempts"

            stub = tmp_path / "stub-python3"
            stub.write_text(
                textwrap.dedent(
                    f"""\
                    #!/bin/bash
                    if [ "$1" = "-c" ]; then exit {0 if pep668 else 1}; fi
                    printf '%s\\n' "$*" >> {argv_log}
                    case " $* " in
                      *" --dry-run "*) exit {0 if satisfied else 1} ;;
                      *" --no-index "*) exit {0 if wheelhouse_ok else 1} ;;
                    esac
                    n=$(( $(cat {counter} 2>/dev/null || echo 0) + 1 ))
                    echo "$n" > {counter}
                    [ "$n" -gt {index_failures} ]
                    """
                ),
                encoding="utf-8",
            )
            stub.chmod(0o755)

            (build_dir / "CMakeCache.txt").write_text(
                cache_body.format(py=stub) + "\n", encoding="utf-8"
            )

            env = {
                **os.environ,
                "PULP_BUILD_DIR": str(build_dir),
                "PULP_PIP_RETRY_DELAY_SECS": "0",
            }
            env.pop("TARTCI_PIP_WHEELHOUSE", None)
            if wheelhouse is not None:
                house = tmp_path / "wheelhouse"
                if wheelhouse == "present":
                    house.mkdir()
                env["TARTCI_PIP_WHEELHOUSE"] = str(house)

            proc = subprocess.run(
                ["bash", "-c", self.script],
                cwd=REPO,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.pip_calls = (
                argv_log.read_text(encoding="utf-8").splitlines()
                if argv_log.exists()
                else []
            )
            invocations = [c for c in self.pip_calls if "--dry-run" not in c]
            return proc, invocations

    def test_resolves_the_interpreter_find_package_recorded(self) -> None:
        """The unpinned shape every hosted leg produces. The regression case."""
        proc, invocations = self._run(f"{DECOYS}\n_Python3_EXECUTABLE:INTERNAL={{py}}")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue(invocations, "the resolved interpreter was never invoked")
        self.assertIn("-m pip install", invocations[0])
        self.assertIn("--require-hashes", invocations[0])
        self.assertIn("-r tools/motion/visual/requirements.lock", invocations[0])

    def test_resolves_an_explicitly_pinned_interpreter(self) -> None:
        """The shape a -DPython3_EXECUTABLE configure produces (Shipyard local)."""
        proc, invocations = self._run(
            f"{DECOYS}\nPython3_EXECUTABLE:UNINITIALIZED={{py}}"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue(invocations, "the resolved interpreter was never invoked")

    def test_prefers_the_interpreter_find_package_actually_resolved(self) -> None:
        """A pinned request is a request; the internal entry is the answer.

        find_package validates -DPython3_EXECUTABLE and records what it settled
        on, which is the value ${Python3_EXECUTABLE} carried when test/cmake
        registered these tests — so it is what ctest launches.
        """
        with tempfile.TemporaryDirectory() as tmp:
            stale = Path(tmp) / "interpreter-that-ctest-never-launches"
            stale.write_text("#!/bin/bash\nexit 1\n", encoding="utf-8")
            stale.chmod(0o755)
            proc, invocations = self._run(
                f"Python3_EXECUTABLE:UNINITIALIZED={stale}\n"
                "_Python3_EXECUTABLE:INTERNAL={py}"
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue(invocations, "the resolved interpreter was never invoked")

    def test_fails_closed_when_the_cache_records_no_interpreter(self) -> None:
        """Absent means absent: never fall through to the shell's python3."""
        proc, invocations = self._run(DECOYS)
        self.assertEqual(proc.returncode, 1)
        self.assertEqual(invocations, [])
        self.assertIn("_Python3_EXECUTABLE", proc.stderr)
        self.assertIn("Python3_EXECUTABLE", proc.stderr)

    def test_pep668_interpreter_gets_the_override_on_the_first_install(self) -> None:
        """Homebrew and Debian refuse a plain --user install.

        The step probes for EXTERNALLY-MANAGED once instead of retrying every
        install, so an index outage is not paid twice per attempt.
        """
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", pep668=True
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 1, invocations)
        self.assertIn("--break-system-packages", invocations[0])

    def test_unmanaged_interpreter_gets_no_override(self) -> None:
        proc, invocations = self._run("_Python3_EXECUTABLE:INTERNAL={py}")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 1, invocations)
        self.assertNotIn("--break-system-packages", invocations[0])

    def test_host_wheelhouse_installs_without_the_index(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", wheelhouse="present"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 1, invocations)
        self.assertIn("--no-index", invocations[0])
        self.assertIn("--find-links", invocations[0])
        self.assertIn("--require-hashes", invocations[0])

    def test_unusable_wheelhouse_falls_back_to_the_index(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}",
            wheelhouse="present",
            wheelhouse_ok=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 2, invocations)
        self.assertIn("--no-index", invocations[0])
        self.assertNotIn("--no-index", invocations[1])
        self.assertIn("--require-hashes", invocations[1])
        self.assertIn("falling back to the package index", proc.stdout)

    def test_declared_but_missing_wheelhouse_uses_the_index(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", wheelhouse="missing"
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 1, invocations)
        self.assertNotIn("--no-index", invocations[0])

    def test_transient_index_failures_are_retried(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", index_failures=2
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(invocations), 3, invocations)

    def test_a_persistent_index_failure_fails_the_step(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", index_failures=99
        )
        self.assertEqual(proc.returncode, 1)
        self.assertEqual(len(invocations), 3, invocations)
        self.assertIn("after 3 attempts", proc.stderr)

    def test_the_lock_pins_every_declared_requirement(self) -> None:
        """A requirement added to requirements.txt must be regenerated here.

        Otherwise CI would keep installing the old closure and the new
        dependency would be missing from exactly the lane meant to prove it.
        """
        pins: dict[str, str] = {}
        hashed: set[str] = set()
        current = None
        for raw in LOCK.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            match = re.match(r"^([A-Za-z0-9_.-]+)==([^\s\\]+)", line)
            if match:
                current = _canonical(match.group(1))
                pins[current] = match.group(2)
            elif line.startswith("--hash=sha256:") and current:
                hashed.add(current)
        self.assertTrue(pins, f"{LOCK} pins nothing")
        self.assertEqual(set(pins), hashed, "every pin must carry a sha256 hash")
        for raw in REQUIREMENTS.read_text(encoding="utf-8").splitlines():
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            match = re.match(r"^([A-Za-z0-9_.-]+)\s*>=\s*([0-9.]+)$", line)
            self.assertIsNotNone(match, f"unrecognised requirement {line!r}")
            name, floor = _canonical(match.group(1)), match.group(2)
            self.assertIn(name, pins, f"{name} is declared but not locked")
            self.assertGreaterEqual(
                _version(pins[name]), _version(floor),
                f"{name}=={pins[name]} does not satisfy >={floor}",
            )

    def test_an_already_satisfied_set_never_reaches_the_index(self) -> None:
        """The poka-yoke: a provisioned VM must not need PyPI to be reachable.

        A required gate that fetches from a third-party service fails whenever
        that service is unreachable from the runner, which on 2026-09-23 took
        out every merge_group batch landing on one host while the same batch
        passed on another.
        """
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}", satisfied=True
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        probes = [c for c in self.pip_calls if "--dry-run" in c]
        self.assertEqual(len(probes), 1, self.pip_calls)
        self.assertIn("--no-index", probes[0])
        self.assertIn("-r tools/motion/visual/requirements.txt", probes[0])
        self.assertEqual(invocations, [], "a satisfied set must install nothing")

    def test_a_satisfied_set_skips_even_a_declared_wheelhouse(self) -> None:
        proc, invocations = self._run(
            "_Python3_EXECUTABLE:INTERNAL={py}",
            satisfied=True,
            wheelhouse="present",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(invocations, [], self.pip_calls)

    def test_the_satisfied_probe_runs_before_any_install(self) -> None:
        """The no-network check must come first, or it protects nothing."""
        proc, invocations = self._run("_Python3_EXECUTABLE:INTERNAL={py}")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue(invocations, self.pip_calls)
        self.assertIn("--dry-run", self.pip_calls[0])
        self.assertTrue(
            all("--dry-run" not in c for c in self.pip_calls[1:]), self.pip_calls
        )

    def test_the_declared_requirements_file_exists(self) -> None:
        """The step installs by path; a rename must break here, not in CI."""
        self.assertTrue(REQUIREMENTS.is_file(), f"{REQUIREMENTS} is missing")
        self.assertTrue(REQUIREMENTS.read_text(encoding="utf-8").strip())


if __name__ == "__main__":
    if shutil.which("bash") is None:  # pragma: no cover - bash is a step requirement
        raise SystemExit("bash is required to run the step under test")
    unittest.main(verbosity=2)
