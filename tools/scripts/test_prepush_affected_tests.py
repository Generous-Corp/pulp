#!/usr/bin/env python3
"""Focused controls for the pre-push affected-test wrapper."""
from __future__ import annotations

import importlib.util
import contextlib
import io
import json
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "prepush_affected_tests", ROOT / "tools/scripts/prepush_affected_tests.py"
)
assert SPEC and SPEC.loader
module = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(module)


def test_missing_build_is_an_explicit_skip() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        assert module.main(["--root", tmp]) == 77


def test_find_build_requires_configure_marker() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "build").mkdir()
        assert module.find_build(root, None) is None
        (root / "build" / "CMakeCache.txt").write_text(
            "# configured\n", encoding="utf-8"
        )
        assert module.find_build(root, None) == (root / "build").resolve()


def test_focused_build_materializes_affected_targets() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        build = root / "build"
        build.mkdir()
        (build / "CMakeCache.txt").write_text("# configured\n", encoding="utf-8")
        calls: list[list[str]] = []

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append(command)
            if command[1:3] == ["affected", "--json"]:
                return subprocess.CompletedProcess(
                    command, 0, json.dumps({"mode": "focused", "targets": ["missing-test"]}), ""
                )
            return subprocess.CompletedProcess(command, 0, "", "")

        original = module.subprocess.run
        module.subprocess.run = run
        try:
            assert module.build_affected_targets(root, build, "origin/main") == 0
        finally:
            module.subprocess.run = original
        assert calls[0][0:3] == ["pulp", "affected", "--json"]
        assert calls[1][0:2] == ["pulp", "build"]
        assert calls[1][2:] == ["--target", "missing-test"]


def test_failed_focused_build_is_named_unbuilt() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        build = root / "build"
        build.mkdir()

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[1] == "affected":
                return subprocess.CompletedProcess(
                    command, 0, json.dumps({"mode": "focused", "targets": ["missing-test"]}), ""
                )
            return subprocess.CompletedProcess(command, 7, "", "")

        original = module.subprocess.run
        module.subprocess.run = run
        error = io.StringIO()
        try:
            with contextlib.redirect_stderr(error):
                assert module.build_affected_targets(root, build, "origin/main") == module.UNBUILT
        finally:
            module.subprocess.run = original
        assert "UNBUILT" in error.getvalue()


def _configured_root(tmp: str) -> tuple[Path, Path]:
    root = Path(tmp)
    build = root / "build"
    build.mkdir()
    (build / "CMakeCache.txt").write_text("# configured\n", encoding="utf-8")
    return root, build


def test_missing_pulp_binary_is_unbuilt_not_a_crash() -> None:
    def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        raise FileNotFoundError(command[0])

    with tempfile.TemporaryDirectory() as tmp:
        root, build = _configured_root(tmp)
        original = module.subprocess.run
        module.subprocess.run = run
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                assert module.build_affected_targets(root, build, "origin/main") == module.UNBUILT
        finally:
            module.subprocess.run = original


def test_a_failing_build_never_forwards_its_own_exit_code() -> None:
    for code in (1, 77):
        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[1:3] == ["affected", "--json"]:
                return subprocess.CompletedProcess(
                    command, 0, json.dumps({"mode": "focused", "targets": ["t"]}), ""
                )
            return subprocess.CompletedProcess(command, code, "", "")

        with tempfile.TemporaryDirectory() as tmp:
            root, build = _configured_root(tmp)
            original = module.subprocess.run
            module.subprocess.run = run
            try:
                with contextlib.redirect_stderr(io.StringIO()):
                    assert module.build_affected_targets(root, build, "origin/main") == module.UNBUILT
            finally:
                module.subprocess.run = original


def test_a_build_tree_pulp_cannot_target_is_unbuilt() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        other = root / "build-release"
        other.mkdir()
        (other / "CMakeCache.txt").write_text("# configured\n", encoding="utf-8")
        calls: list[list[str]] = []

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append(command)
            return subprocess.CompletedProcess(command, 0, json.dumps({"mode": "full"}), "")

        original = module.subprocess.run
        module.subprocess.run = run
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                assert module.build_affected_targets(root, other.resolve(), "origin/main") == module.UNBUILT
        finally:
            module.subprocess.run = original
        assert calls == [], "pulp must not run for a tree it cannot build"


def test_the_runner_is_told_to_report_unbuilt_prerequisites_as_not_checked() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root, build = _configured_root(tmp)
        seen: list[list[str]] = []

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            seen.append(command)
            return subprocess.CompletedProcess(command, 77, "", "")

        original_run, original_build = module.subprocess.run, module.build_affected_targets
        module.subprocess.run = run
        module.build_affected_targets = lambda *args: 0
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                assert module.main(["--root", str(root)]) == 77
        finally:
            module.subprocess.run = original_run
            module.build_affected_targets = original_build
        assert "--unbuilt-not-checked" in seen[-1]


if __name__ == "__main__":
    test_missing_build_is_an_explicit_skip()
    test_find_build_requires_configure_marker()
    test_focused_build_materializes_affected_targets()
    test_failed_focused_build_is_named_unbuilt()
    test_missing_pulp_binary_is_unbuilt_not_a_crash()
    test_a_failing_build_never_forwards_its_own_exit_code()
    test_a_build_tree_pulp_cannot_target_is_unbuilt()
    test_the_runner_is_told_to_report_unbuilt_prerequisites_as_not_checked()
    print("prepush_affected_tests: ok")
