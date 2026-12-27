#!/usr/bin/env python3
"""Tests for release_build_matrix.py — the active_platforms → matrix-legs map."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from unittest import mock

import release_build_matrix
from release_artifact_contents import ContentError, DEFAULT_MATRIX_PATH, ProductMatrix
from release_build_matrix import (
    BUILD_LEGS,
    MatrixLegError,
    build_include,
    main,
    smoke_include,
)

FULL_PLATFORMS = [
    "darwin-arm64",
    "darwin-x64",
    "linux-arm64",
    "linux-x64",
    "windows-arm64",
    "windows-x64",
]


_KEEP = object()


def matrix_with(active: list[str] | None, ui_from_vellum: object = _KEEP) -> ProductMatrix:
    doc = json.loads(DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
    doc["platforms"] = FULL_PLATFORMS
    if active is None:
        doc.pop("active_platforms", None)
    else:
        doc["active_platforms"] = active
    if ui_from_vellum is None:
        doc.pop("ui_from_vellum_platforms", None)
    elif ui_from_vellum is not _KEEP:
        doc["ui_from_vellum_platforms"] = ui_from_vellum
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as handle:
        handle.write(json.dumps(doc))
        path = Path(handle.name)
    try:
        return ProductMatrix.load(path)
    finally:
        path.unlink()


def lock_every_platform():
    """Patch pulp.lock's answer: a pinned Vellum SDK for every platform."""
    return mock.patch.object(
        release_build_matrix, "locked_sdk_platforms", lambda _path=None: frozenset(FULL_PLATFORMS))


class ActiveSubsetFiltering(unittest.TestCase):
    def test_arm_only_yields_exactly_one_leg(self) -> None:
        matrix = matrix_with(["darwin-arm64"], ["darwin-arm64"])
        with lock_every_platform():
            build = build_include(matrix)
            smoke = smoke_include(matrix)
        self.assertEqual(
            build, [{"platform": "darwin-arm64", "os": "macos-15", "artifact": "pulp", "ui_from_vellum": "ON"}]
        )
        self.assertEqual(
            smoke,
            [{"platform": "darwin-arm64", "os": "macos-15", "artifact": "pulp", "ui_from_vellum": "ON"}],
        )

    def test_full_set_restores_all_six_legs(self) -> None:
        # The flip back: deleting the field (or listing everything) must
        # restore every leg — a knob that cannot be flipped back is worse
        # than no knob.
        for active in (None, FULL_PLATFORMS):
            with self.subTest(active=active):
                matrix = matrix_with(active)
                build = build_include(matrix)
                self.assertEqual(
                    [leg["platform"] for leg in build], list(BUILD_LEGS)
                )
                self.assertEqual(len(build), 6)
                self.assertEqual(len(smoke_include(matrix)), 6)

    def test_piecemeal_addition_is_one_list_entry(self) -> None:
        matrix = matrix_with(["darwin-arm64", "windows-arm64"])
        self.assertEqual(
            [leg["platform"] for leg in build_include(matrix)],
            ["darwin-arm64", "windows-arm64"],
        )

    def test_linux_x64_container_reaches_build_but_never_smoke(self) -> None:
        matrix = matrix_with(FULL_PLATFORMS)
        build = {leg["platform"]: leg for leg in build_include(matrix)}
        smoke = {leg["platform"]: leg for leg in smoke_include(matrix)}
        self.assertEqual(build["linux-x64"]["container"], "ubuntu:22.04")
        self.assertNotIn("container", smoke["linux-x64"])

    def test_darwin_x64_stays_on_the_xcompile_sentinel(self) -> None:
        matrix = matrix_with(FULL_PLATFORMS)
        build = {leg["platform"]: leg for leg in build_include(matrix)}
        self.assertEqual(build["darwin-x64"]["os"], "macos-15-xcompile")

    def test_windows_legs_carry_the_exe_artifact(self) -> None:
        matrix = matrix_with(FULL_PLATFORMS)
        for leg in build_include(matrix):
            expected = "pulp.exe" if leg["platform"].startswith("windows-") else "pulp"
            self.assertEqual(leg["artifact"], expected)

    def test_inventory_platform_without_leg_config_fails_loudly(self) -> None:
        doc = json.loads(DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
        doc["platforms"] = FULL_PLATFORMS + ["freebsd-x64"]
        doc["active_platforms"] = ["darwin-arm64"]
        with tempfile.NamedTemporaryFile(
            "w", suffix=".json", delete=False
        ) as handle:
            handle.write(json.dumps(doc))
            path = Path(handle.name)
        try:
            matrix = ProductMatrix.load(path)
        finally:
            path.unlink()
        with self.assertRaises(MatrixLegError):
            build_include(matrix)

    def test_repo_matrix_resolves(self) -> None:
        # Whatever the checked-in knob currently says, it must expand to at
        # least one leg and to configs the workflow can consume.
        matrix = ProductMatrix.load(DEFAULT_MATRIX_PATH)
        build = build_include(matrix)
        self.assertGreaterEqual(len(build), 1)
        for leg in build:
            self.assertIn("platform", leg)
            self.assertIn("os", leg)
            self.assertIn("artifact", leg)


class UiModePolicyFollowsTheList(unittest.TestCase):
    """Each leg's ui_from_vellum policy comes from ui_from_vellum_platforms."""

    def policies(self, matrix: ProductMatrix) -> dict[str, str]:
        return {leg["platform"]: leg["ui_from_vellum"] for leg in build_include(matrix)}

    def test_the_shipped_list_keeps_todays_legs(self) -> None:
        # Byte-for-byte what the hardcoded table produced: only darwin-arm64
        # is ON, and the key sits after the runner configuration.
        with lock_every_platform():
            build = build_include(matrix_with(FULL_PLATFORMS, ["darwin-arm64"]))
        self.assertEqual(
            json.dumps(build),
            json.dumps(
                [
                    {"platform": "darwin-arm64", "os": "macos-15", "artifact": "pulp", "ui_from_vellum": "ON"},
                    {"platform": "darwin-x64", "os": "macos-15-xcompile", "artifact": "pulp", "ui_from_vellum": "OFF"},
                    {"platform": "linux-x64", "os": "ubuntu-24.04", "artifact": "pulp", "container": "ubuntu:22.04", "ui_from_vellum": "OFF"},
                    {"platform": "linux-arm64", "os": "ubuntu-24.04-arm", "artifact": "pulp", "ui_from_vellum": "OFF"},
                    {"platform": "windows-x64", "os": "windows-latest", "artifact": "pulp.exe", "ui_from_vellum": "OFF"},
                    {"platform": "windows-arm64", "os": "windows-11-arm", "artifact": "pulp.exe", "ui_from_vellum": "OFF"},
                ]
            ),
        )

    def test_the_repo_list_drives_the_repo_legs(self) -> None:
        matrix = ProductMatrix.load(DEFAULT_MATRIX_PATH)
        on = {p for p, v in self.policies(matrix).items() if v == "ON"}
        locked = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))["vellum"]["sdk"]
        self.assertEqual(on, set(matrix.ui_from_vellum_platforms) & set(matrix.active_platforms) & set(locked))

    def test_an_empty_or_absent_list_turns_every_leg_off(self) -> None:
        for ui in ([], None):
            with self.subTest(ui=ui):
                self.assertEqual(
                    set(self.policies(matrix_with(FULL_PLATFORMS, ui)).values()), {"OFF"}
                )

    def test_a_platform_without_a_vellum_recipe_is_refused(self) -> None:
        matrix = matrix_with(FULL_PLATFORMS, ["darwin-arm64", "windows-x64"])
        with self.assertRaisesRegex(MatrixLegError, r"windows-x64.*VELLUM_UI_RECIPE_LEGS"):
            build_include(matrix)
        with self.assertRaises(MatrixLegError):
            smoke_include(matrix)

    def test_flipping_a_locked_platform_with_a_recipe_is_one_list_entry(self) -> None:
        recipes = release_build_matrix.VELLUM_UI_RECIPE_LEGS | {"windows-x64"}
        with mock.patch.object(release_build_matrix, "VELLUM_UI_RECIPE_LEGS", recipes), \
                lock_every_platform():
            before = self.policies(matrix_with(FULL_PLATFORMS, ["darwin-arm64"]))
            after = self.policies(matrix_with(FULL_PLATFORMS, ["darwin-arm64", "windows-x64"]))
        self.assertEqual(before["windows-x64"], "OFF")
        self.assertEqual(after["windows-x64"], "ON")
        self.assertEqual(
            {p for p in after if after[p] != before[p]}, {"windows-x64"}
        )

    def test_the_list_must_name_inventory_platforms(self) -> None:
        for bad in (["freebsd-x64"], [7]):
            with self.subTest(bad=bad), self.assertRaises(ContentError):
                matrix_with(FULL_PLATFORMS, bad)

    def test_malformed_sdk_entry_is_rejected_before_membership(self) -> None:
        lock = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        lock["vellum"]["sdk"] = {"darwin-arm64": {
            "url": "https://example.invalid/sdk.tar.gz", "digest": "a" * 64,
            "manifest_digest": "b" * 64}}
        matrix = matrix_with(FULL_PLATFORMS, ["darwin-arm64"])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "pulp.lock"
            path.write_text(json.dumps(lock), encoding="utf-8")
            self.assertEqual(release_build_matrix.vellum_ui_mode(matrix, "darwin-arm64", path), "ON")
            lock["vellum"]["sdk"]["darwin-arm64"]["digest"] = "not-a-pin"
            path.write_text(json.dumps(lock), encoding="utf-8")
            with self.assertRaisesRegex(MatrixLegError, r"vellum\.sdk\.darwin-arm64\.digest"):
                release_build_matrix.vellum_ui_mode(matrix, "darwin-arm64", path)


REPO_ROOT = Path(__file__).resolve().parents[2]
BUILD_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "build.yml"
RELEASE_CLI = REPO_ROOT / ".github" / "workflows" / "release-cli.yml"
# What release_build_matrix.py needs to import, copied beside a fixture matrix.
MATRIX_MODULES = (
    "release_build_matrix.py",
    "release_artifact_contents.py",
    "sdk_capability_handoff.py",
    "sdk_provenance.py",
    "json_schema_lite.py",
)
RUNNERS = {
    "darwin-arm64": ("macOS", "ARM64"),
    "darwin-x64": ("macOS", "X64"),
    "linux-arm64": ("Linux", "ARM64"),
    "linux-x64": ("Linux", "X64"),
    "windows-arm64": ("Windows", "ARM64"),
    "windows-x64": ("Windows", "X64"),
}


def _run_block(workflow: Path, step_name: str) -> str:
    """The run block of one workflow step, dedented."""
    text = workflow.read_text(encoding="utf-8")
    block = text.split(f"- name: {step_name}\n", 1)[1]
    block = block.split("\n      - name: ", 1)[0]
    body = []
    for line in block.split("run: |\n", 1)[1].splitlines():
        if line.strip() and not line.startswith(" " * 10):
            break
        body.append(line[10:])
    return "\n".join(body)


def _build_mode_snippet() -> str:
    """build.yml's Configure lines that decide the runner's UI mode."""
    lines = _run_block(BUILD_WORKFLOW, "Configure").splitlines()
    begin = next(i for i, line in enumerate(lines) if line.startswith('py="$(command -v python3'))
    end = next(i for i in range(begin, len(lines)) if lines[i].startswith('echo "PULP_BUILD_UI_FROM_VELLUM='))
    return "\n".join(lines[begin:end + 1])


class ListFlipReachesEveryConsumer(unittest.TestCase):
    """Adding a platform pulp.lock pins to ui_from_vellum_platforms flips it alone,
    in every place that reads the list: the release legs, the configure replay
    of release-cli.yml, release-cli.yml's source-contract step and build.yml's
    gate configure."""

    BEFORE = ["darwin-arm64"]
    AFTER = ["darwin-arm64", "windows-x64"]

    def setUp(self) -> None:
        # Until release-cli.yml stages a Vellum SDK on every leg, a flip also
        # names the leg's recipe; the fixture supplies it.
        recipes = release_build_matrix.VELLUM_UI_RECIPE_LEGS | {"windows-x64"}
        patcher = mock.patch.object(release_build_matrix, "VELLUM_UI_RECIPE_LEGS", recipes)
        patcher.start()
        self.addCleanup(patcher.stop)
        locked = lock_every_platform()
        locked.start()
        self.addCleanup(locked.stop)

    def fixture(self, root: Path, ui: list[str]) -> Path:
        scripts = root / "tools" / "scripts"
        scripts.mkdir(parents=True, exist_ok=True)
        for name in MATRIX_MODULES:
            text = (REPO_ROOT / "tools" / "scripts" / name).read_text(encoding="utf-8")
            if name == "release_build_matrix.py":
                shipped = 'VELLUM_UI_RECIPE_LEGS: frozenset[str] = frozenset({"darwin-arm64"})'
                self.assertIn(shipped, text)
                text = text.replace(
                    shipped,
                    'VELLUM_UI_RECIPE_LEGS: frozenset[str] = frozenset({"darwin-arm64", "windows-x64"})',
                )
            (scripts / name).write_text(text, encoding="utf-8")
        # build.yml's snippet runs the copy as its own process, on this lock.
        (root / "tools" / "deps").mkdir(parents=True, exist_ok=True)
        (root / "tools" / "deps" / "pulp_lock.py").write_bytes(
            (REPO_ROOT / "tools" / "deps" / "pulp_lock.py").read_bytes())
        lock = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        entry = {"url": "https://example.invalid/sdk.tar.gz", "digest": "a" * 64,
                 "manifest_digest": "b" * 64}
        lock["vellum"]["sdk"] = {platform: entry for platform in FULL_PLATFORMS}
        (root / "pulp.lock").write_text(json.dumps(lock), encoding="utf-8")
        doc = json.loads(DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
        doc["platforms"] = FULL_PLATFORMS
        doc.pop("active_platforms", None)
        doc["ui_from_vellum_platforms"] = ui
        path = scripts / "release_product_matrix.json"
        path.write_text(json.dumps(doc), encoding="utf-8")
        return path

    def legs(self, path: Path) -> dict[str, str]:
        matrix = ProductMatrix.load(path)
        return {leg["platform"]: leg["ui_from_vellum"] for leg in build_include(matrix)}

    def configure_replay(self, path: Path) -> dict[str, str]:
        sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
        try:
            import release_configure_matrix
        finally:
            sys.path.pop(0)
        return {p: release_configure_matrix._leg_ui_policy(p, path) for p in FULL_PLATFORMS}

    def build_gate(self, root: Path) -> dict[str, str]:
        modes = {}
        for platform, (runner_os, runner_arch) in RUNNERS.items():
            env_file = root / f"github-env-{platform}"
            env = dict(os.environ, RUNNER_OS=runner_os, RUNNER_ARCH=runner_arch, GITHUB_ENV=str(env_file))
            result = subprocess.run(
                ["bash", "-eo", "pipefail", "-c", _build_mode_snippet()],
                cwd=root, env=env, capture_output=True, text=True, encoding="utf-8",
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            modes[platform] = env_file.read_text(encoding="utf-8").strip().split("=", 1)[1]
        return modes

    def release_contract(self, root: Path, legs: dict[str, str]) -> dict[str, str]:
        script = _run_block(RELEASE_CLI, "Read the source's release UI contract")
        modes = {}
        for platform, policy in legs.items():
            env_file = root / f"release-env-{platform}"
            env = dict(os.environ, MATRIX_PLATFORM=platform, PULP_RELEASE_LEG_UI_POLICY=policy,
                       GITHUB_ENV=str(env_file))
            result = subprocess.run(["bash", "-eo", "pipefail", "-c", script], cwd=root, env=env,
                                    capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(result.returncode, 0, result.stderr)
            exported = dict(
                line.split("=", 1) for line in env_file.read_text(encoding="utf-8").splitlines()
            )
            modes[platform] = exported["PULP_RELEASE_UI_FROM_VELLUM"]
        return modes

    def consumers(self, ui: list[str]) -> dict[str, dict[str, str]]:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            path = self.fixture(root, ui)
            legs = self.legs(path)
            return {
                "release legs": legs,
                "configure replay": self.configure_replay(path),
                "build.yml gate": self.build_gate(root),
                "release-cli contract": self.release_contract(root, legs),
            }

    def test_the_shipped_list_turns_on_apple_silicon_alone(self) -> None:
        for consumer, modes in self.consumers(self.BEFORE).items():
            with self.subTest(consumer=consumer):
                self.assertEqual({p for p, m in modes.items() if m == "ON"}, {"darwin-arm64"})
                self.assertEqual(set(modes), set(FULL_PLATFORMS))

    def test_one_list_entry_flips_that_platform_everywhere(self) -> None:
        before = self.consumers(self.BEFORE)
        after = self.consumers(self.AFTER)
        for consumer in before:
            with self.subTest(consumer=consumer):
                changed = {p for p in after[consumer] if after[consumer][p] != before[consumer][p]}
                self.assertEqual(changed, {"windows-x64"})
                self.assertEqual(after[consumer]["windows-x64"], "ON")


class RunnerUiMode(unittest.TestCase):
    def run_main(self, *argv: str) -> tuple[int, str]:
        import contextlib
        import io

        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = main(list(argv))
        return code, out.getvalue().strip() or err.getvalue().strip()

    def test_the_repo_list_maps_runners_onto_release_platforms(self) -> None:
        matrix = ProductMatrix.load(DEFAULT_MATRIX_PATH)
        for platform, runner in RUNNERS.items():
            with self.subTest(platform=platform):
                locked = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))["vellum"]["sdk"]
                expected = "ON" if platform in matrix.ui_from_vellum_platforms and platform in locked else "OFF"
                self.assertEqual(self.run_main("--runner-ui-mode", *runner), (0, expected))

    def test_an_unknown_runner_fails_loudly(self) -> None:
        for runner in (("FreeBSD", "X64"), ("macOS", "ARM"), ("macOS", "X86")):
            with self.subTest(runner=runner):
                code, message = self.run_main("--runner-ui-mode", *runner)
                self.assertEqual(code, 1)
                self.assertIn("no release platform", message)


class GithubOutputFormat(unittest.TestCase):
    def test_github_output_lines_parse_as_json(self) -> None:
        import contextlib
        import io

        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            self.assertEqual(main(["--github-output"]), 0)
        lines = dict(
            line.split("=", 1) for line in buffer.getvalue().splitlines() if line
        )
        self.assertEqual(
            set(lines), {"active_platforms", "build_include", "smoke_include"}
        )
        for value in lines.values():
            json.loads(value)


if __name__ == "__main__":
    unittest.main(verbosity=2)
