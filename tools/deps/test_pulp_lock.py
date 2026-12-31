#!/usr/bin/env python3
"""Negative controls for the pulp.lock readers."""

from __future__ import annotations

import copy
import hashlib
import io
import json
import tarfile
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import pulp_lock

# Every repository file these tests read, named literally so the script-test
# input scan (tools/scripts/script_test_inputs.py) selects this test when one
# of them changes. pulp.lock sits at the repository root, which the scan does
# not match as a literal, so ctest passes it on the command line instead.
REPO = Path(__file__).resolve().parents[2]
LOCK_FILE = Path(sys.argv[1]) if len(sys.argv) > 1 else pulp_lock.LOCK
LOCK_READER = REPO / "tools/cmake/PulpVellumLock.cmake"
GPU_RUNTIME_MODULE = REPO / "tools/cmake/PulpGpuRuntime.cmake"
GPU_RUNTIME_RECORD = REPO / "tools/cmake/PulpGpuRuntimeRecord.cmake"
MANIFEST = REPO / "tools/deps/manifest.json"
DEPENDENCIES = REPO / "DEPENDENCIES.md"
NOTICE = REPO / "NOTICE.md"


class PulpLockTests(unittest.TestCase):
    def setUp(self) -> None:
        self.lock = pulp_lock.load(LOCK_FILE)

    def test_repeated_keys_fail_closed(self) -> None:
        text = LOCK_FILE.read_text(encoding="utf-8")
        repeated = text.replace('"digest":', '"digest": "0", "digest":', 1)
        self.assertNotEqual(repeated, text)
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "pulp.lock"
            path.write_text(repeated, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "repeated JSON key"):
                pulp_lock.load(path)

    def run_cmake_reader(self, text: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as directory:
            lock_path = Path(directory) / "pulp.lock"
            lock_path.write_text(text, encoding="utf-8")
            return subprocess.run(["cmake", f"-DPULP_VELLUM_LOCK_FILE={lock_path}", "-P", str(LOCK_READER)],
                                  capture_output=True, text=True, encoding="utf-8", check=False)

    def test_cmake_reader_rejects_repeated_keys(self) -> None:
        text = LOCK_FILE.read_text(encoding="utf-8")
        control = self.run_cmake_reader(text)  # same names in sibling objects are fine
        self.assertEqual(control.returncode, 0, control.stderr)
        digest = self.lock["vellum"]["sdk"]["darwin-arm64"]["digest"]
        cases = {
            # Each repeat carries the value the first copy has, so the earlier
            # reader accepted all of them.
            "nested": text.replace(f'"digest": "{digest}",', f'"digest": "{digest}", "digest": "{digest}",', 1),
            "top level": text.replace('"schema": "pulp.lock.v2",', '"schema": "pulp.lock.v2", "schema": "pulp.lock.v2",', 1),
            "platform entry": text.replace('"darwin-arm64": {', '"darwin-arm64": {}, "darwin-arm64": {', 1),
        }
        for label, repeated in cases.items():
            with self.subTest(label):
                self.assertNotEqual(repeated, text)
                result = self.run_cmake_reader(repeated)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("repeats the key", result.stderr)

    def test_each_target_reads_its_own_platform_entry(self) -> None:
        targets = {
            "android-arm64-v8a": {"SYSTEM_NAME": "Android", "ANDROID_ARCH_ABI": "arm64-v8a"},
            "android-x86_64": {"SYSTEM_NAME": "Android", "ANDROID_ARCH_ABI": "x86_64"},
            "ios-device-arm64": {"SYSTEM_NAME": "iOS", "SYSTEM_PROCESSOR": "arm64",
                                 "OSX_SYSROOT": "iphoneos"},
            "ios-simulator-arm64": {"SYSTEM_NAME": "iOS", "SYSTEM_PROCESSOR": "arm64",
                                     "OSX_SYSROOT": "iphonesimulator"},
            "linux-arm64": {"SYSTEM_NAME": "Linux", "SYSTEM_PROCESSOR": "aarch64"},
            "linux-x64": {"SYSTEM_NAME": "Linux", "SYSTEM_PROCESSOR": "x86_64"},
            "windows-arm64": {"SYSTEM_NAME": "Windows", "SYSTEM_PROCESSOR": "ARM64"},
            "windows-x64": {"SYSTEM_NAME": "Windows", "SYSTEM_PROCESSOR": "AMD64"},
        }
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
        arm64 = lock["vellum"]["sdk"]["darwin-arm64"]
        for index, key in enumerate(targets, 1):
            lock["vellum"]["sdk"][key] = {**arm64, "digest": f"{index:064x}"}
        with tempfile.TemporaryDirectory() as raw:
            path, script = Path(raw) / "pulp.lock", Path(raw) / "read.cmake"
            script.write_text(f'include("{LOCK_READER.as_posix()}")\n'
                              'message("${PULP_VELLUM_LOCK_PLATFORM} [${PULP_VELLUM_sdk_digest}]")\n',
                              encoding="utf-8")
            for key, target in targets.items():
                command = ["cmake", f"-DPULP_VELLUM_LOCK_FILE={path}",
                           *(f"-DCMAKE_{name}={value}" for name, value in target.items()), "-P", str(script)]
                for pinned in (True, False):
                    with self.subTest(target=key, pinned=pinned):
                        current = json.loads(json.dumps(lock))
                        if not pinned:
                            del current["vellum"]["sdk"][key]
                        path.write_text(json.dumps(current), encoding="utf-8")
                        result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                                                check=False)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        digest = lock["vellum"]["sdk"][key]["digest"] if pinned else ""
                        self.assertIn(f"{key} [{digest}]", result.stderr)

    def test_missing_field_fails_closed(self) -> None:
        lock = copy.deepcopy(self.lock)
        del lock["vellum"]["sdk"]["darwin-arm64"]["digest"]
        self.assertTrue(any("exactly digest" in e for e in pulp_lock.validate(lock)))

    def test_a_lock_without_the_manifest_anchor_fails_closed(self) -> None:
        lock = copy.deepcopy(self.lock)
        del lock["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"]
        self.assertTrue(any("manifest_digest" in e for e in pulp_lock.validate(lock)))
        with tempfile.TemporaryDirectory() as directory:
            lock_path = Path(directory) / "pulp.lock"
            lock_path.write_text(json.dumps(lock), encoding="utf-8")
            result = subprocess.run(["cmake", f"-DPULP_VELLUM_LOCK_FILE={lock_path}", "-P", str(LOCK_READER)],
                                    capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("vellum.sdk.darwin-arm64", result.stderr)
            self.assertIn("manifest_digest", result.stderr)

    def test_the_manifest_anchor_must_be_the_archives_staging_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "src"
            (source / "sdk").mkdir(parents=True)
            (source / "sdk" / "a.txt").write_text("a\n", encoding="utf-8")
            (source / "sdk" / "share" / "doc" / "Vellum").mkdir(parents=True)
            (source / "sdk" / "share" / "doc" / "Vellum" / "NOTICE.md").write_text("notice\n", encoding="utf-8")
            archive = root / "sdk.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                tar.add(source / "sdk", arcname="sdk")
            lock = copy.deepcopy(self.lock)
            lock["vellum"]["sdk"]["darwin-arm64"]["digest"] = hashlib.sha256(archive.read_bytes()).hexdigest()
            sys.path.append(str(pulp_lock.SCRIPTS))
            from bundle_vellum_sdk import archive_manifest_digest
            lock["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"] = archive_manifest_digest(archive, lock["vellum"]["sdk"]["darwin-arm64"]["digest"])
            self.assertEqual(pulp_lock.validate(lock, sdk_archive=archive), [])  # control
            lock["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"] = "0" * 64
            self.assertTrue(any("manifest_digest mismatch" in e
                                for e in pulp_lock.validate(lock, sdk_archive=archive)))

    def test_tag_sha_disagreement_fails_closed(self) -> None:
        sha = self.lock["vellum"]["sha"]
        self.assertTrue(any("tag resolves" in e for e in pulp_lock.validate(self.lock, tag_sha="0" * 40)))
        self.assertFalse(pulp_lock.validate(self.lock, tag_sha=sha))

    def test_digest_mismatch_fails_cmake_reader(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            lock_path = root / "pulp.lock"
            lock_path.write_text(json.dumps(self.lock), encoding="utf-8")
            archive = root / "sdk.tar.gz"
            archive.write_bytes(b"deliberately wrong bytes")
            reader = LOCK_READER
            result = subprocess.run(
                ["cmake", f"-DPULP_VELLUM_LOCK_FILE={lock_path}",
                 f"-DPULP_VELLUM_SDK_ARCHIVE={archive}", "-P", str(reader)],
                capture_output=True, text=True, encoding="utf-8", check=False,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("digest mismatch", result.stderr)

    def test_matching_digest_passes_cmake_reader(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root / "sdk.tar.gz"
            archive.write_bytes(b"sdk bytes")
            lock = copy.deepcopy(self.lock)
            lock["vellum"]["sdk"]["darwin-arm64"]["digest"] = hashlib.sha256(b"sdk bytes").hexdigest()
            lock_path = root / "pulp.lock"
            lock_path.write_text(json.dumps(lock), encoding="utf-8")
            reader = LOCK_READER
            result = subprocess.run(
                ["cmake", f"-DPULP_VELLUM_LOCK_FILE={lock_path}",
                 f"-DPULP_VELLUM_SDK_ARCHIVE={archive}", "-P", str(reader)],
                capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(result.returncode, 0, result.stderr)

    def _mobile_archive(self, root: Path, platform: str, *, recorded: str | None = None) -> Path:
        source = root / platform / "source"
        notice = source / "sdk" / "share" / "doc" / "Vellum"
        record = source / "sdk" / "mirror" / "share" / "provenance" / "platform"
        notice.mkdir(parents=True)
        record.mkdir(parents=True)
        (notice / "NOTICE.md").write_text("notice\n", encoding="utf-8")
        (record / "record.json").write_text(json.dumps({
            "schema": "vellum.framework-platform-closure.v1",
            "platform": recorded or platform,
        }), encoding="utf-8")
        archive = root / f"{platform}.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(source / "sdk", arcname="sdk")
        return archive

    def test_mobile_archive_platform_record_rejects_device_simulator_and_abi_swaps(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for platform in ("ios-device-arm64", "ios-simulator-arm64", "android-arm64-v8a", "android-x86_64"):
                archive = self._mobile_archive(root, platform)
                lock = copy.deepcopy(self.lock)
                entry = lock["vellum"]["sdk"]["darwin-arm64"]
                lock["vellum"]["sdk"][platform] = entry
                entry["digest"] = hashlib.sha256(archive.read_bytes()).hexdigest()
                sys.path.append(str(pulp_lock.SCRIPTS))
                from bundle_vellum_sdk import archive_manifest_digest
                entry["manifest_digest"] = archive_manifest_digest(archive, entry["digest"])
                self.assertEqual(pulp_lock.validate(lock, sdk_archive=archive, platform=platform), [])
                alternate = next(candidate for candidate in
                                 ("ios-device-arm64", "ios-simulator-arm64", "android-arm64-v8a", "android-x86_64")
                                 if candidate != platform)
                wrong = self._mobile_archive(root, f"wrong-{platform}", recorded=alternate)
                wrong_lock = copy.deepcopy(lock)
                wrong_entry = wrong_lock["vellum"]["sdk"][platform]
                wrong_entry["digest"] = hashlib.sha256(wrong.read_bytes()).hexdigest()
                wrong_entry["manifest_digest"] = archive_manifest_digest(wrong, wrong_entry["digest"])
                errors = pulp_lock.validate(wrong_lock, sdk_archive=wrong, platform=platform)
                self.assertTrue(any("platform mismatch" in error for error in errors), errors)

    def test_mobile_archive_without_platform_record_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root / "missing-record.tar.gz"
            source = root / "source" / "sdk" / "share" / "doc" / "Vellum"
            source.mkdir(parents=True)
            (source / "NOTICE.md").write_text("notice\n", encoding="utf-8")
            with tarfile.open(archive, "w:gz") as tar:
                tar.add(root / "source" / "sdk", arcname="sdk")
            lock = copy.deepcopy(self.lock)
            entry = lock["vellum"]["sdk"]["darwin-arm64"]
            lock["vellum"]["sdk"]["ios-device-arm64"] = entry
            entry["digest"] = hashlib.sha256(archive.read_bytes()).hexdigest()
            sys.path.append(str(pulp_lock.SCRIPTS))
            from bundle_vellum_sdk import archive_manifest_digest
            entry["manifest_digest"] = archive_manifest_digest(archive, entry["digest"])
            errors = pulp_lock.validate(lock, sdk_archive=archive, platform="ios-device-arm64")
            self.assertTrue(any("exactly one" in error and "record.json" in error for error in errors), errors)

    def test_an_unknown_phone_platform_or_an_unreadable_record_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = self._mobile_archive(root, "ios-simulator-arm64")
            self.assertIsNone(pulp_lock.archive_platform_error(archive, "ios-simulator-arm64"))
            self.assertIn("unknown phone platform", pulp_lock.archive_platform_error(archive, "ios-simulator-x64"))
            self.assertIn("unknown phone platform", pulp_lock.tree_platform_error(root, "android-armv7"))
            cut = root / "cut.tar.gz"
            cut.write_bytes(archive.read_bytes()[:-40])
            self.assertIn("cannot read", pulp_lock.archive_platform_error(cut, "ios-simulator-arm64"))
            record = root / "ios-simulator-arm64" / "source" / pulp_lock.PLATFORM_RECORD
            record.write_text('{"schema": "vellum.framework-platform-closure.v1", '
                              '"platform": "ios-device-arm64", "platform": "ios-simulator-arm64"}', encoding="utf-8")
            self.assertIn("repeated JSON key",
                          pulp_lock.tree_platform_error(root / "ios-simulator-arm64" / "source", "ios-simulator-arm64"))


COMMIT = "d361ea5b855707391798b7315183d99b6cbe69b6"
CMAKE_DIR = GPU_RUNTIME_MODULE.parent
DRIVER = """cmake_minimum_required(VERSION 3.24)
set(APPLE 1)
set(PULP_SKIA_PROVIDES_DAWN ON)
set(SKIA_DIR "${WORK}/no-skia")
set(PULP_GPU_RUNTIME_PREFIX "${PREFIX}" CACHE PATH "" FORCE)
set(PULP_GPU_RUNTIME_ARCHIVE "${ARCHIVE}" CACHE FILEPATH "" FORCE)
include("${MODULE}")
"""


class GpuRuntimePrefixTests(unittest.TestCase):
    """PULP_GPU_RUNTIME_PREFIX must match the archive pulp.lock hashes."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)
        payload = b"locked library bytes"
        record = {
            "source_commit": COMMIT,
            "files": [{"path": "lib/libx.a", "sha256": hashlib.sha256(payload).hexdigest(),
                       "size": len(payload), "executable": False}],
        }
        record_bytes = json.dumps(record, sort_keys=True).encode()
        self.archive = self.root / "gpu-runtime.tar.gz"
        with tarfile.open(self.archive, "w:gz") as tar:
            for name, data in (("gpu-runtime-artifact.json", record_bytes), ("lib/libx.a", payload)):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        self.prefix = self.root / "prefix"
        (self.prefix / "lib").mkdir(parents=True)
        (self.prefix / "gpu-runtime-artifact.json").write_bytes(record_bytes)
        (self.prefix / "lib" / "libx.a").write_bytes(payload)
        lock = copy.deepcopy(pulp_lock.load())
        lock["vellum"]["gpu_runtime"]["darwin-arm64"]["digest"] = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        lock["vellum"]["sha"] = COMMIT
        self.lock_path = self.root / "pulp.lock"
        self.lock_path.write_text(json.dumps(lock), encoding="utf-8")
        (self.root / "driver.cmake").write_text(DRIVER, encoding="utf-8")

    def relock(self, listed: list[str], members: dict[str, bytes]) -> Path:
        """Rebuild the archive, record and lock so the record lists `listed`; return the new archive."""
        files = [{"path": name, "sha256": hashlib.sha256(members[name]).hexdigest(),
                  "size": len(members[name]), "executable": False} for name in listed]
        record_bytes = json.dumps({"source_commit": COMMIT, "files": files}, sort_keys=True).encode()
        archive = self.root / "relocked.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("gpu-runtime-artifact.json")
            info.size = len(record_bytes)
            tar.addfile(info, io.BytesIO(record_bytes))
        (self.prefix / "gpu-runtime-artifact.json").write_bytes(record_bytes)
        lock = json.loads(self.lock_path.read_text(encoding="utf-8"))
        lock["vellum"]["gpu_runtime"]["darwin-arm64"]["digest"] = hashlib.sha256(archive.read_bytes()).hexdigest()
        self.lock_path.write_text(json.dumps(lock), encoding="utf-8")
        return archive

    def run_module(self, archive: Path | str | None) -> str:
        """Configure-time output of PulpGpuRuntime.cmake; 'REACHED-FIND' when it got past the digest checks."""
        result = subprocess.run(
            ["cmake", f"-DWORK={self.root}", f"-DPREFIX={self.prefix}",
             f"-DARCHIVE={archive if archive is not None else ''}",
             f"-DMODULE={GPU_RUNTIME_MODULE}",
             f"-DPULP_VELLUM_LOCK_FILE={self.lock_path}",
             "-DCMAKE_BINARY_DIR=" + str(self.root / "bin"),
             "-P", str(self.root / "driver.cmake")],
            capture_output=True, text=True, encoding="utf-8", check=False)
        text = " ".join((result.stdout + result.stderr).split())
        if "no VellumGpuRuntime" in text:
            return "REACHED-FIND"
        self.assertNotEqual(result.returncode, 0, text)
        return text

    def test_matching_archive_and_prefix_pass_the_digest_check(self) -> None:
        self.assertEqual(self.run_module(self.archive), "REACHED-FIND")

    def test_missing_archive_fails_closed_naming_the_lock_field(self) -> None:
        out = self.run_module(None)
        self.assertIn("vellum.gpu_runtime_digest", out)
        self.assertIn("PULP_GPU_RUNTIME_ARCHIVE", out)

    def test_changed_archive_fails(self) -> None:
        other = self.root / "other.tar.gz"
        other.write_bytes(self.archive.read_bytes() + b"x")
        self.assertIn("archive digest mismatch", self.run_module(other))

    def test_tampered_prefix_file_fails(self) -> None:
        (self.prefix / "lib" / "libx.a").write_bytes(b"tampered")
        self.assertIn("changed after extraction", self.run_module(self.archive))

    def test_tampered_record_with_same_commit_fails(self) -> None:
        record = self.prefix / "gpu-runtime-artifact.json"
        record.write_bytes(record.read_bytes() + b" ")
        self.assertIn("differs from the archive's", self.run_module(self.archive))

    def test_extra_prefix_file_fails(self) -> None:
        (self.prefix / "lib" / "extra.cmake").write_text("message(WARNING injected)", encoding="utf-8")
        self.assertIn("holds lib/extra.cmake", self.run_module(self.archive))

    def test_nested_plain_layout_passes(self) -> None:
        data = {"lib/cmake/VellumGpuRuntime/a.cmake": b"a", "lib/libx.a": b"locked library bytes",
                "include/x/y.h": b"h"}
        for name, body in data.items():
            (self.prefix / name).parent.mkdir(parents=True, exist_ok=True)
            (self.prefix / name).write_bytes(body)
        archive = self.relock(list(data), data)
        self.assertEqual(self.run_module(archive), "REACHED-FIND")

    def test_symlinked_lib_directory_fails(self) -> None:
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "libx.a").write_bytes(b"locked library bytes")
        (self.prefix / "lib" / "libx.a").unlink()
        (self.prefix / "lib").rmdir()
        (self.prefix / "lib").symlink_to(outside, target_is_directory=True)
        out = self.run_module(self.archive)
        self.assertIn("is a symlink", out)
        self.assertIn("lib", out)

    def test_symlinked_intermediate_directory_fails(self) -> None:
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "y.h").write_bytes(b"h")
        (self.prefix / "include").mkdir()
        (self.prefix / "include" / "x").symlink_to(outside, target_is_directory=True)
        archive = self.relock(["lib/libx.a", "include/x/y.h"],
                              {"lib/libx.a": b"locked library bytes", "include/x/y.h": b"h"})
        out = self.run_module(archive)
        self.assertIn("is a symlink", out)
        self.assertIn("include/x", out)

    def test_dotdot_listed_path_fails(self) -> None:
        (self.root / "escape.bin").write_bytes(b"e")
        archive = self.relock(["lib/libx.a", "../escape.bin"],
                              {"lib/libx.a": b"locked library bytes", "../escape.bin": b"e"})
        self.assertIn("can leave the prefix", self.run_module(archive))

    def test_symlinked_directory_in_prefix_scan_fails(self) -> None:
        # A symlinked directory the record does not list is refused by the scan, not followed.
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "extra.cmake").write_text("message(WARNING injected)", encoding="utf-8")
        (self.prefix / "lib" / "ext").symlink_to(outside, target_is_directory=True)
        self.assertIn("holds the symlink lib/ext", self.run_module(self.archive))


class RepositoryLockTests(unittest.TestCase):
    def test_repository_lock_is_consistent_with_its_tag(self) -> None:
        # Every field is derived from the lock itself, so a pin bump needs no
        # edit here; the digests are proved by the updater and the strict audit.
        vellum = pulp_lock.load(LOCK_FILE)["vellum"]
        version = vellum["tag"].removeprefix("v")
        self.assertEqual(
            vellum["sdk"]["darwin-arm64"]["url"],
            "https://github.com/Generous-Corp/vellum/releases/download/"
            f"{vellum['tag']}/vellum-sdk-{version}-darwin-arm64.tar.gz",
        )

    def test_repository_mirrors_agree_with_the_lock(self) -> None:
        lock = pulp_lock.load(LOCK_FILE)
        vellum = lock["vellum"]
        manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))["dependencies"]
        by_name = {dep["name"]: dep for dep in manifest}
        version = vellum["tag"].removeprefix("v")
        self.assertEqual(by_name["vellum-sdk"]["version"], version)
        self.assertEqual(by_name["vellum-gpu-runtime"]["version"], f"{version} ({vellum['sha'][:8]})")
        self.assertEqual(by_name["vellum-gpu-runtime"]["upstream"]["commit"], vellum["sha"])
        self.assertEqual(by_name["Skia"]["vellum_renderer_drift_check"]["commit"], vellum["sha"])
        self.assertIn(f"| vellum-sdk | {version} |", DEPENDENCIES.read_text(encoding="utf-8"))
        self.assertIn(vellum["sha"], NOTICE.read_text(encoding="utf-8"))

    def test_repository_lock_validates(self) -> None:
        # The lock the build actually reads, not a temporary copy.
        self.assertEqual(LOCK_FILE.resolve(), (REPO / "pulp.lock").resolve())
        self.assertEqual(pulp_lock.validate(pulp_lock.load(LOCK_FILE)), [])

    def test_named_inputs_exist(self) -> None:
        for path in (LOCK_READER, GPU_RUNTIME_MODULE, GPU_RUNTIME_RECORD):
            self.assertTrue(path.is_file(), path)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
