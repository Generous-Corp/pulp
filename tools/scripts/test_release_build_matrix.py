#!/usr/bin/env python3
"""Tests for release_build_matrix.py — the active_platforms → matrix-legs map."""

from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

from release_artifact_contents import DEFAULT_MATRIX_PATH, ProductMatrix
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


def matrix_with(
    active: list[str] | None, vellum_platforms: list[str] | None = None
) -> ProductMatrix:
    doc = json.loads(DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
    doc["platforms"] = FULL_PLATFORMS
    if vellum_platforms is not None:
        doc["ui_from_vellum_platforms"] = vellum_platforms
    if active is None:
        doc.pop("active_platforms", None)
    else:
        doc["active_platforms"] = active
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as handle:
        handle.write(json.dumps(doc))
        path = Path(handle.name)
    try:
        return ProductMatrix.load(path)
    finally:
        path.unlink()


class ActiveSubsetFiltering(unittest.TestCase):
    def test_arm_only_yields_exactly_one_leg(self) -> None:
        matrix = matrix_with(["darwin-arm64"])
        build = build_include(matrix)
        self.assertEqual(
            build, [{"platform": "darwin-arm64", "os": "macos-15", "artifact": "pulp", "ui_from_vellum": "ON"}]
        )
        self.assertEqual(
            smoke_include(matrix),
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


class VellumUiPolicy(unittest.TestCase):
    def test_current_policy_reproduces_the_release_matrices(self) -> None:
        matrix = matrix_with(FULL_PLATFORMS, ["darwin-arm64"])
        expected = [
            {"platform": "darwin-arm64", "os": "macos-15", "artifact": "pulp", "ui_from_vellum": "ON"},
            {"platform": "darwin-x64", "os": "macos-15-xcompile", "artifact": "pulp", "ui_from_vellum": "OFF"},
            {"platform": "linux-x64", "os": "ubuntu-24.04", "artifact": "pulp",
             "container": "ubuntu:22.04", "ui_from_vellum": "OFF"},
            {"platform": "linux-arm64", "os": "ubuntu-24.04-arm", "artifact": "pulp", "ui_from_vellum": "OFF"},
            {"platform": "windows-x64", "os": "windows-latest", "artifact": "pulp.exe", "ui_from_vellum": "OFF"},
            {"platform": "windows-arm64", "os": "windows-11-arm", "artifact": "pulp.exe", "ui_from_vellum": "OFF"},
        ]
        self.assertEqual(build_include(matrix), expected)
        self.assertEqual(
            smoke_include(matrix),
            [{key: value for key, value in leg.items() if key != "container"} for leg in expected],
        )

    def test_adding_windows_x64_changes_only_its_ui_mode(self) -> None:
        before = matrix_with(FULL_PLATFORMS, ["darwin-arm64"])
        after = matrix_with(FULL_PLATFORMS, ["darwin-arm64", "windows-x64"])
        for include in (build_include, smoke_include):
            with self.subTest(include=include.__name__):
                expected = include(before)
                next(leg for leg in expected if leg["platform"] == "windows-x64")["ui_from_vellum"] = "ON"
                self.assertEqual(include(after), expected)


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
