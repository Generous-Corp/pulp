#!/usr/bin/env python3
"""gates.sh configures a build to check test/ctest_script_inputs.json.

Each test builds a throwaway repository holding a copy of gates.sh, the
script-inputs lane and its two library modules, stubs for the gate scripts
gates.sh refuses to start without, and one script-driven test. `cmake` and
`ctest` are fakes on PATH: the fake cmake records its argv and writes the
files a configured Ninja build has; the fake ctest prints a json-v1 inventory.
PYTHON is a wrapper that runs the real interpreter for the lane under test and
exits 0 for every other gate, so the verdict read back is this lane's alone.

What must hold:
- a diff touching a declared input with no configured build configures
  build-gate (configure only) and runs the check;
- a diff touching no declared input does not configure;
- a current configured build is reused, not reconfigured;
- on a gate host (dedicated-builder, dev-overflow) the lane configures once,
  governed as a background one-core lease, into a temporary
  build-configure-only.* tree that is gone afterwards, and never compiles: a
  configure that leaves an object file is refused, and the heavy lanes stay
  refused;
- PULP_GATES_NO_CONFIGURE=1 does not configure and says NOT CHECKED loudly,
  except that a change to a surface the families check blocks FAILS: the
  build-free prediction runs first, and the required gate would check it;
- drift fails gates.sh and prints the exact `--write` command;
- a public header added, deleted or renamed under an include root owes the
  consumption census: the lane runs `consumption_census.py --check` on a
  configured build and prints the `--write` command on drift, while an edit to
  an existing header does not run it;
- the same lane checks tools/ci/source_selftests.json against the registrations
  and the changed-surface script families: a selftest added without
  regenerating the manifest fails with the `write` command, family drift fails
  with the `--write` command, and a build without a codemodel reply is
  reconfigured once (no compile) rather than skipped.

Run:
    python3 tools/scripts/test_gates_script_inputs.py
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
COPIED = [
    "tools/scripts/gates.sh",
    "tools/scripts/gates_script_inputs.py",
    "tools/scripts/configure_only.py",
    "tools/scripts/script_test_inputs.py",
    "tools/scripts/script_inputs_store.py",
    "tools/scripts/hotspot_edit_guard.py",
    "tools/scripts/hotspot_edit_guard.json",
    "tools/scripts/gate_common.py",
    "tools/ci/source_selftests.py",
    "tools/ci/ctest_gate_args.py",
    "tools/ui-build/lint/clean_output_lint.py",
    "tools/scripts/gate_host_policy.sh",
]

# Stands in for changed_surface_script_families.py: its own suite covers what it
# derives; here only the lane's handling of each exit code is under test.
FAKE_FAMILIES = """import os, sys
mode = "STATIC" if "--static" in sys.argv else "FAMILIES"
default = "changed-surface script families" + (" (static)" if mode == "STATIC" else "") + ": OK"
print(os.environ.get(f"FAKE_{mode}_SAYS", default))
sys.exit(int(os.environ.get(f"FAKE_{mode}_RC", "0")))
"""
# Stands in for consumption_census.py: its own suite covers the header listing;
# here only the lane's handling of each exit code is under test.
FAKE_CENSUS = """import os, sys
print(os.environ.get("FAKE_CENSUS_SAYS", "consumption_census_verified=true"))
sys.exit(int(os.environ.get("FAKE_CENSUS_RC", "0")))
"""
# Stands in for census_profiles.py: its own suite covers the sibling profiles. The
# gate imports its dependency_coverage, so the stub reports complete coverage (the
# narrow dispatch these cases assert) and runs as a current all-profile check.
FAKE_CENSUS_PROFILES = """import os, sys
def dependency_coverage(root):
    return set(), True
if __name__ == "__main__":
    print(os.environ.get("FAKE_PROFILES_SAYS", "census_profiles: 0 profile(s) current"))
    sys.exit(int(os.environ.get("FAKE_PROFILES_RC", "0")))
"""
STUBS = [
    "tools/scripts/version_bump_check.py",
    "tools/scripts/skill_sync_check.py",
    "tools/scripts/sdk_public_surface_check.py",
    # gates.sh now fails closed when this instrument is absent; keep the
    # synthetic repository's ordinary-path stub explicit.
    "tools/scripts/vellum_boundary_lint.py",
]

FAKE_CMAKE = r"""#!/bin/sh
echo "$*" >> "$FAKE_CMAKE_LOG"
dir=""
while [ $# -gt 0 ]; do
    [ "$1" = "-B" ] && { dir="$2"; shift; }
    shift
done
mkdir -p "$dir"
printf 'CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_BUILD_TYPE:STRING=Release\n' > "$dir/CMakeCache.txt"
echo "# fake" > "$dir/CTestTestfile.cmake"
# CMake's own configure-time probe objects are allowed; a target object is not.
mkdir -p "$dir/CMakeFiles/_CMakeLTOTest-CXX/bin/CMakeFiles/foo.dir"
: > "$dir/CMakeFiles/_CMakeLTOTest-CXX/bin/CMakeFiles/foo.dir/foo.cpp.o"
if [ -n "$FAKE_CMAKE_COMPILES" ]; then
    mkdir -p "$dir/core/CMakeFiles/pulp-core.dir"
    : > "$dir/core/CMakeFiles/pulp-core.dir/a.cpp.o"
fi
"""

# Stands in for tools/ci/governed-build.sh: records the share it was asked for.
FAKE_GOVERNOR = r"""#!/bin/sh
echo "class=$PULP_BUILD_CLASS jobs=$PULP_BUILD_JOBS" >> "$FAKE_GOVERNOR_LOG"
exec "$@"
"""

FAKE_CTEST = r"""#!/bin/sh
sed "s#@ROOT@#$FAKE_ROOT#g" "$FAKE_CTEST_INVENTORY"
"""

# Runs the real interpreter for the lane under test; every other gate passes.
FAKE_PYTHON = """#!/bin/sh
case "$1" in
    *gates_script_inputs.py|*script_test_inputs.py) exec "{real}" "$@" ;;
esac
exit 0
"""


def git(root: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)


# The whole-machine entries EXCLUSIVE_SHARD_PLAN places, as (name, shard, lock).
# `check` fails unless the manifest holds each one, so the fixture carries them.
EXCLUSIVE = [
    ("gpu-dpr-runner-selftest", 1, None),
    ("gpu-first-visible-external-adapter-selftest", 1, None),
    ("gpu-dpr-v2-evidence-selftest", 2, None),
    ("agent-capability-manifest-selftest", 2, "agent-capability-manifest-source"),
    ("agent-capability-rederive-selftest", 2, "agent-capability-manifest-source"),
]
# The three wiring lines `check` requires in the required lane's workflow.
LANE_WORKFLOW = (
    "jobs:\n  lane:\n    strategy:\n      matrix:\n        shard: [1, 2]\n    steps:\n"
    "      - run: python3 tools/ci/source_selftests.py run --min-count 130 --part shared\n"
    "      - run: python3 tools/ci/source_selftests.py run --min-count 130 --part exclusive "
    "--shard ${{ matrix.shard }}/2\n"
)


class GatesScriptInputsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="gates-script-inputs-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.root = self.tmp / "repo"
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        for rel in COPIED:
            dst = self.root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO / rel, dst)
        for rel in STUBS:
            (self.root / rel).write_text("import sys\nsys.exit(0)\n", encoding="utf-8")
        (self.root / "tools/scripts/versioning.json").write_text("{}\n", encoding="utf-8")
        self.write("tools/scripts/test_alpha.py", "print('alpha')\n")
        self.write("tools/scripts/alpha_lib.py", "X = 1\n")
        self.write("test/CMakeLists.txt", "# registrations\n")
        self.write("README.md", "readme\n")
        self.write("tools/scripts/consumption_census.py", FAKE_CENSUS)
        self.write("tools/scripts/census_profiles.py", FAKE_CENSUS_PROFILES)
        self.write("core/foo/include/pulp/foo/existing.hpp", "#pragma once\n")
        self.write("tools/scripts/changed_surface_script_families.py", FAKE_FAMILIES)
        self.write(".github/workflows/version-skill-check.yml", LANE_WORKFLOW)
        for name, _, _ in EXCLUSIVE:
            self.write(f"tools/ci/test_{name}.py", f"print('{name}')\n")
        self.write("tools/ci/test_beta.py", "print('beta')\n")
        self.write(
            "tools/ui-build/lint/fixtures/clean/FilterPanel.tsx",
            "export function FilterPanel({value}: {value: number}) {\n"
            "  return <button data-pulp-action=\"filter\" aria-label=\"Filter\" "
            "style={{color: tokens.text}}>{value}</button>;\n"
            "}\n",
        )
        self.write(
            "tools/ui-build/lint/fixtures/generated/CapturedFilterPanel.tsx",
            "export function CapturedFilterPanel({value, tokens}: "
            "{value: number; tokens: {text: string}}) {\n"
            "  return <button data-pulp-action=\"filter\" aria-label=\"Filter\" "
            "style={{color: tokens.text}}>{value}</button>;\n"
            "}\n",
        )
        exclusive_entries = [
            {"name": name, "argv": [f"{{repo}}/tools/ci/test_{name}.py"], "processors": 8,
             **({"resource_lock": [lock]} if lock else {})}
            for name, _, lock in EXCLUSIVE]
        self.write("tools/ci/source_selftests.json", json.dumps({"schema_version": 1, "tests": [
            {"name": "beta", "argv": ["{repo}/tools/ci/test_beta.py"], "timeout": 120.0},
            *exclusive_entries]}) + "\n")
        inventory = {"tests": [
            {"name": "alpha", "properties": [],
             "command": ["/usr/bin/python3", "@ROOT@/tools/scripts/test_alpha.py"]},
            {"name": "beta", "properties": [{"name": "LABELS", "value": ["source-selftest"]},
                                            {"name": "TIMEOUT", "value": 120.0}],
             "command": ["/usr/bin/python3", "@ROOT@/tools/ci/test_beta.py"]},
            *({"name": name,
               "properties": [{"name": "LABELS", "value": ["source-selftest"]},
                              {"name": "PROCESSORS", "value": 8},
                              *([{"name": "RESOURCE_LOCK", "value": [lock]}] if lock else [])],
               "command": ["/usr/bin/python3", f"@ROOT@/tools/ci/test_{name}.py"]}
              for name, _, lock in EXCLUSIVE)]}
        self.inventory = self.tmp / "inventory.json"
        self.inventory.write_text(json.dumps(inventory), encoding="utf-8")
        self.cmake_log = self.tmp / "cmake.log"
        for name, text in (("cmake", FAKE_CMAKE), ("ctest", FAKE_CTEST),
                           ("python", FAKE_PYTHON.format(real=sys.executable))):
            p = self.bin / name
            p.write_text(text, encoding="utf-8")
            p.chmod(0o755)
        tartci = self.bin / "tartci"
        tartci.write_text("#!/bin/sh\n"
                          "echo TARTCI_ROLE=${FAKE_TARTCI_ROLE:-light}\n"
                          "echo TARTCI_SERVES_GATE=${FAKE_SERVES_GATE:-0}\n",
                          encoding="utf-8")
        tartci.chmod(0o755)
        git(self.root, "init", "-q", "-b", "main")
        git(self.root, "config", "user.email", "t@example.com")
        git(self.root, "config", "user.name", "t")
        # The base carries a list regenerated the right way: from a configure.
        scratch = self.tmp / "scratch-build"
        scratch.mkdir()
        subprocess.run([sys.executable, str(self.root / "tools/scripts/script_test_inputs.py"),
                        "--repo-root", str(self.root), "--build-dir", str(scratch), "--write"],
                       check=True, capture_output=True, env=self.env())
        git(self.root, "add", ".")
        git(self.root, "commit", "-q", "-m", "base")
        git(self.root, "checkout", "-q", "-b", "topic")

    def write(self, rel: str, text: str) -> None:
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")

    def commit(self, msg: str = "change") -> None:
        git(self.root, "add", ".")
        git(self.root, "commit", "-q", "-m", msg)

    def env(self, **extra: str) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("PULP_GATE", "PULP_SCRIPT_INPUTS", "GITHUB_", "LEASED_BUILD_", "PULP_TARTCI_LEASE_"))}
        env.update(PATH=f"{self.bin}{os.pathsep}{env.get('PATH', '')}", FAKE_ROOT=str(self.root.resolve()),
                   FAKE_CTEST_INVENTORY=str(self.inventory), FAKE_CMAKE_LOG=str(self.cmake_log),
                   PYTHON=str(self.bin / "python"), PULP_GATES_SETUP="",
                   PULP_TARTCI_BIN=str(self.bin / "tartci"),
                   PULP_SKIP_SOURCE_SELFTESTS="1")
        env.update(extra)
        return env

    def gates(self, **extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(["bash", str(self.root / "tools/scripts/gates.sh"), "main"], cwd=self.root,
                              env=self.env(**extra), capture_output=True, text=True, encoding="utf-8",
                              timeout=300)

    def configures(self) -> list[str]:
        return self.cmake_log.read_text(encoding="utf-8").splitlines() if self.cmake_log.exists() else []

    def temp_trees(self) -> list[str]:
        return sorted(p.name for p in self.root.glob("build-configure-only.*"))

    def install_governor(self) -> Path:
        governor = self.root / "tools/ci/governed-build.sh"
        governor.parent.mkdir(parents=True, exist_ok=True)
        governor.write_text(FAKE_GOVERNOR, encoding="utf-8")
        governor.chmod(0o755)
        return self.tmp / "governor.log"

    def test_fixture_matches_the_shard_plan(self) -> None:
        sys.path.insert(0, str(REPO / "tools/ci"))
        import source_selftests  # noqa: PLC0415
        self.assertEqual(
            [sorted(names) for names in source_selftests.EXCLUSIVE_SHARD_PLAN],
            [sorted(n for n, shard, _ in EXCLUSIVE if shard == i)
             for i in range(1, source_selftests.EXCLUSIVE_SHARDS + 1)],
        )

    def test_touched_input_without_a_build_configures_build_gate_and_checks(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates()
        self.assertEqual(r.returncode, 0, r.stderr)
        calls = self.configures()
        self.assertEqual(len(calls), 1, r.stderr)
        self.assertIn(f"-B {self.root.resolve() / 'build-gate'}", calls[0])
        self.assertIn("-DPULP_BUILD_EXAMPLES=OFF", calls[0])
        self.assertNotIn("--build", calls[0])  # configure only, never a compile
        self.assertIn("script-test-inputs: OK", r.stderr)
        self.assertNotIn("[script-inputs] NOT CHECKED", r.stderr)

    def test_untouched_inputs_do_not_configure(self) -> None:
        self.write("README.md", "edited\n")
        self.commit()
        r = self.gates()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.configures(), [])
        self.assertIn("nothing to check", r.stderr)

    def test_gate_host_refuses_heavy_lanes_and_configures_only_a_temporary_tree(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        governor_log = self.install_governor()
        for role in ("dedicated-builder", "dev-overflow", "a-role-tartci-adds-later"):
            with self.subTest(role=role):
                self.cmake_log.write_text("", encoding="utf-8")
                governor_log.write_text("", encoding="utf-8")
                # Source selftests left enabled: the refusal, not the opt-out, must stop them.
                # The Python lanes a gate host now runs by default are covered by
                # test_gates_gate_host_python.py; this case pins the refusal path.
                r = self.gates(FAKE_SERVES_GATE="1", FAKE_TARTCI_ROLE=role,
                               PULP_SKIP_SOURCE_SELFTESTS="", PULP_GATES_GATE_HOST_PYTHON="0",
                               FAKE_GOVERNOR_LOG=str(governor_log))
                # The one allowance: a single configure, into a temporary tree
                # under the checkout, governed as one background core, never a build.
                calls = self.configures()
                self.assertEqual(len(calls), 1, r.stderr)
                self.assertIn(f"-B {self.root.resolve() / 'build-configure-only.'}", calls[0])
                self.assertIn("-DPULP_BUILD_EXAMPLES=OFF", calls[0])
                self.assertNotIn("--build", calls[0])
                self.assertEqual(governor_log.read_text(encoding="utf-8").split("\n")[0], "class=background jobs=1")
                self.assertEqual(self.temp_trees(), [], "the temporary tree must be removed")
                self.assertFalse((self.root / "build-gate").exists())
                self.assertIn("[gate-host] ALLOWED configure-only", r.stderr)
                self.assertIn("changed-surface script families (static): OK", r.stderr)
                self.assertIn("changed-surface script families: OK", r.stderr)
                self.assertIn("script-test-inputs: OK", r.stderr)
                # Every compiling or suite lane stays refused.
                self.assertNotIn("▸ source-only selftests", r.stderr)
                self.assertNotIn("▸ ctest pr-fast tier", r.stderr)
                self.assertIn("[gate-host] REFUSED", r.stderr)
                self.assertIn(f"TARTCI_ROLE={role}", r.stderr)
                self.assertIn("TARTCI_ROLE=light host (m1) or a disposable VM", r.stderr)
                self.assertIn("Run tools/scripts/gates.sh main from", r.stderr)
                # The cheap gates still run, and the verdict is not a full pass.
                self.assertIn("▸ skill-sync check", r.stderr)
                self.assertIn("▸ version-bump check", r.stderr)
                self.assertIn("[gate-host] NOT CHECKED", r.stderr)
                self.assertNotIn("all gates pass — safe to push", r.stderr)

    def test_dev_overflow_refuses_a_configure_that_compiles(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_SERVES_GATE="1", FAKE_TARTCI_ROLE="dev-overflow", FAKE_CMAKE_COMPILES="1",
                       FAKE_FAMILIES_SAYS="families check must not run on a compiled tree")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("the configure compiled core/CMakeFiles/pulp-core.dir/a.cpp.o", r.stderr)
        self.assertNotIn("families check must not run", r.stderr)
        self.assertIn("changed-surface script families: FAILED, not verified", r.stderr)
        self.assertEqual(self.temp_trees(), [])

    def test_gate_host_family_drift_prints_the_configure_only_write_command(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_SERVES_GATE="1", FAKE_TARTCI_ROLE="dev-overflow", FAKE_FAMILIES_RC="1",
                       FAKE_FAMILIES_SAYS="  tools/scripts/test_alpha.py: newly mapped",
                       FAKE_STATIC_RC="1",
                       FAKE_STATIC_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual(len(self.configures()), 1)
        self.assertIn("python3 tools/scripts/changed_surface_script_families.py --configure-only --write",
                      r.stderr)
        # The temporary tree is gone, so no command may name it.
        self.assertNotIn("--build-dir build-configure-only", r.stderr)
        self.assertEqual(self.temp_trees(), [])

    def test_gate_host_opt_out_still_fails_a_families_flip_without_configuring(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_SERVES_GATE="1", FAKE_TARTCI_ROLE="dedicated-builder",
                       PULP_GATES_NO_CONFIGURE="1", FAKE_STATIC_RC="1",
                       FAKE_STATIC_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual(self.configures(), [])
        self.assertIn("tools/scripts/test_alpha.py: newly mapped", r.stderr)
        self.assertIn("one or more gates failed", r.stderr)

    def test_gate_host_summary_points_diff_coverage_off_the_host(self) -> None:
        self.write("README.md", "readme, edited\n")
        self.commit()
        r = self.gates(FAKE_SERVES_GATE="1", FAKE_TARTCI_ROLE="dev-overflow")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("Diff-coverage NOT run, and refused on this gate host", r.stderr)
        self.assertNotIn("Diff-coverage NOT run (slow)", r.stderr)

    def test_light_and_non_gate_profiles_keep_local_build_path(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        for serves, role in (("1", "light"), ("0", "dedicated-builder")):
            with self.subTest(serves=serves, role=role):
                r = self.gates(FAKE_SERVES_GATE=serves, FAKE_TARTCI_ROLE=role)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("▸ generated test manifests", r.stderr)
                self.assertNotIn("[gate-host]", r.stderr)
        # The first run configured build-gate; the second reused it.
        self.assertEqual(len(self.configures()), 1)

    def test_a_current_configured_build_is_reused(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        subprocess.run([str(self.bin / "cmake"), "-S", str(self.root), "-B", str(self.root / "build-gate")],
                       check=True, env=self.env(FAKE_CMAKE_LOG=str(self.tmp / "pre.log")))
        query = self.root / "build-gate/.cmake/api/v1/query/codemodel-v2"
        query.parent.mkdir(parents=True)
        query.touch()
        r = self.gates()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.configures(), [])
        self.assertIn("script-test-inputs: OK", r.stderr)

    def test_the_lane_accepts_the_build_dir_flag_its_merge_tree_caller_passes(self) -> None:
        # merge_tree_script_state.py runs this lane with `--build-dir <configured>`
        # rather than through gates.sh. The lane must take that flag as the same
        # declaration PULP_GATES_BUILD_DIR makes: check that build, configure
        # nothing. It rejected the flag outright, which made every merge-tree
        # verdict on a host with a configured build read "stale against main".
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        elsewhere = self.root / "build-elsewhere"
        subprocess.run([str(self.bin / "cmake"), "-S", str(self.root), "-B", str(elsewhere)],
                       check=True, env=self.env(FAKE_CMAKE_LOG=str(self.tmp / "pre.log")))
        query = elsewhere / ".cmake/api/v1/query/codemodel-v2"
        query.parent.mkdir(parents=True)
        query.touch()
        r = subprocess.run([sys.executable, str(self.root / "tools/scripts/gates_script_inputs.py"),
                            "--base", "main", "--repo-root", str(self.root),
                            "--build-dir", str(elsewhere)],
                           cwd=self.root, env=self.env(), capture_output=True, text=True,
                           encoding="utf-8", timeout=300)
        out = r.stdout + r.stderr
        self.assertEqual(r.returncode, 0, out)
        self.assertNotIn("unrecognized arguments", out)
        self.assertEqual(self.configures(), [])
        self.assertIn(str(elsewhere), out)
        self.assertIn("script-test-inputs: OK", out)

    def test_a_declared_temporary_configure_only_tree_is_neither_used_nor_configured(self) -> None:
        # A build-configure-only.* tree belongs to one configure_only.py run,
        # which deletes it; an override naming one must not check against it
        # or configure into it. Control: the build-elsewhere test above.
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        temp = self.root / "build-configure-only.abc123"
        subprocess.run([str(self.bin / "cmake"), "-S", str(self.root), "-B", str(temp)],
                       check=True, env=self.env(FAKE_CMAKE_LOG=str(self.tmp / "pre.log")))
        query = temp / ".cmake/api/v1/query/codemodel-v2"
        query.parent.mkdir(parents=True)
        query.touch()
        for how in ("flag", "env"):
            with self.subTest(how=how):
                args = ["--build-dir", str(temp)] if how == "flag" else []
                env = self.env() if how == "flag" else self.env(PULP_GATES_BUILD_DIR=str(temp))
                r = subprocess.run([sys.executable, str(self.root / "tools/scripts/gates_script_inputs.py"),
                                    "--base", "main", "--repo-root", str(self.root), *args],
                                   cwd=self.root, env=env, capture_output=True, text=True,
                                   encoding="utf-8", timeout=300)
                out = r.stdout + r.stderr
                self.assertEqual(self.configures(), [], out)
                self.assertNotIn("script-test-inputs: OK", out)
                self.assertIn("temporary configure_only.py tree", out)
                self.assertIn("NOT CHECKED locally", out)

    def test_a_reused_build_without_a_codemodel_query_is_reconfigured_once(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        subprocess.run([str(self.bin / "cmake"), "-S", str(self.root), "-B", str(self.root / "build-gate")],
                       check=True, env=self.env(FAKE_CMAKE_LOG=str(self.tmp / "pre.log")))
        r = self.gates()
        self.assertEqual(r.returncode, 0, r.stderr)
        calls = self.configures()
        self.assertEqual(len(calls), 1, r.stderr)
        self.assertNotIn("-G", calls[0].split())  # a reconfigure of the same tree, not a fresh one
        self.assertIn("changed-surface script families: OK", r.stderr)
        self.assertNotIn("NOT CHECKED", r.stderr)

    def test_opt_out_keeps_not_checked_and_says_so_loudly(self) -> None:
        self.write("test/CMakeLists.txt", "# registrations, edited\n")
        self.commit()
        r = self.gates(PULP_GATES_NO_CONFIGURE="1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.configures(), [])
        self.assertIn("!!! PULP_GATES_NO_CONFIGURE=1", r.stderr)
        # The CMake edit can also move the consumption census's target graph.
        for test in ("script-test-inputs-drift", "source-selftest-lane-contract",
                     "changed-surface-script-families-drift", "consumption-census-drift"):
            self.assertIn(f"[script-inputs] NOT CHECKED locally: {test}", r.stderr)
        self.assertIn("PASSED WITH 4 NOT CHECKED", r.stderr)
        self.assertNotIn("(static)", r.stderr)  # no families surface touched, no prediction

    def test_opt_out_on_a_families_surface_fails_instead_of_not_checked(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(PULP_GATES_NO_CONFIGURE="1")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual(self.configures(), [])
        self.assertIn("changed-surface script families (static): OK", r.stderr)
        self.assertIn("changed-surface script families: FAILED, not verified", r.stderr)
        self.assertIn("python3 tools/scripts/changed_surface_script_families.py --configure-only --write",
                      r.stderr)
        self.assertNotIn("NOT CHECKED locally: changed-surface-script-families-drift", r.stderr)
        for test in ("script-test-inputs-drift", "source-selftest-lane-contract"):
            self.assertIn(f"[script-inputs] NOT CHECKED locally: {test}", r.stderr)

    def test_static_prediction_of_a_flip_is_reported_before_the_configured_check(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(PULP_GATES_NO_CONFIGURE="1", FAKE_STATIC_RC="1",
                       FAKE_STATIC_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("tools/scripts/test_alpha.py: newly mapped", r.stderr)
        self.assertIn("the build-free prediction above found a mapping flip", r.stderr)

    def test_the_configured_check_overrides_a_wrong_static_prediction(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_STATIC_RC="1", FAKE_STATIC_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(len(self.configures()), 1)
        self.assertIn("the configured check decides", r.stderr)

    def test_families_surface_mirrors_the_generators_blocks_on(self) -> None:
        sys.path.insert(0, str(HERE))
        sys.path.insert(0, str(HERE.parent / "ci"))
        import changed_surface_script_families as generator
        import gates_script_inputs as lane
        sample = {".shipyard/config.toml", ".shipyard/changed-surface-families.toml",
                  ".shipyard/changed-surface-families/script-readers-0.toml",
                  "test/ctest_script_inputs.json", "tools/scripts/changed_surface_script_families.py",
                  "tools/scripts/new_tool.py", "tools/scripts/sub/dir.py", "tools/scripts/run.sh",
                  ".agents/skills/ci/SKILL.md", ".agents/skills/ci/notes.md", "core/x.cpp",
                  "tools/ci/thing.py", "test/CMakeLists.txt"}
        self.assertEqual(set(lane.families_surface(sample)),
                         {p for p in sample if generator.blocks_on(p)})

    def test_hand_edited_list_fails_and_prints_the_write_command(self) -> None:
        self.write("tools/scripts/test_alpha.py", "import alpha_lib\nprint('alpha')\n")
        self.commit("add an import without regenerating the list")
        r = self.gates()
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual(len(self.configures()), 1)
        self.assertIn("stale entry: alpha", r.stderr)
        self.assertIn("python3 tools/scripts/script_test_inputs.py --build-dir build-gate --write",
                      r.stderr)

    def test_unreadable_base_fails_without_suggesting_regeneration(self) -> None:
        git(self.root, "checkout", "-q", "main")
        self.write("test/ctest_script_inputs/meta.json", "{\n")
        self.commit("corrupt the base manifest")
        git(self.root, "checkout", "-q", "topic")
        git(self.root, "rm", "test/ctest_script_inputs/tests/alpha.json")
        self.commit("remove a live entry")
        result = self.gates()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("cannot read the requested base: manifest at 'main'", result.stderr)
        self.assertNotIn("script-test-inputs: DRIFT", result.stderr)

    def test_missing_requested_base_fails_before_configure(self) -> None:
        result = subprocess.run(
            [sys.executable, str(self.root / "tools/scripts/gates_script_inputs.py"),
             "--base", "definitely-missing-ref", "--repo-root", str(self.root)],
            cwd=self.root, env=self.env(), capture_output=True, encoding="utf-8", timeout=60,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, output)
        self.assertIn("definitely-missing-ref", output)
        self.assertIn("does not resolve to a commit", output)
        self.assertNotIn("NOT CHECKED", output)
        self.assertEqual(self.configures(), [])


    def test_selftest_added_without_regenerating_the_manifest_fails(self) -> None:
        # The registration gains TIMEOUT 300; the hand-kept manifest still says 120.
        inventory = json.loads(self.inventory.read_text(encoding="utf-8"))
        inventory["tests"][1]["properties"][1]["value"] = 300.0
        self.inventory.write_text(json.dumps(inventory), encoding="utf-8")
        self.write("tools/ci/test_beta.py", "print('beta, slower')\n")
        self.commit("change a selftest's budget without regenerating the manifest")
        r = self.gates()
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("beta: TIMEOUT 300.0 != manifest 120.0", r.stderr)
        self.assertIn("python3 tools/ci/source_selftests.py write --build-dir build-gate", r.stderr)

    def test_family_drift_fails_with_the_write_command(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_FAMILIES_RC="1",
                       FAKE_FAMILIES_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("tools/scripts/test_alpha.py: newly mapped", r.stderr)
        self.assertIn("python3 tools/scripts/changed_surface_script_families.py --build-dir build-gate --write",
                      r.stderr)

    def test_a_families_skip_on_a_families_surface_fails_not_passes(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_FAMILIES_RC="77", FAKE_FAMILIES_SAYS="SKIP: no codemodel reply")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("FAILED, not verified (changed_surface_script_families.py --check exited 77", r.stderr)
        self.assertNotIn("NOT CHECKED locally: changed-surface-script-families-drift", r.stderr)

    def test_a_families_skip_names_the_checkers_reason_and_the_remedy(self) -> None:
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        reason = ("changed-surface script families: SKIP: build is not a gate-profile build "
                  "(PULP_BUILD_EXAMPLES=ON (the gate configures OFF))")
        r = self.gates(FAKE_FAMILIES_RC="77", FAKE_FAMILIES_SAYS=reason)
        self.assertEqual(r.returncode, 1, r.stderr)
        # The checker's own SKIP reason is carried into the failing line, not only the code.
        self.assertIn("checker says: build is not a gate-profile build", r.stderr)
        # And the known prerequisites are listed with the commands that satisfy them.
        self.assertIn("-DPULP_BUILD_EXAMPLES=OFF", r.stderr)
        self.assertIn("npm ci", r.stderr)
        self.assertIn("tools/import-design/jsx-runtime", r.stderr)

    def test_a_families_drift_failure_does_not_print_the_skip_remedy(self) -> None:
        # Control: only an exit-77 skip prints the prerequisite remedy.
        self.write("tools/scripts/test_alpha.py", "print('alpha, edited')\n")
        self.commit()
        r = self.gates(FAKE_FAMILIES_RC="1",
                       FAKE_FAMILIES_SAYS="  tools/scripts/test_alpha.py: newly mapped")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertNotIn("npm ci", r.stderr)

    def test_a_new_public_header_with_a_stale_census_fails_and_prints_the_write_command(self) -> None:
        # The planted case: the census does not list the header this diff adds.
        self.write("core/foo/include/pulp/foo/added.hpp", "#pragma once\n")
        self.commit("add a public header without regenerating the census")
        r = self.gates(FAKE_CENSUS_RC="1",
                       FAKE_CENSUS_SAYS="public header added under core/foo/include: pulp/foo/added.hpp")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("core/foo/include/pulp/foo/added.hpp", r.stderr)
        self.assertIn("public header added under core/foo/include: pulp/foo/added.hpp", r.stderr)
        self.assertIn("python3 tools/scripts/consumption_census.py --build-dir build-gate --write",
                      r.stderr)
        self.assertIn("git add docs/status/consumption-profiles.json", r.stderr)

    def test_a_new_public_header_with_a_current_census_passes_after_running_the_check(self) -> None:
        # Control for the case above: the same diff passes only because the
        # check ran and found the census current, not because it never ran.
        self.write("core/foo/include/pulp/foo/added.hpp", "#pragma once\n")
        self.commit()
        r = self.gates(FAKE_CENSUS_SAYS="census: the stub ran and is current")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("census: the stub ran and is current", r.stderr)
        self.assertNotIn("consumption-census: DRIFT", r.stderr)

    def test_a_renamed_or_deleted_public_header_owes_the_census(self) -> None:
        git(self.root, "mv", "core/foo/include/pulp/foo/existing.hpp",
            "core/foo/include/pulp/foo/renamed.hpp")
        self.commit("rename a public header")
        r = self.gates(FAKE_CENSUS_RC="1", FAKE_CENSUS_SAYS="public header renamed")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("core/foo/include/pulp/foo/renamed.hpp", r.stderr)

        git(self.root, "rm", "-q", "core/foo/include/pulp/foo/renamed.hpp")
        self.commit("delete it")
        r = self.gates(FAKE_CENSUS_RC="1", FAKE_CENSUS_SAYS="public header removed")
        self.assertEqual(r.returncode, 1, r.stderr)

    def test_editing_an_existing_public_header_does_not_run_the_census(self) -> None:
        self.write("core/foo/include/pulp/foo/existing.hpp", "#pragma once\n// edited\n")
        self.commit()
        r = self.gates(FAKE_CENSUS_RC="1", FAKE_CENSUS_SAYS="should not run")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("should not run", r.stderr)
        self.assertEqual(self.configures(), [])

    def test_census_internal_error_fails_the_gate(self) -> None:
        self.write("core/foo/include/pulp/foo/added.hpp", "#pragma once\n")
        self.commit()
        r = self.gates(FAKE_CENSUS_RC="2", FAKE_CENSUS_SAYS="facts file is missing")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertNotIn("NOT CHECKED locally: consumption-census-drift", r.stderr)
        self.assertIn("ended with status 2", r.stderr)

    def test_opt_out_reports_the_census_not_checked(self) -> None:
        self.write("core/foo/include/pulp/foo/added.hpp", "#pragma once\n")
        self.commit()
        r = self.gates(PULP_GATES_NO_CONFIGURE="1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("NOT CHECKED locally: consumption-census-drift", r.stderr)
        self.assertEqual(self.configures(), [])


class TouchReasonsTests(unittest.TestCase):
    """The configure decision itself, without gates.sh."""

    def setUp(self) -> None:
        sys.path.insert(0, str(HERE))
        import script_test_inputs
        self.sti = script_test_inputs
        self.tmp = Path(tempfile.mkdtemp(prefix="touch-reasons-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        root = self.root = self.tmp
        for rel, text in {"tools/lib/a.py": "x\n", "tools/lib/data.json": "{}\n",
                          "tools/test_a.py": "x\n", "core/x.cpp": "x\n",
                          "core/CMakeLists.txt": "add_library(x)\n",
                          "tools/CMakeLists.txt": "add_test(NAME a COMMAND a)\n"}.items():
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text(text, encoding="utf-8")
        lst = {"tests": {"a": {"entry": "tools/test_a.py", "inputs": ["tools/lib", "tools/test_a.py"],
                               "kind": "python"}}}
        (root / "test").mkdir()
        (root / "test/ctest_script_inputs.json").write_text(json.dumps(lst), encoding="utf-8")
        git(root, "init", "-q", "-b", "main")
        git(root, "config", "user.email", "t@example.com")
        git(root, "config", "user.name", "t")
        git(root, "add", ".")
        git(root, "commit", "-q", "-m", "base")

    def reasons_after(self, rel: str) -> list[str]:
        (self.root / rel).write_text("changed\n" + ("add_test(\n" if rel == "tools/CMakeLists.txt" else ""),
                                     encoding="utf-8")
        return self.sti.touch_reasons(self.root, "main")

    def test_each_path_class(self) -> None:
        self.assertTrue(self.reasons_after("tools/test_a.py"))            # declared entry (uncommitted)
        git(self.root, "checkout", "-q", ".")
        self.assertTrue(self.reasons_after("tools/lib/a.py"))             # script under an input dir
        git(self.root, "checkout", "-q", ".")
        self.assertEqual(self.reasons_after("tools/lib/data.json"), [])   # data under an input dir
        git(self.root, "checkout", "-q", ".")
        self.assertEqual(self.reasons_after("core/x.cpp"), [])
        git(self.root, "checkout", "-q", ".")
        self.assertEqual(self.reasons_after("core/CMakeLists.txt"), [])   # registers no tests
        git(self.root, "checkout", "-q", ".")
        self.assertTrue(self.reasons_after("tools/CMakeLists.txt"))       # registers tests
        git(self.root, "checkout", "-q", ".")
        self.assertTrue(self.reasons_after("test/ctest_script_inputs.json"))
        git(self.root, "checkout", "-q", ".")
        # One fragment per entry: editing any fragment is editing the list.
        frag = self.root / "test/ctest_script_inputs/tests/a.json"
        frag.parent.mkdir(parents=True)
        frag.write_text("{}\n", encoding="utf-8")
        git(self.root, "add", str(frag))
        self.assertTrue(any(r.startswith("test/ctest_script_inputs/tests/a.json (the list itself")
                            for r in self.sti.touch_reasons(self.root, "main")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
