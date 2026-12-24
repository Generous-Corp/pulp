#!/usr/bin/env python3
"""Self-test for setup_bootstrap_plan_guard.py.

A guard that cannot fail is worth nothing, so every case here regresses a
copy of the real setup.sh in a scratch directory and requires the guard to
reject it. The unmutated copy is the control: if that one does not pass, the
mutants prove nothing.
"""

from __future__ import annotations

import shutil
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
GUARD = REPO_ROOT / "tools" / "scripts" / "setup_bootstrap_plan_guard.py"
SETUP = REPO_ROOT / "setup.sh"


def run_guard(setup: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(GUARD), "--setup", str(setup)],
        capture_output=True,
        text=True,
        timeout=300,
    )


class SetupBootstrapPlanGuardTest(unittest.TestCase):
    def _copy(self, tmp: str) -> Path:
        target = Path(tmp) / "setup.sh"
        shutil.copy2(SETUP, target)
        return target

    def _assert_rejects(self, old: str, new: str, expect: str) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            setup = self._copy(tmp)
            text = setup.read_text()
            self.assertIn(old, text, f"anchor not found in setup.sh: {old!r}")
            setup.write_text(text.replace(old, new, 1))
            result = run_guard(setup)
            self.assertEqual(
                result.returncode,
                1,
                f"guard accepted a regressed setup.sh\n{result.stdout}{result.stderr}",
            )
            self.assertIn(expect, result.stdout + result.stderr)

    def test_unmutated_copy_passes(self) -> None:
        """Control — without this the rejections below could be anything."""
        with tempfile.TemporaryDirectory() as tmp:
            result = run_guard(self._copy(tmp))
            self.assertEqual(
                result.returncode, 0, f"{result.stdout}{result.stderr}"
            )

    def test_repo_setup_passes(self) -> None:
        result = run_guard(SETUP)
        self.assertEqual(result.returncode, 0, f"{result.stdout}{result.stderr}")

    def _deps_only_dry_run(self, ui: str) -> str:
        env = os.environ.copy()
        env["PULP_UI"] = ui
        with tempfile.TemporaryDirectory(prefix=f"pulp-setup-ui-{ui}-") as cache:
            env["PULP_SHARED_FETCHCONTENT_SOURCE_DIR"] = cache
            env["PULP_VELLUM_SDK_CACHE"] = str(Path(cache) / "vellum-sdk")
            result = subprocess.run(
                ["bash", str(SETUP), "--deps-only", "--dry-run", "--non-interactive"],
                cwd=REPO_ROOT, env=env, capture_output=True, text=True, encoding="utf-8", timeout=30,
            )
        # The isolated dry run intentionally has no VST3 cache, so dependency
        # bootstrap may report that unrelated cache as incomplete; the UI
        # selection is still fully exercised before that point.
        self.assertIn(result.returncode, (0, 1), f"{result.stdout}{result.stderr}")
        return result.stdout + result.stderr

    # Exact strings the rendering provisioning paths print. Matching these
    # (not a bare "Skia") keeps the test independent of the wording of the
    # PULP_UI=none skip notice.
    RENDERING_MARKERS = (
        "Staging the pinned Vellum SDK",
        "Vellum SDK not yet available for",
        "bundle_vellum_sdk.py --vellum pinned",
        "WebGPU-distribution",
        "wgpu-native",
        "Provisioning prebuilt Skia",
        "Skia build directory",
    )

    def test_ui_none_skips_rendering_downloads(self) -> None:
        output = self._deps_only_dry_run("none")
        for marker in self.RENDERING_MARKERS:
            self.assertNotIn(marker, output)

    def test_ui_vellum_reaches_sdk_staging(self) -> None:
        """Control for the PULP_UI=none test: the same dry run with the
        default UI does enter the Vellum branch. On a host with a published
        SDK it prints the staging step; elsewhere it prints the audio-only
        notice. Either way PULP_UI=none must print neither."""
        output = self._deps_only_dry_run("vellum")
        staged = "Staging the pinned Vellum SDK" in output
        unavailable = "Vellum SDK not yet available for" in output
        self.assertTrue(staged or unavailable, output)
        if staged:
            self.assertIn("bundle_vellum_sdk.py --vellum pinned", output)
            self.assertIn("WebGPU-distribution", output)

    def test_unknown_ui_fails(self) -> None:
        env = os.environ.copy()
        env["PULP_UI"] = "mystery"
        result = subprocess.run(
            ["bash", str(SETUP), "--print-plan"],
            cwd=REPO_ROOT, env=env, capture_output=True, text=True, encoding="utf-8", timeout=30,
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("unknown PULP_UI=mystery", result.stderr)

    def test_debug_default_is_rejected(self) -> None:
        self._assert_rejects("BUILD_TYPE=Release\n", "BUILD_TYPE=Debug\n", "default build type")

    def test_examples_on_by_default_is_rejected(self) -> None:
        self._assert_rejects("BUILD_EXAMPLES=OFF\n", "BUILD_EXAMPLES=ON\n", "default examples setting")

    def test_full_setup_refuses_gate_host_through_real_entry_point(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pulp-setup-gate-guard-") as directory:
            root = Path(directory)
            bind = root / "bin"; bind.mkdir()
            shutil.copy2(SETUP, root / "setup.sh")
            tartci = bind / "tartci"
            tartci.write_text("#!/bin/sh\nif [ \"$1\" = host-profile ]; then printf '%s\\n' '{\"reserved_gate_cores\": 14}'; exit 0; fi\nexit 1\n", encoding="utf-8")
            tartci.chmod(0o755)
            env = os.environ.copy()
            path_value = env["PATH"]
            env["PATH"] = f"{bind}:{path_value}"
            env.pop("PULP_SETUP_ALLOW_FULL", None)
            dry_run = subprocess.run(["bash", str(root / "setup.sh"), "--non-interactive", "--dry-run"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", timeout=20)
            self.assertNotEqual(dry_run.returncode, 75, dry_run.stderr)
            plan = subprocess.run(["bash", str(root / "setup.sh"), "--print-plan"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", timeout=20)
            self.assertEqual(plan.returncode, 0, plan.stderr)
            refused = subprocess.run(["bash", str(root / "setup.sh"), "--non-interactive"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", timeout=20)
            self.assertEqual(refused.returncode, 75)
            self.assertIn("--deps-only", refused.stderr)
            self.assertIn("pulp build", refused.stderr)
            allowed = subprocess.run(["bash", str(root / "setup.sh"), "--deps-only", "--print-plan"], cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", timeout=20)
            self.assertEqual(allowed.returncode, 0, allowed.stderr)

    def test_configure_dropping_examples_flag_is_rejected(self) -> None:
        """The printed plan and the real configure can drift; both are checked."""
        self._assert_rejects(
            '    -DPULP_BUILD_EXAMPLES="$BUILD_EXAMPLES"',
            "",
            "configure does not pass",
        )

    def test_configure_hardcoding_a_build_type_is_rejected(self) -> None:
        self._assert_rejects(
            '-DCMAKE_BUILD_TYPE="$BUILD_TYPE"',
            "-DCMAKE_BUILD_TYPE=Debug",
            "configure does not pass",
        )

    def test_build_claiming_its_own_parallelism_is_rejected(self) -> None:
        self._assert_rejects(
            'cmake --build "$REPO_ROOT/build"',
            'cmake --build "$REPO_ROOT/build" -j"$(sysctl -n hw.ncpu)"',
            "sets its own parallelism",
        )

    def test_configure_dropping_the_generator_is_rejected(self) -> None:
        self._assert_rejects(
            'cmake ${GENERATOR:+-G "$GENERATOR"} -S',
            "cmake -S",
            "configure does not pass",
        )

    @unittest.skipUnless(shutil.which("ninja"), "ninja is not on PATH")
    def test_makefiles_default_with_ninja_available_is_rejected(self) -> None:
        self._assert_rejects("    GENERATOR=Ninja\n", "    :\n", "fresh build dir generator")

    def test_broken_debug_override_is_rejected(self) -> None:
        self._assert_rejects(
            "        --debug)   BUILD_TYPE=Debug ;;\n",
            "        --debug)   : ;;\n",
            "--debug resolved to",
        )

    def test_broken_examples_override_is_rejected(self) -> None:
        self._assert_rejects(
            "        --examples) BUILD_EXAMPLES=ON ;;\n",
            "        --examples) : ;;\n",
            "--examples resolved to",
        )


if __name__ == "__main__":
    unittest.main()
