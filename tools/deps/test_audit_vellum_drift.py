#!/usr/bin/env python3
"""Tests for the renderer-lock agreement check in tools/deps/audit.py."""

from __future__ import annotations

import contextlib
import datetime
import email.utils
import functools
import hashlib
import http.server
import io
import json
import os
import socketserver
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt",)


ROOT = Path(__file__).resolve().parents[2]
# The repository lock; ctest passes it so the input record declares it.
LOCK_FILE = (Path(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].endswith(".lock")
             else ROOT / "pulp.lock")

sys.path.insert(0, str(ROOT / "tools" / "deps"))
import audit  # noqa: E402
import pinned_fetch  # noqa: E402


def setUpModule() -> None:
    """Keep every test here away from the user's own cache of pinned files."""
    temporary = tempfile.TemporaryDirectory()
    unittest.addModuleCleanup(temporary.cleanup)
    patch = mock.patch.dict(os.environ, {pinned_fetch.CACHE_ENV: temporary.name})
    patch.start()
    unittest.addModuleCleanup(patch.stop)


PULP_SHA = "a" * 64
OTHER_SHA = "b" * 64
COMMIT = "c" * 40
# Pinned so transition windows never depend on the wall clock.
PINNED_NOW = datetime.datetime(2026, 11, 21, 12, 0, tzinfo=datetime.timezone.utc)


def manifest(tag: str = "chrome/m158", sha: str = PULP_SHA, **spec_overrides) -> list[dict]:
    spec = {
        "temporary": True,
        "repository": "https://github.com/Generous-Corp/vellum",
        "commit": COMMIT,
        "path": "cmake/VellumSkiaDawn.cmake",
        "pulp_release_asset": "mac-universal",
    }
    spec.update(spec_overrides)
    return [{
        "name": "Skia",
        "version": tag,
        audit.VELLUM_DRIFT_FIELD: spec,
        "determinism": {"release_assets": {"mac-universal": {"url": "u", "sha256": sha}}},
    }]


def vellum_module(sha: str = PULP_SHA, tag: str = "chrome/m158") -> str:
    # The shape Vellum's cmake/VellumSkiaDawn.cmake uses: the digest on the line
    # after set(, and the release named inside a wrapped FATAL_ERROR message.
    return (
        "set(_vellum_expected_archive_sha256\n"
        f'    "{sha}")\n'
        "set(_vellum_expected_skia_sha256\n"
        f'    "{"d" * 64}")\n'
        "    message(FATAL_ERROR\n"
        '        "Vellum: extracted Skia/Dawn libraries do not match the locked "\n'
        f'        "{tag} macOS universal tuple")\n'
    )


def reader(text: str):
    calls = []

    def read(repository: str, commit: str, path: str) -> str:
        calls.append((repository, commit, path))
        return text

    read.calls = calls
    return read


def renderer_lock(sha: str = PULP_SHA, tag: str = "chrome/m158") -> str:
    import json
    return json.dumps({"schema": "gpu-runtime.renderer-lock.v1", "milestone": tag,
                       "platforms": {"macos-arm64": {"sha256": sha, "archives": {}}}})


def lock_manifest(runtime_commit: str | None = COMMIT, **overrides) -> list[dict]:
    spec = {"path": "gpu-runtime/renderer-lock.json", "lock_platform": "macos-arm64"}
    spec.update(overrides)
    entries = manifest(**spec)
    if runtime_commit is not None:
        entries.append({"name": audit.GPU_RUNTIME_ENTRY,
                        "upstream": {"kind": "git-commit", "ref": runtime_commit,
                                     "commit": runtime_commit}})
    return entries


class RendererLockTests(unittest.TestCase):
    def test_the_shared_lock_matches(self) -> None:
        read = reader(renderer_lock())
        self.assertEqual(audit.vellum_renderer_drift(lock_manifest(), read), ("match", []))
        self.assertEqual(read.calls[0][2], "gpu-runtime/renderer-lock.json")

    def test_a_lock_digest_that_differs_fails(self) -> None:
        status, problems = audit.vellum_renderer_drift(lock_manifest(),
                                                       reader(renderer_lock(sha=OTHER_SHA)))
        self.assertEqual(status, "mismatch")
        self.assertIn(f"Vellum {OTHER_SHA}", problems[0])

    @contextlib.contextmanager
    def transition_repo(self, transition: dict | None, *, commit_record: bool):
        temporary = tempfile.TemporaryDirectory()
        repo = Path(temporary.name)
        git = ["git", "-C", str(repo), "-c", "user.email=t@example.invalid",
               "-c", "user.name=transition-test"]
        subprocess.run([*git, "init", "-q", "-b", "main"], check=True)
        if transition is not None:
            record = repo / audit.PIN_TRANSITION_FILE
            record.parent.mkdir(parents=True, exist_ok=True)
            record.write_text(json.dumps(transition), encoding="utf-8")
            if commit_record:
                subprocess.run([*git, "add", audit.PIN_TRANSITION_FILE], check=True)
        subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "base"], check=True)
        base = subprocess.run([*git, "rev-parse", "HEAD"], check=True,
                              capture_output=True, text=True, encoding="utf-8").stdout.strip()
        subprocess.run([*git, "update-ref", "refs/remotes/origin/main", base], check=True)
        subprocess.run([*git, "checkout", "-q", "-b", "work"], check=True)
        with mock.patch.object(audit, "ROOT", repo), mock.patch.dict(
                os.environ, {"GITHUB_BASE_REF": "main"}):
            yield repo
        temporary.cleanup()

    def transition(self, now: datetime.datetime, **overrides) -> dict:
        value = {
            "schema": "pulp.pin-transition.v1",
            "issued_at": (now - datetime.timedelta(days=1)).isoformat().replace("+00:00", "Z"),
            "expires_at": (now + datetime.timedelta(days=1)).isoformat().replace("+00:00", "Z"),
            "owner": "danielraffel",
            "reason": "cycle",
            "entries": [{"artifact_id": "renderer/mac-universal", "old_sha256": PULP_SHA,
                          "new_sha256": OTHER_SHA, "owner": "danielraffel", "reason": "cycle"}],
        }
        value.update(overrides)
        return value

    def drift(self, now: datetime.datetime) -> tuple[str, list[str]]:
        return audit.vellum_renderer_drift(lock_manifest(),
                                            reader(renderer_lock(sha=OTHER_SHA)), now=now)

    def test_working_tree_record_is_ignored(self) -> None:
        now = PINNED_NOW
        with self.transition_repo(self.transition(now), commit_record=False) as repo:
            (repo / audit.PIN_TRANSITION_FILE).parent.mkdir(parents=True, exist_ok=True)
            (repo / audit.PIN_TRANSITION_FILE).write_text(
                json.dumps(self.transition(now)), encoding="utf-8")
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("required on the base", problems[0])

    def test_record_added_by_this_pr_fails_closed(self) -> None:
        now = PINNED_NOW
        with self.transition_repo(None, commit_record=False) as repo:
            record = repo / audit.PIN_TRANSITION_FILE
            record.parent.mkdir(parents=True, exist_ok=True)
            record.write_text(json.dumps(self.transition(now)), encoding="utf-8")
            git = ["git", "-C", str(repo), "-c", "user.email=t@example.invalid",
                   "-c", "user.name=transition-test"]
            subprocess.run([*git, "add", audit.PIN_TRANSITION_FILE], check=True)
            subprocess.run([*git, "commit", "-q", "-m", "add record"], check=True)
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("lands first in its own owner-approved PR", problems[0])

    def test_valid_base_transition_covers_drift(self) -> None:
        now = PINNED_NOW
        with self.transition_repo(self.transition(now), commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "match")
        self.assertEqual(problems, [])

    def test_expired_transition_fails_closed(self) -> None:
        now = PINNED_NOW
        transition = self.transition(
            now, expires_at=(now - datetime.timedelta(seconds=1)).isoformat().replace("+00:00", "Z"))
        with self.transition_repo(transition, commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("expired", problems[0])

    def test_overlong_transition_fails_closed(self) -> None:
        now = PINNED_NOW
        transition = self.transition(
            now, expires_at=(now + datetime.timedelta(days=15)).isoformat().replace("+00:00", "Z"))
        with self.transition_repo(transition, commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("at most 14 days", problems[0])

    def test_future_issued_at_fails_closed(self) -> None:
        now = PINNED_NOW
        transition = self.transition(
            now, issued_at=(now + datetime.timedelta(seconds=1)).isoformat().replace("+00:00", "Z"))
        with self.transition_repo(transition, commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("future", problems[0])

    def test_a_reversed_transition_fails_closed(self) -> None:
        # The digests name the same pair of values in reverse: the record would
        # authorize the opposite renderer change, so direction must be checked.
        now = PINNED_NOW
        reversed_entry = {"artifact_id": "renderer/mac-universal", "old_sha256": OTHER_SHA,
                          "new_sha256": PULP_SHA, "owner": "danielraffel", "reason": "cycle"}
        with self.transition_repo(self.transition(now, entries=[reversed_entry]),
                                  commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("does not name the observed old/new digests", problems[0])

    def test_malformed_transition_fails_closed(self) -> None:
        now = PINNED_NOW
        with self.transition_repo({"schema": "wrong"}, commit_record=True):
            status, problems = self.drift(now)
        self.assertEqual(status, "mismatch")
        self.assertIn("invalid schema", problems[0])

    def test_a_lock_milestone_that_differs_fails(self) -> None:
        status, problems = audit.vellum_renderer_drift(lock_manifest(),
                                                       reader(renderer_lock(tag="chrome/m159")))
        self.assertEqual(status, "mismatch")
        self.assertIn("chrome/m159", problems[0])

    def test_the_lock_must_be_read_at_the_pinned_runtime_commit(self) -> None:
        status, problems = audit.vellum_renderer_drift(lock_manifest(runtime_commit="d" * 40),
                                                       reader(renderer_lock()))
        self.assertEqual(status, "mismatch")
        self.assertIn("must be the same commit", problems[0])

    def test_every_mac_selector_must_resolve_the_locked_asset(self) -> None:
        entries = lock_manifest()
        assets = entries[0]["determinism"]["release_assets"]
        assets["mac-arm64"] = {"url": "u", "sha256": PULP_SHA}
        assets["mac-x86_64"] = {"url": "u", "sha256": PULP_SHA}
        assets["linux-x64"] = {"url": "u", "sha256": OTHER_SHA}
        self.assertEqual(audit.vellum_renderer_drift(entries, reader(renderer_lock())),
                         ("match", []))
        assets["mac-x86_64"] = {"url": "u", "sha256": OTHER_SHA}
        status, problems = audit.vellum_renderer_drift(entries, reader(renderer_lock()))
        self.assertEqual(status, "mismatch")
        self.assertEqual(len(problems), 1)
        self.assertIn("release_assets.mac-x86_64", problems[0])
        self.assertIn(OTHER_SHA, problems[0])

    def test_a_lock_without_the_platform_fails_closed(self) -> None:
        status, problems = audit.vellum_renderer_drift(
            lock_manifest(lock_platform="windows-x64"), reader(renderer_lock()))
        self.assertEqual(status, "unavailable")


class GpuRuntimePinTests(unittest.TestCase):
    """The strict audit evaluates the pin file with real CMake and asserts on what it does."""

    GPU = "tools/cmake/PulpGpuRuntime.cmake"
    LOCK = "tools/cmake/PulpVellumLock.cmake"
    RECORD = "tools/cmake/PulpGpuRuntimeRecord.cmake"
    HELPERS = "tools/cmake/PulpFetchContent.cmake"
    URL = "https://github.com/Generous-Corp/vellum.git"

    @classmethod
    def setUpClass(cls) -> None:
        tokenize = audit.cmake_commands.tokenize

        @functools.lru_cache(maxsize=128)
        def tokens(text: str) -> tuple[audit.cmake_commands.Command, ...]:
            return tuple(tokenize(text))

        # Most fixtures edit one file. Key parsing by contents so the scanner
        # still reads each file and recomputes tree-wide facts for every edit.
        patch = mock.patch.object(audit.cmake_commands, "tokenize", lambda text: list(tokens(text)))
        patch.start()
        cls.addClassCleanup(patch.stop)

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "tools/cmake").mkdir(parents=True)
        # Every file the driver evaluates, so the copy stands for the real tree
        # (test_the_copied_tree_holds_every_file_the_driver_evaluates).
        for rel in audit.GPU_RUNTIME_EVALUATED_FILES:
            (self.root / rel).write_text((ROOT / rel).read_text(encoding="utf-8"), encoding="utf-8")
        (self.root / "pulp.lock").write_text(LOCK_FILE.read_text(encoding="utf-8"), encoding="utf-8")
        self.original = (ROOT / self.GPU).read_text(encoding="utf-8")

    def edit(self, rel: str, old: str, new: str) -> None:
        path = self.root / rel
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def entry(self) -> list[dict]:
        return [{"name": audit.GPU_RUNTIME_ENTRY, "version": "0.2.0 (d361ea5b)",
                 "upstream": {"kind": "git-commit", "ref": COMMIT, "commit": COMMIT},
                 "source_files": [self.GPU]}]

    def problems(self, *probes: str) -> list[str]:
        return audit.gpu_runtime_pin_agreement(self.entry(), self.root, _probes=probes)

    def assertFlags(self, fragment: str, *probes: str) -> None:
        found = self.problems(*probes)
        self.assertTrue(any(fragment in problem for problem in found), found)

    def assertTreeFlags(self, fragment: str) -> None:
        # For what only the tree scan reads: no CMake runs, so many cases stay fast.
        found = audit.gpu_runtime_tree_problems(self.root)
        self.assertTrue(any(fragment in problem for problem in found), found)

    def assertFails(self, *probes: str) -> None:
        self.assertTrue(self.problems(*probes), "the audit accepted an edit it must refuse")

    def test_the_copied_tree_passes(self) -> None:
        self.assertEqual(self.problems(), [])

    def add_gpu_runtime_rows(self, **rows: str) -> None:
        path = self.root / "pulp.lock"
        lock = json.loads(path.read_text(encoding="utf-8"))
        lock["vellum"]["gpu_runtime"].update({key: {"digest": digest}
                                             for key, digest in rows.items()})
        path.write_text(json.dumps(lock), encoding="utf-8")

    def test_all_gpu_runtime_platform_rows_pass(self) -> None:
        platforms = ("darwin-universal", "darwin-x64", "linux-x64", "linux-arm64", "windows-x64",
                     "windows-arm64", "ios-device-arm64", "ios-simulator-arm64", "android-arm64-v8a",
                     "android-x86_64", "wasm32")
        self.add_gpu_runtime_rows(**{key: f"{i:064x}" for i, key in enumerate(platforms, 1)})
        with mock.patch.object(audit, "run_gpu_runtime_driver",
                               wraps=audit.run_gpu_runtime_driver) as driver:
            self.assertEqual(self.problems(), [])
        self.assertEqual({call.kwargs["platform"] for call in driver.call_args_list
                          if "platform" in call.kwargs}, {"darwin-arm64", *platforms})

    def test_bad_linux_gpu_runtime_digest_fails(self) -> None:
        self.add_gpu_runtime_rows(**{"linux-x64": "bad-digest"})
        self.assertFlags("vellum.gpu_runtime.linux-x64.digest")

    def test_wrong_linux_gpu_runtime_digest_forwarded_to_archive_check_fails(self) -> None:
        self.add_gpu_runtime_rows(**{"linux-x64": "a" * 64})
        wrong_digest = "b" * 64
        self.edit(self.GPU, "if(PULP_GPU_RUNTIME_PREFIX)\n",
                  "if(PULP_GPU_RUNTIME_PREFIX)\n"
                  "    if(PULP_VELLUM_LOCK_PLATFORM STREQUAL \"linux-x64\")\n"
                  f"        set(PULP_VELLUM_gpu_runtime_digest \"{wrong_digest}\")\n"
                  "    endif()\n")
        with mock.patch.object(audit, "run_gpu_runtime_driver",
                               wraps=audit.run_gpu_runtime_driver) as driver:
            self.assertFlags("(prefix linux-x64) must check the prefix archive", "prefix linux-x64")
        driver.assert_called_once()

    def test_required_linux_gpu_runtime_row_must_exist(self) -> None:
        self.assertEqual(self.problems(), [])
        self.assertEqual(
            audit.gpu_runtime_pin_agreement(self.entry(), self.root, required_platforms=("linux-x64",)),
            ["pulp.lock has no vellum.gpu_runtime.linux-x64 row"],
        )
        self.add_gpu_runtime_rows(**{"linux-x64": "a" * 64})
        self.assertEqual(
            audit.gpu_runtime_pin_agreement(self.entry(), self.root, required_platforms=("linux-x64",)),
            [],
        )

    def test_the_real_tree_passes(self) -> None:
        import json
        manifest = json.loads((ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))["dependencies"]
        self.assertEqual(audit.gpu_runtime_pin_agreement(manifest), [])

    def test_the_driver_records_what_cmake_evaluates(self) -> None:
        run = audit.run_gpu_runtime_driver(self.root, self.GPU, "0.2.0")
        (_, declare), = run.named("FetchContent_Declare")
        self.assertEqual(declare, ["vellum_gpu_runtime", "GIT_REPOSITORY", self.URL, "GIT_TAG",
                                   json.loads(LOCK_FILE.read_text(encoding="utf-8"))["vellum"]["sha"],
                                   "SOURCE_SUBDIR",
                                   "gpu-runtime"])
        self.assertTrue(run.stopped)

    def test_cmake_missing_fails_closed(self) -> None:
        with mock.patch.object(audit, "find_cmake", lambda: None):
            self.assertFlags("cmake was not found")

    # Each pin assertion, with the real code removed and a fake placed where
    # the real code would count. "bare" is the control: the fake as real code
    # must satisfy the audit, so the hidden forms fail only because CMake does
    # not run them.
    REAL_DECLARE = ("    FetchContent_Declare(\n"
                    "        vellum_gpu_runtime\n"
                    "        GIT_REPOSITORY https://github.com/Generous-Corp/vellum.git\n"
                    "        GIT_TAG ${PULP_GPU_RUNTIME_COMMIT}\n"
                    "        SOURCE_SUBDIR gpu-runtime\n"
                    "    )\n")
    REAL_CHECK = ("    if(NOT _pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)\n"
                  "        message(FATAL_ERROR\n"
                  "            \"Pulp: gpu-runtime at ${PULP_GPU_RUNTIME_COMMIT} is version \"\n"
                  "            \"${_pulp_gpu_runtime_version}, not the pinned ${PULP_GPU_RUNTIME_VERSION}\")\n"
                  "    endif()\n")
    VERSION_PROBES = ("fetched version above", "fetched version below")
    PIN_CASES = {
        "lock include": (
            'include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumLock.cmake")\n', "",
            "set(PULP_GPU_RUNTIME_PREFIX",
            'include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumLock.cmake")'),
        "declaration": (
            REAL_DECLARE, "", "    set(GPU_RUNTIME_SKIA_DIR \"${SKIA_DIR}\" CACHE",
            "FetchContent_Declare(vellum_gpu_runtime GIT_REPOSITORY "
            "https://github.com/Generous-Corp/vellum.git GIT_TAG ${PULP_GPU_RUNTIME_COMMIT} "
            "SOURCE_SUBDIR gpu-runtime)"),
        "version check": (
            REAL_CHECK, "", "endif()\n\nforeach(_pulp_gpu_runtime_target",
            "if(NOT _pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)\n"
            "message(FATAL_ERROR stop)\nendif()"),
        "prefix package": (
            "    pulp_find_gpu_runtime_package(${PULP_GPU_RUNTIME_VERSION} \"${PULP_GPU_RUNTIME_PREFIX}\"\n"
            "        _pulp_gpu_runtime_error)\n", "",
            "    if(_pulp_gpu_runtime_error)\n",
            'pulp_find_gpu_runtime_package(${PULP_GPU_RUNTIME_VERSION} "${PULP_GPU_RUNTIME_PREFIX}" '
            "_pulp_gpu_runtime_error)"),
    }

    @staticmethod
    def hidden_forms(fake: str) -> dict[str, str | None]:
        commented = "\n".join("# " + line for line in fake.splitlines())
        escaped = fake.replace('"', '\\"')
        return {
            "bare": None,
            "line comment": commented,
            "bracket comment": f"#[[\n{fake}\n]]",
            "bracket comment with equals": f"#[==[\n{fake}\n]==]",
            "quoted argument": f'set(_pulp_doc "\n{escaped}\n")',
            "bracket argument": f"set(_pulp_doc [=[\n{fake}\n]=])",
            "escaped references": fake.replace("${", "\\${"),
            "constant-false branch": f"if(FALSE)\n{fake}\nendif()",
            "else of a constant-true branch": f"if(TRUE)\nelse()\n{fake}\nendif()",
            "function body": f"function(_pulp_never_called)\n{fake}\nendfunction()",
            "after a constant-true return": f"if(TRUE)\nreturn()\nendif()\n{fake}",
        }

    def test_fake_pins_cmake_does_not_run_do_not_count(self) -> None:
        probes = {
            "lock include": ("source",),
            "declaration": ("source", "probe lock"),
            "version check": self.VERSION_PROBES,
            "prefix package": ("prefix", "prefix, probe lock"),
        }
        for assertion, (real, replacement, before, fake) in self.PIN_CASES.items():
            self.assertIn(real, self.original)
            removed = self.original.replace(real, replacement, 1)
            self.assertIn(before, removed)
            for form, hidden in self.hidden_forms(fake).items():
                if form == "escaped references" and "${" not in fake:
                    continue
                with self.subTest(assertion=assertion, form=form):
                    text = removed.replace(before, f"{hidden or fake}\n{before}", 1)
                    (self.root / self.GPU).write_text(text, encoding="utf-8")
                    if hidden is None:
                        self.assertEqual(self.problems(), [])
                    else:
                        self.assertTrue(self.problems(*probes[assertion]),
                                        "a hidden fake satisfied the audit")

    def test_a_literal_pin_equal_to_the_lock_fails(self) -> None:
        self.edit(self.GPU, "GIT_TAG ${PULP_GPU_RUNTIME_COMMIT}",
                  "GIT_TAG d361ea5b855707391798b7315183d99b6cbe69b6")
        self.assertFlags("GIT_TAG must be the lock's vellum.sha 0123456789abcdef", "probe lock")

    def test_a_literal_prefix_version_equal_to_the_lock_fails(self) -> None:
        self.edit(self.GPU, "pulp_find_gpu_runtime_package(${PULP_GPU_RUNTIME_VERSION}",
                  "pulp_find_gpu_runtime_package(0.2.0")
        self.assertFlags("find_package(VellumGpuRuntime 9.8.7 EXACT", "prefix, probe lock")

    def test_the_declaration_must_name_the_canonical_repository(self) -> None:
        for replacement in ("https://github.com/someone/vellum.git", self.URL + ".evil",
                            '"${PULP_ELSEWHERE}"', ""):
            with self.subTest(replacement=replacement):
                self.setUp()
                self.edit(self.GPU, f"GIT_REPOSITORY {self.URL}",
                          f"GIT_REPOSITORY {replacement}" if replacement else "")
                self.assertFlags("GIT_REPOSITORY must be exactly", "source")

    def test_every_alternate_source_option_is_rejected(self) -> None:
        for option in ("URL https://example.invalid/v.tgz", "URL_HASH SHA256=00",
                       "SOURCE_DIR /x", "DOWNLOAD_COMMAND true", "SVN_REPOSITORY x",
                       "SVN_REVISION 1", "HG_REPOSITORY x", "HG_TAG x", "CVS_REPOSITORY x",
                       "CVS_MODULE x", "PATCH_COMMAND true", "UPDATE_COMMAND true"):
            with self.subTest(option=option):
                self.setUp()
                self.edit(self.GPU, "SOURCE_SUBDIR gpu-runtime",
                          f"SOURCE_SUBDIR gpu-runtime\n        {option}")
                self.assertFlags(f"carries {option.split()[0]}", "source")

    def test_a_source_override_in_the_pin_file_fails(self) -> None:
        for override in ('set(FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME "/x")',
                         'set("FETCHCONTENT_FULLY_DISCONNECTED" ON)'):
            with self.subTest(override=override):
                self.setUp()
                self.edit(self.GPU, "    include(FetchContent)",
                          f"    include(FetchContent)\n    {override}")
                # In CI the source guard stops before the driver can record FetchContent.
                with mock.patch.dict(os.environ, {"CI": "", "GITHUB_ACTIONS": ""}):
                    self.assertFlags("source-override variable, and the pin file must not set it",
                                     "source")

    def test_tree_failure_skips_the_cmake_driver(self) -> None:
        self.edit(self.GPU, "    include(FetchContent)",
                  '    include(FetchContent)\n    set(FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME "/x")')
        with mock.patch.object(audit, "gpu_runtime_cmake_problems") as cmake:
            found = audit.gpu_runtime_pin_agreement(self.entry(), self.root)
        self.assertTrue(found)
        self.assertTrue(all(line.startswith("static tree scan: ") for line in found))
        cmake.assert_not_called()

    def test_an_include_the_driver_cannot_evaluate_fails(self) -> None:
        (self.root / "tools/cmake/Other.cmake").write_text("set(_x 1)\n", encoding="utf-8")
        self.edit(self.GPU, "    include(FetchContent)",
                  '    include(FetchContent)\n    include("${CMAKE_CURRENT_LIST_DIR}/Other.cmake")')
        self.assertFlags("which the audit cannot evaluate", "source")

    def test_the_lock_include_must_be_the_real_reader(self) -> None:
        (self.root / "tools/other").mkdir(parents=True)
        (self.root / "tools/other/PulpVellumLock.cmake").write_text(
            (ROOT / self.LOCK).read_text(encoding="utf-8"), encoding="utf-8")
        self.edit(self.GPU, 'include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumLock.cmake")',
                  'include("${CMAKE_CURRENT_LIST_DIR}/../other/PulpVellumLock.cmake")')
        self.assertFails("source")

    def test_the_version_check_must_compare_the_fetched_version_with_the_pin(self) -> None:
        check = "if(NOT _pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)"
        for new in ("if(NOT PULP_GPU_RUNTIME_VERSION STREQUAL PULP_GPU_RUNTIME_VERSION)",
                    "if(NOT _pulp_gpu_runtime_version STREQUAL _pulp_gpu_runtime_version)",
                    'if(NOT _pulp_gpu_runtime_version STREQUAL "PULP_GPU_RUNTIME_VERSION")',
                    "if(NOT _pulp_gpu_runtime_version VERSION_LESS PULP_GPU_RUNTIME_VERSION)",
                    "if(_pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)",
                    "if(FALSE)",
                    'set(_pulp_gpu_runtime_version "${PULP_GPU_RUNTIME_VERSION}")\n    ' + check):
            with self.subTest(new=new):
                self.setUp()
                self.edit(self.GPU, check, new)
                self.assertFlags("does not stop configure with FATAL_ERROR when, and only when",
                                 *self.VERSION_PROBES)

    def test_the_version_check_must_stop_configure_unconditionally(self) -> None:
        self.edit(self.GPU, "        message(FATAL_ERROR\n            \"Pulp: gpu-runtime at",
                  "        if(PULP_NEVER_SET)\n        message(FATAL_ERROR\n            "
                  "\"Pulp: gpu-runtime at")
        self.edit(self.GPU, "not the pinned ${PULP_GPU_RUNTIME_VERSION}\")",
                  "not the pinned ${PULP_GPU_RUNTIME_VERSION}\")\n        endif()")
        self.assertFlags("does not stop configure with FATAL_ERROR when, and only when",
                         *self.VERSION_PROBES)

    def test_an_indirect_write_of_the_pin_fails(self) -> None:
        indirect = ('set(_suffix "")\nset(PULP_GPU_RUNTIME_COMMIT${_suffix} '
                    '"d361ea5b855707391798b7315183d99b6cbe69b6")\n')
        for rel, after in ((self.GPU, 'include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumLock.cmake")\n'),
                           (self.LOCK, "unset(_pulp_vellum_lock)\n")):
            with self.subTest(rel=rel):
                self.setUp()
                self.edit(rel, after, after + indirect)
                self.assertFlags("GIT_TAG must be the lock's vellum.sha 0123456789abcdef", "probe lock")

    def test_a_return_before_the_version_fatal_fails(self) -> None:
        self.edit(self.GPU, "        message(FATAL_ERROR\n            \"Pulp: gpu-runtime at",
                  "        return()\n        message(FATAL_ERROR\n            \"Pulp: gpu-runtime at")
        self.assertFlags("does not stop configure with FATAL_ERROR when, and only when",
                         *self.VERSION_PROBES)

    def test_a_redefined_recorded_command_fails(self) -> None:
        fake_version = ("macro(get_directory_property output)\n"
                        "    set(${output} 0.2.0)\nendmacro()\n")
        for label, code in (
                ("macro", fake_version),
                ("cmake_language(EVAL)",
                 'cmake_language(EVAL CODE "macro(get_directory_property output)\n'
                 '    set(\\${output} 0.2.0)\nendmacro()")\n'),
                ("FetchContent_Declare",
                 'cmake_language(EVAL CODE "function(FetchContent_Declare)\nendfunction()")\n'),
                ("find_package",
                 'cmake_language(EVAL CODE "function(find_package)\n'
                 '    set(VellumGpuRuntime_FOUND TRUE PARENT_SCOPE)\nendfunction()")\n')):
            with self.subTest(label=label):
                self.setUp()
                self.edit(self.GPU, "    include(FetchContent)\n", "    include(FetchContent)\n" + code)
                self.edit(self.GPU, "if(PULP_GPU_RUNTIME_PREFIX)\n", code + "if(PULP_GPU_RUNTIME_PREFIX)\n")
                if label == "find_package":
                    self.assertFails("prefix")
                elif label == "FetchContent_Declare":
                    self.assertFails("source")
                else:
                    self.assertFails(*self.VERSION_PROBES)

    def test_the_lock_reader_must_derive_the_pin_from_the_lock(self) -> None:
        for old, new in (
                ('set(PULP_GPU_RUNTIME_COMMIT "${PULP_VELLUM_sha}")',
                 'set(PULP_GPU_RUNTIME_COMMIT "d361ea5b855707391798b7315183d99b6cbe69b6")'),
                ('set(PULP_GPU_RUNTIME_VERSION "${PULP_VELLUM_tag}")',
                 'set(PULP_GPU_RUNTIME_VERSION "v0.2.0")'),
                ('file(READ "${PULP_VELLUM_LOCK_FILE}" _pulp_vellum_lock)',
                 'file(READ "${CMAKE_CURRENT_LIST_DIR}/../../pulp.lock" _pulp_vellum_lock)'),
                ('set(PULP_VELLUM_${_field} "${_value}")',
                 'set(PULP_VELLUM_${_field} "${_value}")\n    if(_field STREQUAL "sha")\n'
                 '        set(PULP_VELLUM_sha d361ea5b855707391798b7315183d99b6cbe69b6)\n    endif()')):
            with self.subTest(new=new):
                self.setUp()
                self.edit(self.LOCK, old, new)
                self.assertFails("probe lock", "prefix, probe lock")

    def test_reading_another_lock_fails(self) -> None:
        import json
        other = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        other["vellum"]["sha"] = "f" * 40
        (self.root / "other.lock").write_text(json.dumps(other), encoding="utf-8")
        self.edit(self.LOCK, '"${CMAKE_CURRENT_LIST_DIR}/../../pulp.lock"',
                  '"${CMAKE_CURRENT_LIST_DIR}/../../other.lock"')
        self.assertFlags("read the pin from", "source")

    def test_the_lock_reader_refuses_a_tag_pulp_lock_py_refuses(self) -> None:
        import json
        for tag in ("0.2.0", "v0.2", "v0.2.0-rc1", "release-1"):
            with self.subTest(tag=tag):
                lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
                lock["vellum"]["tag"] = tag
                path = self.root / "bad.lock"
                path.write_text(json.dumps(lock), encoding="utf-8")
                self.assertTrue(audit.validate_pulp_lock(lock))
                run = audit.run_gpu_runtime_driver(self.root, self.GPU, "0.2.0", lock_file=path)
                self.assertEqual(run.calls[-1][0], "message", run.output)
                self.assertIn("vellum.tag is not a release tag", run.calls[-1][1][1])
                self.assertEqual(run.named("FetchContent_Declare"), [])
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        path.write_text(json.dumps(lock), encoding="utf-8")
        run = audit.run_gpu_runtime_driver(self.root, self.GPU, "0.2.0", lock_file=path)
        self.assertTrue(run.named("FetchContent_Declare"), run.output)

    def test_the_prefix_checks_must_use_the_lock(self) -> None:
        for old, new, fragment in (
                ('pulp_check_gpu_runtime_record("${PULP_GPU_RUNTIME_PREFIX}" "${PULP_GPU_RUNTIME_COMMIT}")',
                 'pulp_check_gpu_runtime_record("${PULP_GPU_RUNTIME_PREFIX}" "x")', "prefix record"),
                ('"${PULP_GPU_RUNTIME_ARCHIVE}" "${PULP_VELLUM_gpu_runtime_digest}")',
                 '"${PULP_GPU_RUNTIME_ARCHIVE}" "' + "f0ed5c873c9513725044cbca30d3604fbcb6f6dfdca99ee588dca1050b3d857c" + '")',
                 "prefix archive")):
            with self.subTest(fragment=fragment):
                self.setUp()
                self.edit(self.GPU, old, new)
                self.assertFlags(fragment, "prefix", "prefix, probe lock")

    def test_only_the_lock_keyed_shared_registration_is_accepted(self) -> None:
        reg = "pulp_register_fetchcontent_source(vellum_gpu_runtime REF ${PULP_GPU_RUNTIME_COMMIT})"
        for new, fragment in (
                ("pulp_register_fetchcontent_source(vellum_gpu_runtime DIR x REF ${PULP_GPU_RUNTIME_COMMIT})",
                 "registers a FetchContent source for vellum_gpu_runtime"),
                ("pulp_register_fetchcontent_source(vellum_gpu_runtime REF main)",
                 "registers a FetchContent source for vellum_gpu_runtime")):
            with self.subTest(new=new):
                self.setUp()
                self.edit(self.GPU, reg, new)
                self.assertFlags(fragment)

    CALL = ('pulp_check_shared_gpu_runtime_source(\n'
            '        "${FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME}" "${PULP_GPU_RUNTIME_COMMIT}"\n'
            '        "${PULP_FETCHCONTENT_SOURCE_IS_SHARED_VELLUM_GPU_RUNTIME}")')
    REFUSAL = "must stop configure with a FATAL_ERROR naming the lock's commit"

    def test_a_stale_shared_source_must_stop_configure(self) -> None:
        # Each of these leaves the check text in place but dead, or gone.
        for label, rel, old, new in (
                ("call removed", self.GPU, self.CALL, ""),
                ("call under if(FALSE)", self.GPU, self.CALL, "if(FALSE)\n" + self.CALL + "\nendif()"),
                ("wrong commit", self.GPU, '"${PULP_GPU_RUNTIME_COMMIT}"\n        "${PULP_FETCHCONTENT_SOURCE_IS_SHARED',
                 '"0123456789abcdef0123456789abcdef01234567"\n        "${PULP_FETCHCONTENT_SOURCE_IS_SHARED'),
                ("marker argument dropped", self.GPU,
                 '"${PULP_FETCHCONTENT_SOURCE_IS_SHARED_VELLUM_GPU_RUNTIME}")', '"OFF")'),
                ("body emptied", self.RECORD,
                 "function(pulp_check_shared_gpu_runtime_source dir commit is_shared)",
                 "function(pulp_check_shared_gpu_runtime_source dir commit is_shared)\n    return()")):
            with self.subTest(label=label):
                self.setUp()
                self.edit(rel, old, new)
                if label == "wrong commit":
                    self.assertFlags("clean pinned checkout", "pinned shared source")
                else:
                    self.assertFlags(self.REFUSAL, "stale shared source",
                                     "stale shared source, probe lock")

    def test_an_untracked_file_in_a_shared_source_must_stop_configure(self) -> None:
        # The dirty fixture carries a gpu-runtime/cmake/renderer-lock.json git does
        # not track. The status check and the on-disk file-set check each refuse it;
        # with both gone it is accepted, and the audit must see that.
        self.edit(self.RECORD, 'if(NOT _result EQUAL 0 OR NOT _status STREQUAL "")', "if(FALSE)")
        self.edit(self.RECORD, 'if(NOT _disk STREQUAL "${_tree_paths}")', "if(FALSE)")
        self.assertFlags("dirty shared source) must stop configure with a FATAL_ERROR", "dirty shared source")

    def test_a_nonfatal_refusal_is_not_a_refusal(self) -> None:
        # SEND_ERROR lets a real configure go on to FetchContent with the stale source.
        path = self.root / self.RECORD
        path.write_text(path.read_text(encoding="utf-8").replace("message(FATAL_ERROR",
                                                                  "message(SEND_ERROR"),
                        encoding="utf-8")
        self.assertFlags("stale shared source) must stop configure with a FATAL_ERROR", "stale shared source")

    def test_a_clean_pinned_shared_source_must_be_selected(self) -> None:
        # A registration that selects nothing (or a missing helper file) leaves the
        # pinned checkout in the cache unused; the production selector must pick it.
        path = self.root / self.HELPERS
        text = path.read_text(encoding="utf-8")
        path.write_text(text.replace("function(pulp_register_fetchcontent_source name)",
                                     "function(pulp_register_fetchcontent_source name)\n    return()", 1),
                        encoding="utf-8")
        self.assertFlags("must build gpu-runtime from the clean pinned checkout", "pinned shared source")

    def test_missing_or_emptied_helpers_fail(self) -> None:
        for text in (None, ""):
            with self.subTest(text=text):
                self.setUp()
                path = self.root / self.HELPERS
                if text is None:
                    path.unlink()
                else:
                    path.write_text(text, encoding="utf-8")
                self.assertFlags("must define pulp_register_fetchcontent_source() exactly once")
                if text is None:
                    self.assertFlags("PulpFetchContent.cmake static scan: file not found in the tree")

    def test_the_audit_ignores_the_developers_environment(self) -> None:
        env = {"PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME": "/elsewhere",
               "PULP_SHARED_FETCHCONTENT_SOURCE_DIR": "/elsewhere",
               "GIT_DIR": "/nonexistent", "GIT_WORK_TREE": "/nonexistent",
               "GIT_INDEX_FILE": "/nonexistent/index"}
        # The audit builds its git fixtures once per process; build them here, under
        # this environment, so a GIT_DIR left in place would break them.
        with mock.patch.dict(os.environ, env), mock.patch.dict(audit._FIXTURES, clear=True):
            self.assertEqual(self.problems(), [])

    def test_a_second_empty_definition_of_the_check_fails(self) -> None:
        path = self.root / self.RECORD
        path.write_text(path.read_text(encoding="utf-8")
                        + "\nfunction(pulp_check_shared_gpu_runtime_source)\nendfunction()\n",
                        encoding="utf-8")
        self.assertFlags("defines pulp_check_shared_gpu_runtime_source()")
        self.assertFlags(self.REFUSAL, "stale shared source", "stale shared source, probe lock")

    def test_the_relied_helpers_cannot_be_defined_elsewhere(self) -> None:
        other = self.root / "tools/cmake/Other.cmake"
        for name in ("pulp_check_shared_gpu_runtime_source", "pulp_register_fetchcontent_source",
                     "pulp_materialize_mutable_fetchcontent_source",
                     "pulp_default_fetchcontent_cache_root"):
            for keyword, end in (("function", "endfunction"), ("macro", "endmacro")):
                with self.subTest(name=name, keyword=keyword):
                    other.write_text(f"{keyword}({name})\n{end}()\n", encoding="utf-8")
                    self.assertFlags(f"defines {name}()")

    def test_the_pin_and_record_files_cannot_detect_the_audit_driver(self) -> None:
        # Every file the driver evaluates, the lock reader and helper includes too.
        for rel in audit.GPU_RUNTIME_EVALUATED_FILES:
            for probe in ("if(CMAKE_SCRIPT_MODE_FILE)\nendif()",
                          "if(NOT COMMAND _message)\nendif()",
                          "if(COMMAND ${_c})\nendif()",
                          "get_cmake_property(_c COMMANDS)",
                          "if(NOT DEFINED CMAKE_ARGC)\nendif()",
                          'if("${CMAKE_ARGV0}")\nendif()',
                          "get_property(_r GLOBAL PROPERTY CMAKE_ROLE)",
                          'cmake_language(EVAL CODE "if(COMMAND _include)\\nendif()")',
                          'set(_pulp_tell "PULP_DRI")\nstring(APPEND _pulp_tell "VER_ROOT")\n'
                          "if(NOT DEFINED ${_pulp_tell})\nendif()",
                          'set(_pulp_tell "PULP_DRI")\nstring(APPEND _pulp_tell "VER_ROOT")\n'
                          'if("${${_pulp_tell}}")\nendif()',
                          'set(_pulp_a "_pulp_dri")\nset(_pulp_b "ver_module")\n'
                          "if(NOT DEFINED ${_pulp_a}${_pulp_b})\nendif()",
                          "if(NOT DEFINED ENV{PULP_SHARED_FETCHCONTENT_SOURCE_DIR})\nendif()",
                          "get_cmake_property(_c CACHE_VARIABLES)",
                          "get_cmake_property(_c VARIABLES)",
                          "get_directory_property(_c VARIABLES)",
                          'if(DEFINED PULP_DRIVER_SHARED_SOURCE)\nendif()',
                          'if("${PULP_DRIVER_ROOT}")\nendif()'):
                if rel == self.HELPERS and "PULP_SHARED_FETCHCONTENT_SOURCE_DIR" in probe:
                    continue  # the cache-root resolver lives there and reads it
                with self.subTest(rel=rel, probe=probe):
                    self.setUp()
                    path = self.root / rel
                    path.write_text(path.read_text(encoding="utf-8") + "\n" + probe + "\n",
                                    encoding="utf-8")
                    self.assertTreeFlags("lets the file behave differently under the audit's driver")

    def test_the_environment_override_and_markers_are_protected(self) -> None:
        other = self.root / "tools/cmake/Other.cmake"
        for text in ("set(ENV{PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME} /x)",
                     "set(PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME /x)",
                     "set(PULP_FETCHCONTENT_SOURCE_IS_SHARED_VELLUM_GPU_RUNTIME ON CACHE INTERNAL \"\")",
                     "set(PULP_FETCHCONTENT_SHARED_SELECTED_PATH_VELLUM_GPU_RUNTIME /x)"):
            with self.subTest(text=text):
                other.write_text(text + "\n", encoding="utf-8")
                self.assertTreeFlags("writes the environment variable" if "ENV{" in text else "sets ")

    OVERRIDE_ENV = "PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME"
    UNRESOLVED_ENV = "writes an environment variable whose name the audit cannot resolve"
    COMPUTED_ENV = f"writes the environment variable {OVERRIDE_ENV} with"

    def test_every_computed_environment_write_fails_closed(self) -> None:
        # An environment write is never a function's out-parameter: a name the
        # audit cannot resolve may be the gpu-runtime source override.
        other = self.root / "tools/cmake/Other.cmake"
        nine = "".join(f"set(_pulp_env_name A{i})\n" for i in range(8))
        out_param = "function(f out)\n  set(${out} /x PARENT_SCOPE)\nendfunction()\n"
        for label, text, fragment in (
                ("wholly unresolved", "set(ENV{${_pulp_env_name}} /x)", self.UNRESOLVED_ENV),
                ("unset, wholly unresolved", "unset(ENV{${_pulp_env_name}})", self.UNRESOLVED_ENV),
                ("PARENT_SCOPE does not scope the environment",
                 "set(ENV{${_pulp_env_name}} /x PARENT_SCOPE)", self.UNRESOLVED_ENV),
                ("resolved", f"set(_pulp_env_name {self.OVERRIDE_ENV})\nset(ENV{{${{_pulp_env_name}}}} /x)", self.COMPUTED_ENV),
                ("resolved, PARENT_SCOPE",
                 f"set(_pulp_env_name {self.OVERRIDE_ENV})\nset(ENV{{${{_pulp_env_name}}}} /x PARENT_SCOPE)", self.COMPUTED_ENV),
                ("literal prefix", "set(ENV{PULP_FETCHCONTENT_SOURCE_DIR_${_suffix}} /x)",
                 self.COMPUTED_ENV),
                ("ENV kind carried by a variable", 'set(_d "ENV{${_m}}")\nset(${_d} /x)',
                 "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("ENV spelled by a variable",
                 f"set(_pulp_env_e ENV)\nset(${{_pulp_env_e}}{{{self.OVERRIDE_ENV}}} /x)",
                 "Other.cmake:2 " + self.COMPUTED_ENV),
                ("E spelled by a variable",
                 f"set(_pulp_env_e E)\nset(${{_pulp_env_e}}NV{{{self.OVERRIDE_ENV}}} /x)",
                 "Other.cmake:2 " + self.COMPUTED_ENV),
                ("ENV spelled by a variable, passed to a macro's out-parameter",
                 "macro(_w out)\n  set(${out} /x)\nendmacro()\nset(_pulp_env_k ENV)\n"
                 f"_w(${{_pulp_env_k}}{{{self.OVERRIDE_ENV}}})", "Other.cmake:5 " + self.COMPUTED_ENV),
                ("ENV from a foreach variable",
                 f"foreach(_pulp_env_e IN ITEMS ENV)\n  set(${{_pulp_env_e}}{{{self.OVERRIDE_ENV}}} /x)\n"
                 "endforeach()", "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("ENV from list(GET)",
                 "set(_pulp_env_l ENV X)\nlist(GET _pulp_env_l 0 _pulp_env_e)\n"
                 f"set(${{_pulp_env_e}}{{{self.OVERRIDE_ENV}}} /x)", "Other.cmake:3 " + self.UNRESOLVED_ENV),
                ("ENV and the name from function arguments",
                 "function(_w a b c)\n  set(${a}{${b}_${c}} /x)\nendfunction()",
                 "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("the brace from a foreach variable",
                 f'foreach(_pulp_env_b IN ITEMS "{{")\n  set(ENV${{_pulp_env_b}}{self.OVERRIDE_ENV}}} /x)\n'
                 "endforeach()", "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("the brace from list(GET)",
                 'set(_pulp_env_l "{" x)\nlist(GET _pulp_env_l 0 _pulp_env_b)\n'
                 f"set(ENV${{_pulp_env_b}}{self.OVERRIDE_ENV}}} /x)", "Other.cmake:3 " + self.UNRESOLVED_ENV),
                ("the CI names with the brace from a variable",
                 'foreach(_pulp_env_b IN ITEMS "{")\n  set(ENV${_pulp_env_b}CI} 0)\nendforeach()',
                 "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("NV{ from a variable",
                 f"function(_w n)\n  set(E${{n}}{self.OVERRIDE_ENV}}} /x)\nendfunction()",
                 "Other.cmake:2 " + self.UNRESOLVED_ENV),
                ("the CI refusal turned off", "set(ENV{CI} 0)",
                 "writes the environment variable CI with"),
                ("the GitHub Actions refusal turned off", "set(ENV{GITHUB_ACTIONS} false)",
                 "writes the environment variable GITHUB_ACTIONS with"),
                ("ENV passed to an out-parameter", out_param + 'f("ENV{${_m}}")', self.UNRESOLVED_ENV),
                ("ENV with a prefix passed to an out-parameter",
                 out_param + 'f("ENV{PULP_FETCHCONTENT_${_m}}")', self.COMPUTED_ENV),
                ("more literals than the audit enumerates",
                 nine + f"set(_pulp_env_name {self.OVERRIDE_ENV})\nset(ENV{{${{_pulp_env_name}}}} /x)", self.UNRESOLVED_ENV),
                ("a literal rewritten by string()",
                 'set(_pulp_env_name SAFE)\nstring(TOUPPER "${_lower}" _pulp_env_name)\nset(ENV{${_pulp_env_name}} /x)',
                 self.UNRESOLVED_ENV),
                ("a literal rewritten in cmake_language(EVAL)",
                 'set(_pulp_env_name SAFE)\ncmake_language(EVAL CODE "string(TOUPPER \\"${_lower}\\" _pulp_env_name)")\n'
                 'set(ENV{${_pulp_env_name}} /x)', self.UNRESOLVED_ENV),
                ("a foreach variable", "set(_pulp_env_name SAFE)\nforeach(_pulp_env_name IN LISTS _names)\n"
                 "  set(ENV{${_pulp_env_name}} /x)\nendforeach()", self.UNRESOLVED_ENV),
                ("a function parameter", "set(_pulp_env_name SAFE)\nfunction(g _pulp_env_name)\n  set(ENV{${_pulp_env_name}} /x)\n"
                 "endfunction()", self.UNRESOLVED_ENV),
                ("a cmake_parse_arguments() result",
                 'function(g)\n  set(A_N SAFE)\n  cmake_parse_arguments(A "" "N" "" ${ARGN})\n'
                 "  set(ENV{${A_N}} /x)\nendfunction()", self.UNRESOLVED_ENV),
                ("a function argument", "function(g)\n  set(ENV{${ARGV0}} /x)\nendfunction()",
                 self.UNRESOLVED_ENV),
                ("a name built in pieces",
                 f'set(_d "ENV{{")\nstring(APPEND _d "{self.OVERRIDE_ENV}}}")\nset(${{_d}} /x)',
                 "Other.cmake:3 " + self.UNRESOLVED_ENV)):
            with self.subTest(label=label):
                other.write_text(text + "\n", encoding="utf-8")
                self.assertTreeFlags(fragment)
        # A literal rewritten in another file: include() runs in the includer's scope.
        other.write_text("set(_pulp_env_name SAFE)\nset(ENV{${_pulp_env_name}} /x)\n", encoding="utf-8")
        (self.root / "tools/cmake/Other2.cmake").write_text('string(TOUPPER "${_lower}" _pulp_env_name)\n',
                                                            encoding="utf-8")
        self.assertTreeFlags(self.UNRESOLVED_ENV)

    def test_environment_writes_the_audit_can_resolve_stay_clean(self) -> None:
        # PulpCatchAddTests.cmake's shape, environment reads and a generated script.
        other = self.root / "tools/cmake/Other.cmake"
        for text in ("set(_pulp_env_name PATH)\nset(ENV{${_pulp_env_name}} /x)",
                     "if(WIN32)\n  set(_pulp_env_name PATH)\nelse()\n  set(_pulp_env_name LD_LIBRARY_PATH)\nendif()\n"
                     "set(ENV{${_pulp_env_name}} /x PARENT_SCOPE)",
                     'if(DEFINED ENV{${_m}})\nendif()\nset(_v "$ENV{${_m}}")\n'
                     'cmake_path(CONVERT "$ENV{${_m}}" TO_NATIVE_PATH_LIST _p)',
                     'file(WRITE x.cmake "set(ENV{PULP_TEST_OFFSCREEN} 1)")'):
            with self.subTest(text=text):
                other.write_text(text + "\n", encoding="utf-8")
                self.assertEqual(audit.gpu_runtime_tree_problems(self.root), [])

    def test_a_variable_destination_past_the_enumeration_limit_fails_closed(self) -> None:
        # The ninth literal used to be dropped; the protected one sorts last.
        other = self.root / "tools/cmake/Other.cmake"
        other.write_text("".join(f"set(_pulp_env_name A{i})\n" for i in range(8))
                         + "set(_pulp_env_name PULP_VELLUM_LOCK_FILE)\nset(${_pulp_env_name} /x)\n", encoding="utf-8")
        self.assertTreeFlags("too computed for the audit to enumerate")

    def test_a_file_that_checks_only_outside_a_configure_fails(self) -> None:
        # Script mode and a project differ in what they define. The driver runs
        # in a configure, so code that checks only outside one is seen not
        # checking. Each check the pin file makes is covered.
        record = '    pulp_check_gpu_runtime_record("${PULP_GPU_RUNTIME_PREFIX}" "${PULP_GPU_RUNTIME_COMMIT}")'
        version = "    if(NOT _pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)"
        for label, old, new, fragment, probes in (
                ("prefix record", record, f"if(NOT PROJECT_NAME)\n{record}\nendif()",
                 "(prefix) must check the prefix record", ("prefix",)),
                ("version check", version,
                 "    if(NOT PROJECT_NAME AND NOT _pulp_gpu_runtime_version STREQUAL "
                 "PULP_GPU_RUNTIME_VERSION)",
                 "does not stop configure with FATAL_ERROR when, and only when",
                 self.VERSION_PROBES)):
            with self.subTest(label=label):
                self.setUp()
                self.edit(self.GPU, old, new)
                self.assertFlags(fragment, *probes)
        self.assertEqual(audit.run_gpu_runtime_driver(self.root, self.GPU, "0.2.0").calls[-1][0]
                         in ("message", "end"), True)

    def test_a_file_that_selects_differently_in_a_configure_fails(self) -> None:
        # The same for the shared-cache selection.
        check = "function(pulp_check_shared_gpu_runtime_source dir commit is_shared)"
        register = "function(pulp_register_fetchcontent_source name)"
        for tell in ("PROJECT_NAME", "CMAKE_GENERATOR"):
            for label, rel, old, new, fragment, probe in (
                    ("the check returns early", self.RECORD, check,
                     f"{check}\n    if({tell})\n        return()\n    endif()",
                     "stale shared source) must stop configure with a FATAL_ERROR",
                     "stale shared source"),
                    ("the check is not called", self.GPU, self.CALL,
                     f"if(NOT {tell})\n{self.CALL}\nendif()",
                     "stale shared source) must stop configure with a FATAL_ERROR",
                     "stale shared source"),
                    ("the registration selects nothing", self.HELPERS, register,
                     f"{register}\n    if({tell})\n        return()\n    endif()",
                     "pinned shared source) must build gpu-runtime from the clean "
                     "pinned checkout", "pinned shared source")):
                with self.subTest(tell=tell, label=label):
                    self.setUp()
                    self.edit(rel, old, new)
                    self.assertFlags(fragment, probe)

    def test_the_driver_leaves_no_input_in_the_cache(self) -> None:
        probe = "tools/cmake/Probe.cmake"
        (self.root / probe).write_text(
            'get_cmake_property(_c CACHE_VARIABLES)\nget_cmake_property(_v VARIABLES)\n'
            'message(FATAL_ERROR "${_c};${_v}")\n', encoding="utf-8")
        run = audit.run_gpu_runtime_driver(self.root, probe, "0.2.0")
        stop = run.calls[-1]
        self.assertEqual(stop[0], "message", run.output)
        self.assertNotIn("PULP_DRIVER_", "".join(stop[1]))

    def test_the_driver_leaves_the_binary_directory_alone(self) -> None:
        probe = "tools/cmake/Probe.cmake"
        (self.root / probe).write_text(
            'message(FATAL_ERROR "${CMAKE_BINARY_DIR}|${PROJECT_BINARY_DIR}")\n', encoding="utf-8")
        stop = audit.run_gpu_runtime_driver(self.root, probe, "0.2.0").calls[-1]
        binary, project = "".join(stop[1][1:]).split("|")
        self.assertEqual(binary, project)

    def test_the_developers_cmake_environment_does_not_reach_the_probe(self) -> None:
        env = {"CMAKE_GENERATOR": "Ninja-Does-Not-Exist", "CMAKE_TOOLCHAIN_FILE": "/nonexistent.cmake",
               "CMAKE_MAKE_PROGRAM": "/nonexistent"}
        with mock.patch.dict(os.environ, env):
            self.assertEqual(self.problems(), [])

    def test_an_include_the_helpers_make_that_the_audit_does_not_model_fails(self) -> None:
        (self.root / "tools/cmake/Other.cmake").write_text("set(_x 1)\n", encoding="utf-8")
        for include in ('include("${CMAKE_CURRENT_LIST_DIR}/Other.cmake")', "include(Other)",
                        'include("${CMAKE_CURRENT_LIST_DIR}/PulpWgpuNative.cmake" OPTIONAL)'):
            for rel in (self.HELPERS, "tools/cmake/PulpWgpuNative.cmake"):
                with self.subTest(include=include, rel=rel):
                    self.setUp()
                    (self.root / "tools/cmake/Other.cmake").write_text("set(_x 1)\n",
                                                                     encoding="utf-8")
                    path = self.root / rel
                    path.write_text(path.read_text(encoding="utf-8") + "\n" + include + "\n",
                                    encoding="utf-8")
                    self.assertFlags("which the audit does not model", "source")

    def test_a_missing_helper_include_fails(self) -> None:
        (self.root / "tools/cmake/PulpWgpuNative.cmake").unlink()
        self.assertFlags("PulpWgpuNative.cmake, which is missing", "source")

    def test_what_the_helpers_include_is_evaluated(self) -> None:
        # A skipped include would leave this unseen: the pinned checkout would
        # still be selected.
        path = self.root / "tools/cmake/PulpWgpuNative.cmake"
        path.write_text(path.read_text(encoding="utf-8")
                        + "\nset(PULP_USE_SHARED_FETCHCONTENT_SOURCES OFF)\n", encoding="utf-8")
        self.assertFlags("must build gpu-runtime from the clean pinned checkout", "pinned shared source")

    def test_the_copied_tree_holds_every_file_the_driver_evaluates(self) -> None:
        # The real tree's evaluation: the pin file, the helper entry and every
        # file either includes are exactly GPU_RUNTIME_EVALUATED_FILES, which
        # setUp copies.
        run = audit.run_gpu_runtime_driver(ROOT, self.GPU, "0.2.0")
        self.assertTrue(run.stopped, run.output)
        included = {Path(args[0]).resolve().relative_to(ROOT.resolve()).as_posix()
                    for name in ("include", "helper_include") for _, args in run.named(name)
                    if len(args) == 1 and Path(args[0]).is_absolute()}
        self.assertEqual(included | {self.GPU, audit.GPU_RUNTIME_HELPER_ENTRY},
                         set(audit.GPU_RUNTIME_EVALUATED_FILES))
        self.assertTrue(run.named("helper_include"), run.calls)
        for rel in audit.GPU_RUNTIME_EVALUATED_FILES:
            self.assertTrue((self.root / rel).is_file(), rel)

    def test_source_overrides_elsewhere_in_the_tree_fail(self) -> None:
        other = self.root / "tools/cmake/Other.cmake"
        for override, fragment in (
                ("set(FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME /x)", "sets FETCHCONTENT_SOURCE_DIR"),
                ('set("FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME" /x CACHE PATH "")',
                 "sets FETCHCONTENT_SOURCE_DIR"),
                ("set([[FETCHCONTENT_FULLY_DISCONNECTED]] ON)", "sets FETCHCONTENT_FULLY_DISCONNECTED"),
                ('set(PULP_VELLUM_LOCK_FILE "/tmp/other.lock" CACHE FILEPATH "" FORCE)',
                 "sets PULP_VELLUM_LOCK_FILE"),
                ('set([==[PULP_VELLUM_LOCK_FILE]==] "/tmp/other.lock")', "sets PULP_VELLUM_LOCK_FILE"),
                ("pulp_register_fetchcontent_source(vellum_gpu_runtime DIR x REF y)",
                 "registers a FetchContent source for vellum_gpu_runtime"),
                ("cmake_language(SET_DEPENDENCY_PROVIDER p SUPPORTED_METHODS "
                 "FETCHCONTENT_MAKEAVAILABLE_SERIAL)", "sets a dependency provider"),
                ("macro(FetchContent_Declare)\nendmacro()", "redefines FetchContent_Declare()")):
            with self.subTest(override=override):
                other.write_text(override + "\n", encoding="utf-8")
                self.assertFlags(fragment)
        other.write_text("pulp_register_fetchcontent_source(Catch2 DIR catch2 REF v3)\n"
                         'set(_doc "set(FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME /x)")\n'
                         "# set(PULP_VELLUM_LOCK_FILE /x)\n", encoding="utf-8")
        self.assertEqual(self.problems(), [])

    def test_the_pin_source_must_be_the_canonical_in_tree_file(self) -> None:
        for source in ("tools/cmake/Other.cmake", "/abs/PulpGpuRuntime.cmake",
                       "../PulpGpuRuntime.cmake", "tools/cmake/../cmake/PulpGpuRuntime.cmake"):
            with self.subTest(source=source):
                entry = self.entry()
                entry[0]["source_files"] = [source]
                found = audit.gpu_runtime_pin_agreement(entry, self.root)
                self.assertTrue(any("must be exactly" in problem for problem in found), found)

    def test_expanded_and_eval_writes_elsewhere_in_the_tree_fail(self) -> None:
        other = self.root / "tools/cmake/Other.cmake"
        for text, fragment in (
                ("set(_name PULP_VELLUM_LOCK_FILE)\nset(${_name} /other.lock)", "sets PULP_VELLUM_LOCK_FILE"),
                ("set(_name PULP_VELLUM_LOCK_${_s})\nset(${_name} /other.lock)", "named by an expansion"),
                ("set(_a PULP_VELLUM)\nset(_b LOCK_FILE)\nset(${_a}_${_b} /x)", "named by an expansion"),
                ("string(CONCAT _n PULP_VELLUM _LOCK_FILE)\nset(${_n} /x)", "named by an expansion"),
                ("set(PULP_VELLUM_${_s} /other.lock CACHE FILEPATH \"\" FORCE)", "named by an expansion"),
                ("set(FETCHCONTENT_SOURCE_DIR_${_u} /x)", "named by an expansion"),
                ('cmake_language(EVAL CODE "set(PULP_VELLUM_LOCK_FILE /x)")', "sets PULP_VELLUM_LOCK_FILE"),
                ('cmake_language(EVAL CODE "set(${_n} /x")', "cannot parse"),
                ("cmake_language(CALL ${_c} PULP_VELLUM_LOCK_FILE /x)", "names its command by an expansion"),
                ("cmake_language(EVAL ${_code})", "not in the form"),
                ("cmake_language(CALL set PULP_VELLUM_LOCK_FILE /x)", "sets PULP_VELLUM_LOCK_FILE")):
            with self.subTest(text=text):
                other.write_text(text + "\n", encoding="utf-8")
                self.assertFlags(fragment)
        # Negative controls: PARENT_SCOPE out-parameters, deferred calls and
        # expansions that cannot be a protected name stay clean.
        other.write_text("function(f out)\n  set(${out} 1 PARENT_SCOPE)\nendfunction()\n"
                         "set(FETCHCONTENT_SOURCE_DIR_${_u} /x PARENT_SCOPE)\n"
                         "set(OTHER_${_u} 1)\ncmake_language(DEFER CALL message hi)\n",
                         encoding="utf-8")
        self.assertEqual(self.problems(), [])

    def test_unparseable_cmake_elsewhere_fails_closed(self) -> None:
        (self.root / "tools/cmake/Other.cmake").write_text('set(x "unterminated)\n', encoding="utf-8")
        self.assertFlags("cannot parse")

    def test_a_cmake_without_the_fetch_declaration_fails(self) -> None:
        (self.root / self.GPU).write_text("# no pin\n", encoding="utf-8")
        self.assertTrue(self.problems("source"))

    def test_a_cmake_fetch_without_a_manifest_entry_fails(self) -> None:
        problems = audit.gpu_runtime_pin_agreement([], self.root)
        self.assertTrue(problems and "has no vellum-gpu-runtime entry" in problems[0])

    def test_no_manifest_entry_and_no_fetch_passes(self) -> None:
        self.assertEqual(audit.gpu_runtime_pin_agreement([], self.root / "empty"), [])
        (self.root / self.GPU).write_text("# no pin\n", encoding="utf-8")
        self.assertEqual(audit.gpu_runtime_pin_agreement([], self.root), [])


class VellumDriftTests(unittest.TestCase):
    def test_match_passes_and_reads_the_pinned_commit(self) -> None:
        read = reader(vellum_module())
        status, problems = audit.vellum_renderer_drift(manifest(), read)
        self.assertEqual((status, problems), ("match", []))
        self.assertEqual(read.calls, [("https://github.com/Generous-Corp/vellum", COMMIT,
                                       "cmake/VellumSkiaDawn.cmake")])

    def test_digest_mismatch_names_both_digests(self) -> None:
        status, problems = audit.vellum_renderer_drift(
            manifest(), reader(vellum_module(sha=OTHER_SHA)))
        self.assertEqual(status, "mismatch")
        self.assertEqual(len(problems), 1)
        self.assertIn(f"Vellum {OTHER_SHA}", problems[0])
        self.assertIn(f"Pulp {PULP_SHA}", problems[0])

    def test_release_tag_mismatch_names_both_releases(self) -> None:
        status, problems = audit.vellum_renderer_drift(
            manifest(), reader(vellum_module(tag="chrome/m157")))
        self.assertEqual(status, "mismatch")
        self.assertEqual(len(problems), 1)
        self.assertIn("Vellum chrome/m157", problems[0])
        self.assertIn("Pulp chrome/m158", problems[0])

    def test_fetch_failure_fails_closed(self) -> None:
        def unavailable(*_args):
            raise audit.VellumPinUnavailable("HTTP Error 404: Not Found")

        status, problems = audit.vellum_renderer_drift(manifest(), unavailable)
        self.assertEqual(status, "unavailable")
        self.assertIn("404", problems[0])
        self.assertIn(COMMIT, problems[0])

    def test_network_error_from_the_default_reader_fails_closed(self) -> None:
        with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: ""}), \
                mock.patch.object(audit.urllib.request, "urlopen",
                                  side_effect=audit.urllib.error.URLError("offline")) as urlopen:
            status, problems = audit.vellum_renderer_drift(manifest())
        self.assertEqual(status, "unavailable")
        self.assertIn("offline", problems[0])
        self.assertEqual(
            urlopen.call_args.args[0],
            f"https://raw.githubusercontent.com/Generous-Corp/vellum/{COMMIT}/cmake/VellumSkiaDawn.cmake")

    def test_unparseable_module_fails_closed(self) -> None:
        status, problems = audit.vellum_renderer_drift(manifest(), reader("project(Vellum)\n"))
        self.assertEqual(status, "unavailable")
        self.assertIn("exactly one", problems[0])

    def test_two_declared_releases_fail_closed(self) -> None:
        text = vellum_module() + '"chrome/m157 macOS universal tuple"\n'
        status, _ = audit.vellum_renderer_drift(manifest(), reader(text))
        self.assertEqual(status, "unavailable")

    def test_malformed_spec_is_refused_before_any_read(self) -> None:
        for overrides in ({"commit": "main"}, {"path": "../x.cmake"},
                          {"pulp_release_asset": "mac-arm64-missing"}):
            with self.subTest(overrides=overrides):
                read = reader(vellum_module())
                status, problems = audit.vellum_renderer_drift(manifest(**overrides), read)
                self.assertEqual(status, "unavailable")
                self.assertTrue(problems)
                self.assertEqual(read.calls, [])

    def test_absent_spec_is_not_configured(self) -> None:
        skia = manifest()
        del skia[0][audit.VELLUM_DRIFT_FIELD]
        self.assertEqual(audit.vellum_renderer_drift(skia, reader("")), ("not-configured", []))

    def test_local_checkout_reads_the_pinned_commit_not_the_worktree(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            git = ["git", "-C", td, "-c", "user.email=t@example.invalid", "-c", "user.name=t"]
            subprocess.run([*git, "init", "-q"], check=True)
            module = repo / "cmake" / "VellumSkiaDawn.cmake"
            module.parent.mkdir()
            module.write_text(vellum_module(), encoding="utf-8")
            subprocess.run([*git, "add", "cmake"], check=True)
            subprocess.run([*git, "commit", "-q", "-m", "pin"], check=True)
            commit = subprocess.run([*git, "rev-parse", "HEAD"], check=True,
                                    capture_output=True, text=True,
                                    encoding="utf-8").stdout.strip()
            # The worktree drifts after the pinned commit; only the commit counts.
            module.write_text(vellum_module(sha=OTHER_SHA, tag="chrome/m157"), encoding="utf-8")
            with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: td}):
                self.assertEqual(audit.vellum_renderer_drift(manifest(commit=commit)),
                                 ("match", []))
                status, problems = audit.vellum_renderer_drift(manifest(commit="e" * 40))
            self.assertEqual(status, "unavailable")
            self.assertIn("cannot show", problems[0])

    def test_strict_main_fails_on_drift_and_passes_on_match(self) -> None:
        entry = {**manifest()[0], "license": "BSD-3-Clause", "source_kind": "prebuilt-toolchain",
                 "documented_in_dependencies_md": True, "documented_in_notice_md": True}
        for text, expected in ((vellum_module(sha=OTHER_SHA), 1), (vellum_module(), 0)):
            with self.subTest(expected=expected), \
                    mock.patch.object(audit, "load_manifest", lambda: [entry]), \
                    mock.patch.object(audit, "collect_declared", lambda: []), \
                    mock.patch.object(audit, "split_known_unlisted", lambda _u: ([], [], [])), \
                    mock.patch.object(audit, "parse_dependencies_md", lambda: {"Skia"}), \
                    mock.patch.object(audit, "parse_notice_md", lambda: {"Skia"}), \
                    mock.patch.object(audit, "parse_licensing_md", lambda: {"Skia"}), \
                    mock.patch.object(audit, "read_vellum_pin_source", reader(text)), \
                    mock.patch.object(audit, "gpu_runtime_pin_agreement", lambda *_a, **_k: []), \
                    mock.patch.object(audit, "pulp_lock_agreement", lambda *_a, **_k: []), \
                    mock.patch.object(sys, "argv", ["audit.py", "--strict"]), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(audit.main(), expected, out.getvalue())

    def test_pulp_lock_agreement_reads_the_real_lock_and_catches_drift(self) -> None:
        import json
        real = json.loads((ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))["dependencies"]

        def offline(*_args):
            raise audit.VellumPinUnavailable("offline")

        self.assertEqual([p for p in audit.pulp_lock_agreement(real, read_bytes=offline)
                          if "cannot be checked: offline" not in p], [])
        stale = [{**dep, "upstream": {**dep.get("upstream", {}), "commit": "0" * 40}}
                 if dep.get("name") == audit.GPU_RUNTIME_ENTRY else dep for dep in real]
        self.assertTrue(any("pulp.lock pins" in p for p in audit.pulp_lock_agreement(stale, read_bytes=offline)))
        self.assertTrue(any("no " + audit.GPU_RUNTIME_ENTRY in p
                            for p in audit.pulp_lock_agreement([], read_bytes=offline)))


LOCK_BYTES = b'{"schema": "gpu-runtime.renderer-lock.v1",\r\n "milestone": "chrome/m158"}\n'


class RendererLockDigestTests(unittest.TestCase):
    """pulp.lock's render_toolchain.lock_digest is sha256 of the renderer lock's bytes."""

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        import json
        self.lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        self.sha = self.lock["vellum"]["sha"]
        self.manifest = json.loads(
            (ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))["dependencies"]

    def write_lock(self, digest: str) -> None:
        import json
        self.lock["render_toolchain"]["lock_digest"] = digest
        (self.root / "pulp.lock").write_text(json.dumps(self.lock), encoding="utf-8")

    def reader(self, data: bytes = LOCK_BYTES):
        calls = []

        def read(repository: str, commit: str, path: str) -> bytes:
            calls.append((repository, commit, path))
            return data

        read.calls = calls
        return read

    def test_the_matching_digest_passes_and_reads_at_the_lock_sha(self) -> None:
        import hashlib
        self.write_lock(hashlib.sha256(LOCK_BYTES).hexdigest())
        read = self.reader()
        self.assertEqual(audit.pulp_lock_agreement(self.manifest, self.root, read), [])
        self.assertEqual(read.calls, [("https://github.com/Generous-Corp/vellum", self.sha,
                                       "gpu-runtime/renderer-lock.json")])

    def test_a_stale_digest_fails(self) -> None:
        self.write_lock("0" * 64)
        problems = audit.pulp_lock_agreement(self.manifest, self.root, self.reader())
        self.assertTrue(any("render_toolchain.lock_digest is " + "0" * 64 in p
                            and "hashes to" in p for p in problems), problems)

    def test_an_unreadable_renderer_lock_fails_closed(self) -> None:
        self.write_lock("0" * 64)

        def unavailable(*_args):
            raise audit.VellumPinUnavailable("offline")

        problems = audit.pulp_lock_agreement(self.manifest, self.root, unavailable)
        self.assertTrue(any("cannot be checked: offline" in p for p in problems), problems)

    def test_the_drift_check_must_read_the_lock_commit(self) -> None:
        import hashlib
        self.write_lock(hashlib.sha256(LOCK_BYTES).hexdigest())
        moved = [{**dep, audit.VELLUM_DRIFT_FIELD: {**dep[audit.VELLUM_DRIFT_FIELD], "commit": "e" * 40}}
                 if dep.get("name") == "Skia" else dep for dep in self.manifest]
        problems = audit.pulp_lock_agreement(moved, self.root, self.reader())
        self.assertTrue(any("must be the same commit" in p for p in problems), problems)

    def test_a_checkout_is_hashed_byte_for_byte_at_the_pinned_commit(self) -> None:
        import hashlib
        with tempfile.TemporaryDirectory() as td:
            git = ["git", "-C", td, "-c", "user.email=t@example.invalid", "-c", "user.name=t",
                   "-c", "core.autocrlf=false"]
            subprocess.run([*git, "init", "-q"], check=True)
            path = Path(td) / "gpu-runtime" / "renderer-lock.json"
            path.parent.mkdir()
            path.write_bytes(LOCK_BYTES)
            subprocess.run([*git, "add", "gpu-runtime"], check=True)
            subprocess.run([*git, "commit", "-q", "-m", "lock"], check=True)
            commit = subprocess.run([*git, "rev-parse", "HEAD"], check=True, capture_output=True,
                                    text=True, encoding="utf-8").stdout.strip()
            path.write_bytes(b"{}\n")  # the worktree drifts; only the commit counts
            with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: td}):
                data = audit.read_vellum_pin_bytes("unused", commit, "gpu-runtime/renderer-lock.json")
        self.assertEqual(hashlib.sha256(data).hexdigest(), hashlib.sha256(LOCK_BYTES).hexdigest())

    def test_pulp_lock_renderer_digest_is_bound_to_exact_lock_bytes(self) -> None:
        import hashlib
        import json
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        real = json.loads((ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))["dependencies"]
        payload = b"renderer lock bytes"
        lock["render_toolchain"]["lock_digest"] = hashlib.sha256(payload).hexdigest()
        self.assertEqual(audit.renderer_lock_digest_problems(
            lock, real, lambda *_args: payload), [])
        lock["render_toolchain"]["lock_digest"] = "0" * 64
        problems = audit.renderer_lock_digest_problems(lock, real, lambda *_args: payload)
        self.assertTrue(any("hashes to" in problem for problem in problems), problems)


class NetworkTlsFailureTests(unittest.TestCase):
    """A TLS or network failure is its own result, never drift (m5, 2026-11-30)."""

    def tls_error(self):
        import ssl
        import urllib.error
        return urllib.error.URLError(ssl.SSLCertVerificationError(
            1, "[SSL: CERTIFICATE_VERIFY_FAILED] unable to get local issuer certificate"))

    def test_pin_read_reports_network_tls_with_interpreter(self) -> None:
        with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: ""}), \
                mock.patch.object(audit.urllib.request, "urlopen", side_effect=self.tls_error()):
            status, problems = audit.vellum_renderer_drift(manifest())
        self.assertEqual(status, "unavailable")
        text = " ".join(problems)
        self.assertIn("unreadable (network/TLS)", text)
        self.assertIn("CERTIFICATE_VERIFY_FAILED", text)
        self.assertIn(sys.executable, text)
        self.assertIn("certifi", text)
        self.assertNotIn("drift", text.lower())

    def test_lock_digest_read_reports_network_tls(self) -> None:
        import json
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        real = json.loads((ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))["dependencies"]
        with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: ""}), \
                mock.patch.object(audit.urllib.request, "urlopen", side_effect=self.tls_error()):
            problems = audit.renderer_lock_digest_problems(lock, real)
        text = " ".join(problems)
        self.assertIn("unreadable (network/TLS)", text)
        self.assertIn(sys.executable, text)
        self.assertNotIn("drift", text.lower())

    def test_strict_cli_output_does_not_call_a_tls_failure_drift(self) -> None:
        out = io.StringIO()
        with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: ""}), \
                mock.patch.object(audit.urllib.request, "urlopen", side_effect=self.tls_error()), \
                mock.patch.object(sys, "argv", ["audit.py", "--strict"]), \
                mock.patch.object(audit, "fetch_scan_files", lambda _root: []), \
                mock.patch.object(audit, "split_known_unlisted", lambda _u: ([], [], [])), \
                contextlib.redirect_stdout(out):
            rc = audit.main()
        text = out.getvalue()
        self.assertIn("network/TLS", text)
        self.assertNotIn("Vellum renderer pin drift", text)
        self.assertNotIn("pulp.lock drift", text)
        self.assertEqual(rc, 1)  # still fails closed

    def test_ssl_context_uses_certifi_bundle_when_importable(self) -> None:
        fake = mock.Mock()
        fake.where.return_value = "/fake/cacert.pem"
        sentinel = object()
        with mock.patch.dict(sys.modules, {"certifi": fake}), \
                mock.patch.object(audit.ssl, "create_default_context", return_value=sentinel) as create:
            self.assertIs(audit.https_ssl_context(), sentinel)
        create.assert_called_once_with(cafile="/fake/cacert.pem")

    def test_ssl_context_falls_back_without_certifi(self) -> None:
        with mock.patch.dict(sys.modules, {"certifi": None}):
            self.assertIsNone(audit.https_ssl_context())

    def test_pin_read_passes_the_certifi_context_to_urlopen(self) -> None:
        sentinel = object()
        seen = {}

        def fake_urlopen(url, timeout=None, context=None):
            seen["context"] = context
            raise self.tls_error()

        with mock.patch.dict(os.environ, {audit.VELLUM_CHECKOUT_ENV: ""}), \
                mock.patch.object(audit, "https_ssl_context", return_value=sentinel), \
                mock.patch.object(audit.urllib.request, "urlopen", side_effect=fake_urlopen):
            with self.assertRaises(audit.VellumPinNetworkError):
                audit.read_vellum_pin_bytes("https://github.com/Generous-Corp/vellum", COMMIT, "a/b.json")
        self.assertIs(seen["context"], sentinel)


class PinnedFetchTests(unittest.TestCase):
    """Reads against a local server; pauses move a fake clock instead of waiting."""

    REPOSITORY = "https://github.com/Generous-Corp/vellum"

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.cache = Path(temporary.name)
        self.requests: list[str] = []
        self.replies: list[tuple[int, dict, bytes]] = []  # the last one repeats
        test = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                test.requests.append(self.path)
                status, headers, body = (test.replies.pop(0) if len(test.replies) > 1
                                         else test.replies[0])
                self.send_response(status)
                for name, value in {**headers, "Content-Length": str(len(body))}.items():
                    self.send_header(name, value)
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_args) -> None:
                pass

        server = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.now = 0.0
        self.pauses: list[float] = []

        def sleep(seconds: float) -> None:
            self.pauses.append(seconds)
            self.now += seconds

        clock = mock.Mock(monotonic=lambda: self.now, sleep=sleep)
        for patch in (
                mock.patch.dict(os.environ, {pinned_fetch.CACHE_ENV: str(self.cache),
                                             audit.VELLUM_CHECKOUT_ENV: "", "no_proxy": "127.0.0.1"}),
                mock.patch.object(audit, "RAW_GITHUB", f"http://127.0.0.1:{server.server_address[1]}"),
                mock.patch.object(pinned_fetch, "time", clock)):
            patch.start()
            self.addCleanup(patch.stop)

    def read(self, commit: str = COMMIT, path: str = "a/b.json") -> bytes:
        return audit.read_vellum_pin_bytes(self.REPOSITORY, commit, path)

    def entry(self) -> Path:
        [entry] = [path for path in self.cache.rglob("*") if path.is_file()]
        return entry

    def test_a_rate_limit_then_success_is_retried_with_growing_pauses(self) -> None:
        self.replies = [(429, {}, b"slow down"), (503, {}, b""), (200, {}, b"lock")]
        self.assertEqual(self.read(), b"lock")
        self.assertEqual(self.requests, [f"/Generous-Corp/vellum/{COMMIT}/a/b.json"] * 3)
        self.assertEqual(self.pauses, [2.0, 4.0])

    def test_retry_after_is_honoured(self) -> None:
        later = datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(seconds=40)  # clock-ok: HTTP-date fixture is relative to the test clock
        self.replies = [(429, {"Retry-After": "7"}, b""),
                        (429, {"Retry-After": email.utils.format_datetime(later, usegmt=True)}, b""),
                        (200, {}, b"lock")]
        self.assertEqual(self.read(), b"lock")
        self.assertEqual(self.pauses[0], 7.0)
        self.assertTrue(30 < self.pauses[1] <= 40, self.pauses)

    def test_a_rate_limit_for_ever_stops_inside_the_budget(self) -> None:
        for header in ({}, {"Retry-After": "25"}, {"Retry-After": "3600"}):
            with self.subTest(header=header):
                self.now, self.pauses[:], self.requests[:] = 0.0, [], []
                self.replies = [(429, header, b"")]
                with self.assertRaisesRegex(audit.VellumPinNetworkError,
                                            "^could not check, network: .*HTTP 429"):
                    self.read()
                self.assertLess(self.now, pinned_fetch.TIME_BUDGET)
                self.assertEqual(len(self.requests), len(self.pauses) + 1)
        self.assertEqual(self.pauses, [])  # an hour is not waited for

    def test_a_missing_file_is_an_answer_not_a_network_failure(self) -> None:
        self.replies = [(404, {}, b"")]
        with self.assertRaises(audit.VellumPinUnavailable) as caught:
            self.read()
        self.assertNotIsInstance(caught.exception, audit.VellumPinNetworkError)
        self.assertEqual((len(self.requests), self.pauses), (1, []))

    def test_a_kept_file_needs_no_network(self) -> None:
        self.replies = [(200, {}, b"lock")]
        self.read()
        self.replies = [(500, {}, b"")]
        self.assertEqual(self.read(), b"lock")
        self.assertEqual(len(self.requests), 1)
        # Another commit or path is another file.
        for other in ({"commit": "d" * 40}, {"path": "a/c.json"}):
            with self.subTest(other=other), self.assertRaises(audit.VellumPinNetworkError):
                self.read(**other)

    def test_a_damaged_entry_is_read_again_and_repaired(self) -> None:
        self.replies = [(200, {}, b"lock")]
        self.read()
        entry = self.entry()
        good = entry.read_bytes()
        for damaged in (good[:-1], good + b"x", b"", b"lock"):
            with self.subTest(damaged=damaged):
                entry.write_bytes(damaged)
                self.requests.clear()
                self.assertEqual(self.read(), b"lock")
                self.assertEqual(len(self.requests), 1)
                self.assertEqual(self.entry().read_bytes(), good)

    def test_the_digest_in_pulp_lock_decides_over_a_kept_file(self) -> None:
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        sha, path = lock["vellum"]["sha"], audit.RENDERER_LOCK_PATH
        lock["render_toolchain"]["lock_digest"] = hashlib.sha256(b"right").hexdigest()
        with mock.patch.object(audit, "load_pulp_lock", lambda _path: lock):
            self.replies = [(200, {}, b"wrong")]
            self.assertEqual(self.read(sha, path), b"wrong")  # returned for the report
            self.assertEqual([p for p in self.cache.rglob("*") if p.is_file()], [])
            self.replies = [(200, {}, b"right")]
            self.assertEqual(self.read(sha, path), b"right")
            # Self-consistent, but not the file pulp.lock names.
            pinned_fetch.write_entry(self.entry(), b"wrong")
            self.assertEqual(self.read(sha, path), b"right")
            self.assertEqual(len(self.requests), 3)

    def test_an_unwritable_cache_does_not_stop_the_read(self) -> None:
        (self.cache / "file").write_text("", encoding="utf-8")
        self.replies = [(200, {}, b"lock")]
        with mock.patch.dict(os.environ, {pinned_fetch.CACHE_ENV: str(self.cache / "file")}):
            self.assertEqual(self.read(), b"lock")

    def test_strict_audit_fails_and_names_the_network_once(self) -> None:
        self.replies = [(429, {}, b"")]
        with mock.patch.object(sys, "argv", ["audit.py", "--strict"]), \
                mock.patch.object(audit, "gpu_runtime_pin_agreement", lambda *_a, **_k: []), \
                mock.patch.object(audit, "fetch_scan_files", lambda _root: []), \
                mock.patch.object(audit, "split_known_unlisted", lambda _u: ([], [], [])), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(audit.main(), 1)
        text = out.getvalue()
        self.assertIn("could not check, network (not a licence, attribution or pin problem", text)
        self.assertNotIn("pin check failed", text)
        self.assertNotIn("pulp.lock problems", text)
        # Both checks read this file; together they spend one budget.
        self.assertLess(self.now, pinned_fetch.TIME_BUDGET)


class LicenseAuditCheckoutTests(unittest.TestCase):
    def test_license_audit_checkout_keeps_history_for_the_base_merge_base(self) -> None:
        # renderer_transition needs origin/<base> and a merge-base with HEAD;
        # the default shallow checkout has neither, so the audit would fail closed.
        workflow = (ROOT / ".github" / "workflows" / "license-audit.yml").read_text(
            encoding="utf-8")
        checkout = workflow.split("actions/checkout@", 1)[1].split("\n      - ", 1)[0]
        self.assertIn("fetch-depth: 0", checkout)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *(arg for arg in sys.argv[1:] if not arg.endswith(".lock"))])
