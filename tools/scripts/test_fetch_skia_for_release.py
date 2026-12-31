#!/usr/bin/env python3
"""
Unit tests for fetch_skia_for_release.py.

Covers the chrome/m144 arch-subdir layout regression (pulp #1962) that
left every SDK release after v0.94.0 unpublished because the script's
existence check expected `Release/libskia.a` but the upstream zips
shipped `Release/<arch>/libskia.a`.

Run with:

    python3 -m pytest tools/scripts/test_fetch_skia_for_release.py -v

or without pytest:

    python3 tools/scripts/test_fetch_skia_for_release.py
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
import zipfile
from unittest import mock

SCRIPT = pathlib.Path(__file__).parent / "fetch_skia_for_release.py"

spec = importlib.util.spec_from_file_location("fetch_skia_for_release", SCRIPT)
fetch_skia = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fetch_skia)


def _make_zip(zip_path: pathlib.Path, members: dict[str, bytes]) -> str:
    """Build a zip with the given member→bytes mapping and return its sha256."""
    members = dict(members)
    # Successful native release fixtures model the complete Skia/Dawn bundle.
    # Individual corruption tests construct incomplete destinations directly.
    for name in tuple(members):
        if name.endswith("/libskia.a"):
            members.setdefault(name.rsplit("/", 1)[0] + "/libdawn_combined.a", b"dawn")
        elif name.endswith("/skia.lib"):
            members.setdefault(name.rsplit("/", 1)[0] + "/dawn_combined.lib", b"dawn")
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_STORED) as zf:
        for name, data in members.items():
            zf.writestr(name, data)
    h = hashlib.sha256()
    with zip_path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


class _EncodingCheckedStream(io.StringIO):
    def write(self, value: str) -> int:
        value.encode("cp1252")
        return super().write(value)


@contextlib.contextmanager
def _in_tempdir():
    cwd = pathlib.Path.cwd()
    with tempfile.TemporaryDirectory() as td:
        os.chdir(td)
        try:
            yield pathlib.Path(td)
        finally:
            os.chdir(cwd)


def _write_manifest(repo_root: pathlib.Path, asset_url: str, sha: str, key: str) -> None:
    (repo_root / "tools" / "deps").mkdir(parents=True, exist_ok=True)
    manifest = {
        "dependencies": [
            {
                "name": "Skia",
                "determinism": {
                    "release_assets": {
                        key: {"url": asset_url, "sha256": sha},
                    },
                },
            }
        ]
    }
    (repo_root / "tools" / "deps" / "manifest.json").write_text(
        json.dumps(manifest), encoding="utf-8"
    )


class ExpectedLibraryPath(unittest.TestCase):
    def test_existing_selector_paths_are_byte_identical(self):
        expected = {
            "darwin-arm64": "external/skia-build/build/mac-gpu/lib/Release/libskia.a",
            "darwin-x64": "external/skia-build/build/mac-gpu/lib/Release/libskia.a",
            "darwin-universal": "external/skia-build/build/mac-gpu/lib/Release/libskia.a",
            "linux-x64": "external/skia-build/build/linux-gpu/lib/Release/libskia.a",
            "linux-arm64": "external/skia-build/build/linux-gpu/lib/Release/libskia.a",
            "windows-x64": "external/skia-build/build/win-gpu/lib/Release/skia.lib",
            "windows-arm64": "external/skia-build/build/win-gpu/lib/Release/arm64/skia.lib",
            "wasm": "external/skia-build/build/wasm-gpu/lib/Release/libskia.a",
            "ios-device-arm64": "external/skia-build/build/ios-gpu/lib/Release/device-arm64/libskia.a",
            "ios-simulator-arm64-x86_64": "external/skia-build/build/ios-gpu/lib/Release/simulator-arm64/libskia.a",
        }
        actual = {platform: str(fetch_skia.expected_library_path(platform))
                  for platform in expected}
        self.assertEqual(actual, expected)

    def test_android_selector_paths(self):
        self.assertEqual(
            str(fetch_skia.expected_library_path("android-arm64-v8a")),
            "external/skia-build/build/android-gpu/lib/Release/libskia.a",
        )
        self.assertEqual(
            str(fetch_skia.expected_library_path("android-x86_64")),
            "external/skia-build/build/android-gpu-x86_64/lib/Release/libskia.a",
        )

    def test_unknown_android_abi_is_refused(self):
        with self.assertRaises(SystemExit):
            fetch_skia.expected_library_path("android-x86")

    def test_android_manifest_assets_match_release_names_and_digests(self):
        repo_root = SCRIPT.parents[2]
        expected = {
            "android-arm64-v8a": (
                "skia-build-android-arm64-v8a-gpu-release.zip",
                "3937ef24b187020a5dfa46fea6c0412b7c11eb277d32676a607afee543039d65",
            ),
            "android-x86_64": (
                "skia-build-android-x86_64-gpu-release.zip",
                "a912b1b6c70b5acdc8220834940a918f9ccf199b7645d5e3aa739b44844c9162",
            ),
        }
        for platform, (asset_name, digest) in expected.items():
            with self.subTest(platform=platform):
                manifest_key, asset = fetch_skia.manifest_asset(platform, repo_root)
                self.assertEqual(manifest_key, platform)
                self.assertIsNotNone(asset)
                assert asset is not None
                self.assertEqual(pathlib.PurePosixPath(asset["url"]).name, asset_name)
                self.assertEqual(asset["sha256"], digest)


    def test_m161_candidate_resolves_all_locked_assets_and_rejects_wrong_release_or_digest(self):
        repo_root = SCRIPT.parents[2]
        expected = {
            "darwin-arm64": ("mac-arm64", "skia-build-mac-universal-gpu-release.zip", "e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc"),
            "linux-x64": ("linux-x64", "skia-build-linux-x64-gpu-release.zip", "160e69ee2e39e7ad1cdd538564cc5625c08fdb28f160fa4bf27a209846bc35fd"),
            "linux-arm64": ("linux-arm64", "skia-build-linux-arm64-gpu-release.zip", "28bb03d51d36288418de67f93c48e8102bbd0127b29bd8b2e7dc81d32c71388c"),
            "windows-x64": ("win-x64", "skia-build-win-x64-gpu-release.zip", "57436033c670e1fe42155046e16cc2c1e40bb59ffbb9b8ddad1770ac96753883"),
            "windows-arm64": ("win-arm64", "skia-build-win-arm64-gpu-release.zip", "e0c9cd3f7cd96adebee32e4ea02e89a5028be66e62d96a4fce0c79c2e68a8d87"),
            "android-arm64-v8a": ("android-arm64-v8a", "skia-build-android-arm64-v8a-gpu-release.zip", "3937ef24b187020a5dfa46fea6c0412b7c11eb277d32676a607afee543039d65"),
            "android-x86_64": ("android-x86_64", "skia-build-android-x86_64-gpu-release.zip", "a912b1b6c70b5acdc8220834940a918f9ccf199b7645d5e3aa739b44844c9162"),
            "ios-device-arm64": ("ios-device-arm64", "skia-build-ios-device-arm64-gpu-release.zip", "bd775440cc435c490d7447bf5168a773e11680f62d125e6ce6df550c242ef123"),
            "ios-simulator-arm64": ("ios-simulator-arm64-x86_64", "skia-build-ios-simulator-arm64-x86_64-gpu-release.zip", "9eaeac48f387c4751bb2920735b010eb6b3471d9854b11728bd401ac457b60c6"),
        }
        for platform, (key, name, digest) in expected.items():
            with self.subTest(platform=platform):
                manifest_key, asset = fetch_skia.manifest_asset(platform, repo_root, candidate_m161=True)
                self.assertEqual(manifest_key, key)
                self.assertEqual(pathlib.PurePosixPath(asset["url"]).name, name)
                self.assertEqual(asset["sha256"], digest)
        with tempfile.TemporaryDirectory() as td:
            source_root = pathlib.Path(td)
            record = source_root / fetch_skia.CANDIDATE_RECORD
            record.parent.mkdir(parents=True)
            original = (repo_root / fetch_skia.CANDIDATE_RECORD).read_text(encoding="utf-8")
            broken = json.loads(original)
            broken["skia"]["release_tag"] = "chrome/m161-attested.1"
            record.write_text(json.dumps(broken), encoding="utf-8")
            with self.assertRaises(ValueError):
                fetch_skia.manifest_asset("linux-x64", source_root, candidate_m161=True)
            broken["skia"]["release_tag"] = fetch_skia.CANDIDATE_RELEASE
            broken["skia"]["release_assets"]["linux-x64"]["sha256"] = "0" * 64
            record.write_text(json.dumps(broken), encoding="utf-8")
            with self.assertRaises(ValueError):
                fetch_skia.manifest_asset("linux-x64", source_root, candidate_m161=True)
            for field, replacement in (("skia_commit", "1" * 40), ("built_dawn", "2" * 40)):
                with self.subTest(revision=field):
                    broken = json.loads(original)
                    broken["skia"][field] = replacement
                    record.write_text(json.dumps(broken), encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, "source revisions"):
                        fetch_skia.candidate_renderer("linux-x64", source_root)

    def test_default_darwin_keeps_the_normal_manifest_asset(self):
        repo_root = SCRIPT.parents[2]
        _, asset = fetch_skia.manifest_asset("darwin-arm64", repo_root)
        self.assertIn("chrome/m161-attested.3/", asset["url"])

    def test_darwin_closure_resolves_m161_attested3_and_rejects_digest_mismatch(self):
        repo_root = SCRIPT.parents[2]
        manifest_key, asset = fetch_skia.manifest_asset(
            "darwin-arm64", repo_root, closure_m161=True)
        self.assertEqual(manifest_key, "mac-arm64")
        self.assertEqual(pathlib.PurePosixPath(asset["url"]).name,
                         "skia-build-mac-universal-gpu-release.zip")
        self.assertIn("chrome/m161-attested.3/", asset["url"])
        self.assertEqual(asset["sha256"], fetch_skia.CANDIDATE_ASSET_SHA256["mac-arm64"])

        with tempfile.TemporaryDirectory() as td:
            source_root = pathlib.Path(td)
            record = source_root / fetch_skia.CANDIDATE_RECORD
            record.parent.mkdir(parents=True)
            broken = json.loads((repo_root / fetch_skia.CANDIDATE_RECORD).read_text(encoding="utf-8"))
            broken["skia"]["release_assets"]["mac-arm64"]["sha256"] = "0" * 64
            record.write_text(json.dumps(broken), encoding="utf-8")
            (source_root / "tools/deps/manifest.json").write_text(
                json.dumps({"render_toolchain_candidates": {"chrome/m161": {"skia": {}}}}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "invalid M161 archive pin"):
                fetch_skia.manifest_asset("darwin-arm64", source_root, closure_m161=True)

    def test_candidate_platform_mapping_uses_the_canonical_simulator_selector(self):
        self.assertEqual(fetch_skia.CANDIDATE_SKIA_SELECTORS["ios-simulator-arm64"],
                         "ios-simulator-arm64-x86_64")
        self.assertEqual(
            fetch_skia.manifest_asset("ios-simulator-arm64", SCRIPT.parents[2], candidate_m161=True)[0],
            fetch_skia.manifest_asset("ios-simulator-arm64-x86_64", SCRIPT.parents[2], candidate_m161=True)[0],
        )

    def test_candidate_simulator_alias_reaches_cache_and_staged_paths(self):
        canonical = "ios-simulator-arm64-x86_64"
        record = json.loads((SCRIPT.parents[2] / fetch_skia.CANDIDATE_RECORD).read_text(encoding="utf-8"))
        with _in_tempdir() as td:
            archive = td / "simulator.zip"
            digest = _make_zip(archive, {
                "build/ios-gpu/lib/Release/simulator-arm64/libskia.a": b"simulator",
                "build/include/include/core/SkTypes.h": b"header",
            })
            record["skia"]["release_assets"][canonical]["sha256"] = digest
            record_path = td / fetch_skia.CANDIDATE_RECORD
            record_path.parent.mkdir(parents=True)
            record_path.write_text(json.dumps(record), encoding="utf-8")

            def download(url, path, expected):
                self.assertEqual(url, record["skia"]["release_assets"][canonical]["url"])
                self.assertEqual(expected, digest)
                path.write_bytes(archive.read_bytes())
                return hashlib.sha256(path.read_bytes()).hexdigest()

            with mock.patch.dict(fetch_skia.CANDIDATE_ASSET_SHA256, {canonical: digest}), \
                 mock.patch.object(fetch_skia, "obtain_release_asset", side_effect=download) as obtain:
                dest = fetch_skia.keyed_cache_dest(str(td / "cache"), canonical, digest)
                for selector in ("ios-simulator-arm64", canonical):
                    with self.subTest(selector=selector):
                        argv = ["fetch", selector, "--cache-root", str(td / "cache"), "--candidate-m161"]
                        output = io.StringIO()
                        with contextlib.redirect_stdout(output):
                            self.assertEqual(fetch_skia.main(argv + ["--print-cache-dest"]), 0)
                        self.assertEqual(output.getvalue().strip(), str(dest))
                        self.assertEqual(fetch_skia.main(argv), 0)
                        self.assertTrue(fetch_skia.cache_generation_valid(dest, canonical, digest))
                        self.assertEqual(fetch_skia.expected_library_path(canonical, str(dest)).read_bytes(), b"simulator")
                        stage = td / selector
                        staged = ["fetch", selector, "--dest", str(stage)]
                        self.assertEqual(fetch_skia.main(staged + ["--cache-lock-timeout", "1"], candidate_m161=True), 0)
                        self.assertTrue(fetch_skia.cache_generation_valid(stage, canonical, digest))
                        self.assertEqual(fetch_skia.main(staged + ["--validate-only"], candidate_m161=True), 0)
                # One shared cache generation and one separate staged fetch per spelling.
                self.assertEqual(obtain.call_count, 3)

    def test_darwin_arm64(self):
        p = fetch_skia.expected_library_path("darwin-arm64")
        self.assertEqual(
            str(p), "external/skia-build/build/mac-gpu/lib/Release/libskia.a"
        )

    def test_linux_x64(self):
        p = fetch_skia.expected_library_path("linux-x64")
        self.assertEqual(
            str(p), "external/skia-build/build/linux-gpu/lib/Release/libskia.a"
        )

    def test_windows_x64(self):
        p = fetch_skia.expected_library_path("windows-x64")
        self.assertEqual(
            str(p), "external/skia-build/build/win-gpu/lib/Release/skia.lib"
        )

    def test_wasm_matrix_uses_manifest_asset_key(self):
        self.assertEqual(fetch_skia.MATRIX_TO_MANIFEST["wasm"], "wasm-wasm32")

    def test_unknown(self):
        with self.assertRaises(SystemExit):
            fetch_skia.expected_library_path("haiku-ppc")

    def test_default_dest_root_unchanged(self):
        # The release lane calls with no --dest; the path must stay under
        # external/skia-build (backward-compatible default).
        p = fetch_skia.expected_library_path("darwin-arm64")
        self.assertTrue(str(p).startswith("external/skia-build/"))

    def test_custom_dest_root(self):
        # The shared-cache auto-provision passes --dest; the library path must
        # be re-rooted there while keeping the build/<plat>-gpu/... layout.
        p = fetch_skia.expected_library_path(
            "darwin-arm64", "/home/u/.cache/pulp/skia-build"
        )
        self.assertEqual(
            str(p),
            "/home/u/.cache/pulp/skia-build/build/mac-gpu/lib/Release/libskia.a",
        )

    def test_main_rejects_dest_without_value(self):
        self.assertEqual(
            fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64", "--dest"]),
            2,
        )

    def test_main_rejects_nonpositive_lock_timeout(self):
        self.assertEqual(fetch_skia.main([
            "fetch_skia_for_release.py", "darwin-arm64",
            "--cache-lock-timeout", "0",
        ]), 2)

    def test_main_rejects_nan_and_infinite_lock_timeout(self):
        for value in ("nan", "inf", "-inf"):
            with self.subTest(value=value):
                self.assertEqual(fetch_skia.main([
                    "fetch_skia_for_release.py", "darwin-arm64",
                    "--cache-lock-timeout", value,
                ]), 2)


class WindowsArm64ToolchainReceipt(unittest.TestCase):
    def _write_receipt(self, root: pathlib.Path, **overrides: str) -> None:
        receipt = {
            "target": {"platform": "windows", "architecture": "arm64"},
            "producer": {
                "msvc_toolset_version": "14.51.36231",
                "windows_sdk_version": "10.0.26100.0",
                "skia_gn_compiler": {"version": "19.51.36231"},
                "dawn_cmake_compiler": {"version": "19.51.36231"},
            },
        }
        for key, value in overrides.items():
            receipt["producer"][key] = value
        path = root / "build" / "win-gpu" / "msvc-toolchain.json"
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps(receipt), encoding="utf-8")

    def test_accepts_complete_native_arm64_receipt(self):
        with tempfile.TemporaryDirectory() as td:
            self._write_receipt(pathlib.Path(td))
            fetch_skia.validate_windows_arm64_toolchain_receipt(pathlib.Path(td))

    def test_rejects_unknown_toolchain_fields(self):
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            self._write_receipt(root, msvc_toolset_version="unknown")
            with self.assertRaisesRegex(ValueError, "unproven MSVC/STL provenance"):
                fetch_skia.validate_windows_arm64_toolchain_receipt(root)

    def test_rejects_missing_receipt(self):
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaisesRegex(ValueError, "missing.*msvc-toolchain"):
                fetch_skia.validate_windows_arm64_toolchain_receipt(pathlib.Path(td))

    def test_cold_cache_is_not_valid_rather_than_an_error(self):
        # The keyed-cache path asks cache_generation_valid() before anything is
        # downloaded; a cold generation must read as "fetch it", not raise.
        with tempfile.TemporaryDirectory() as td:
            dest = pathlib.Path(td) / "windows-arm64-generation"
            self.assertFalse(
                fetch_skia.cache_generation_valid(dest, "windows-arm64", "a" * 64))

    def test_warm_generation_with_unproven_receipt_is_not_valid(self):
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            self._write_receipt(root, msvc_toolset_version="unknown")
            self.assertFalse(
                fetch_skia.cache_generation_valid(root, "windows-arm64", "a" * 64))


class CachePublicationLock(unittest.TestCase):
    def test_live_owner_times_out_bounded(self):
        with _in_tempdir() as td:
            dest = td / "cache" / "skia-build"
            with fetch_skia.cache_lock(str(dest), 1):
                with self.assertRaises(TimeoutError):
                    with fetch_skia.cache_lock(str(dest), 0.05):
                        pass

    def test_dead_same_host_owner_is_recovered(self):
        with _in_tempdir() as td:
            dest = td / "cache" / "skia-build"
            lock = dest.parent / ".skia-build.fetch.lock"
            lock.mkdir(parents=True)
            (lock / "owner.json").write_text(json.dumps({
                "pid": 999_999_999,
                "host": fetch_skia.socket.gethostname(),
                "dest": str(dest),
            }))
            with fetch_skia.cache_lock(str(dest), 1):
                self.assertTrue(lock.is_dir())
            self.assertFalse(lock.exists())

    def test_waiter_rechecks_published_stamp_and_skips_download(self):
        with _in_tempdir() as td:
            source = td / "skia.zip"
            sha = _make_zip(
                source, {
                    "build/mac-gpu/lib/Release/libskia.a": b"shared",
                    "build/mac-gpu/lib/Release/libdawn_combined.a": b"dawn",
                }
            )
            _write_manifest(td, f"file://{source.as_posix()}", sha, "mac-arm64")
            argv = ["fetch", "darwin-arm64", "--dest", str(td / "shared"),
                    "--cache-lock-timeout", "1"]
            self.assertEqual(fetch_skia.main(argv), 0)
            source.unlink()
            self.assertEqual(fetch_skia.main(argv), 0)


class ImmutableKeyedCache(unittest.TestCase):
    def _asset(self, root: pathlib.Path, payload: bytes) -> tuple[pathlib.Path, str]:
        source = root / f"skia-{payload.decode()}.zip"
        sha = _make_zip(
            source, {
                "build/mac-gpu/lib/Release/libskia.a": payload,
                "build/mac-gpu/lib/Release/libdawn_combined.a": b"dawn-" + payload,
                "build/include/include/core/SkTypes.h": b"header-" + payload,
            }
        )
        _write_manifest(root, f"file://{source.as_posix()}", sha, "mac-arm64")
        return source, sha

    def test_candidate_fetch_uses_only_its_keyed_generation(self):
        with _in_tempdir() as td:
            candidate_zip, candidate_sha = self._asset(td, b"candidate")
            _, active_sha = self._asset(td, b"active")
            record_path = td / fetch_skia.CANDIDATE_RECORD
            candidate_url = (
                "https://github.com/danielraffel/skia-builder/releases/download/"
                "chrome/m161-attested.3/skia-build-mac-universal-gpu-release.zip"
            )
            record = {"schema": 1, "skia": {
                "release_tag": "chrome/m161-attested.3", "skia_commit": fetch_skia.CANDIDATE_SKIA_COMMIT, "built_dawn": fetch_skia.CANDIDATE_DAWN_COMMIT,
                "release_assets": {"mac-arm64": {"url": candidate_url, "sha256": candidate_sha}},
            }}
            root = td / "cache"
            expected_candidate_sha = fetch_skia.CANDIDATE_ASSET_SHA256["mac-arm64"]
            fetch_skia.CANDIDATE_ASSET_SHA256["mac-arm64"] = candidate_sha
            argv = ["fetch", "darwin-arm64", "--cache-root", str(root)]
            candidate_argv = argv + ["--candidate-m161"]
            self.assertEqual(fetch_skia.main(candidate_argv + ["--print-cache-dest"]), 1)
            record_path.write_text(json.dumps(record), encoding="utf-8")
            self.assertEqual(fetch_skia.main(argv), 0)

            def download(url, path, expected):
                self.assertEqual((url, expected), (candidate_url, candidate_sha))
                path.write_bytes(candidate_zip.read_bytes())
                return hashlib.sha256(path.read_bytes()).hexdigest()

            with mock.patch.object(fetch_skia, "obtain_release_asset", side_effect=download) as obtain:
                self.assertEqual(fetch_skia.main(candidate_argv), 0)
                obtain.assert_called_once()
            for sha, payload in ((active_sha, b"active"), (candidate_sha, b"candidate")):
                dest = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)
                self.assertTrue(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))
                self.assertEqual(fetch_skia.expected_library_path("darwin-arm64", str(dest)).read_bytes(), payload)
            record["skia"]["release_assets"]["mac-arm64"]["sha256"] = active_sha
            record["skia"]["release_tag"] = "chrome/m158"
            record_path.write_text(json.dumps(record), encoding="utf-8")
            self.assertEqual(fetch_skia.main(candidate_argv), 1)
            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64", "--candidate-m161"]), 2)
            record_path.write_text('{"schema": 0, ' + json.dumps(record)[1:], encoding="utf-8")
            fetch_skia.CANDIDATE_ASSET_SHA256["mac-arm64"] = expected_candidate_sha
            with self.assertRaisesRegex(ValueError, "duplicate candidate field"):
                fetch_skia.candidate_renderer("darwin-arm64", td)

    def test_platform_and_asset_sha_select_immutable_generation(self):
        a = fetch_skia.keyed_cache_dest("/cache", "darwin-arm64", "a" * 64)
        b = fetch_skia.keyed_cache_dest("/cache", "darwin-arm64", "b" * 64)
        c = fetch_skia.keyed_cache_dest("/cache", "linux-x64", "a" * 64)
        self.assertNotEqual(a, b)
        self.assertNotEqual(a, c)
        self.assertTrue(a.name.endswith("-receipt-v3"))
        self.assertTrue(
            a.name.endswith(f"-receipt-v{fetch_skia.RECEIPT_SCHEMA_VERSION}")
        )

    def test_valid_warm_generation_does_not_take_publication_lock(self):
        with mock.patch.object(
            fetch_skia, "cache_generation_valid", return_value=True
        ), mock.patch.object(
            fetch_skia, "cache_lock", side_effect=AssertionError("lock acquired")
        ):
            self.assertEqual(
                fetch_skia.publish_keyed_cache(
                    "darwin-arm64", "/cache", 1.0, "a" * 64
                ),
                0,
            )

    def test_private_stage_is_atomically_published_and_removed(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"v1")
            root = td / "cache"
            rc = fetch_skia.main(["fetch", "darwin-arm64", "--cache-root", str(root),
                                  "--cache-lock-timeout", "1"])
            self.assertEqual(rc, 0)
            dest = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)
            self.assertTrue(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))
            self.assertEqual(list(root.glob(".*.staging-*")), [])

    def test_publishes_android_arm64_v8a_archives(self):
        self._assert_android_archives_published("android-arm64-v8a", "android-gpu")

    def test_publishes_android_x86_64_archives(self):
        self._assert_android_archives_published("android-x86_64", "android-gpu-x86_64")

    def _assert_android_archives_published(self, platform: str, platform_dir: str):
        with _in_tempdir() as td:
            source = td / "android.zip"
            release = pathlib.PurePosixPath("build", platform_dir, "lib", "Release")
            skia = release / "libskia.a"
            dawn = release / "libdawn_combined.a"
            sidecars = {
                "legal-manifest.json": b"legal",
                "ndk-toolchain.json": b"ndk",
                "provenance-attestation.json": b"attestation",
            }
            sha = _make_zip(source, {
                skia.as_posix(): b"skia",
                dawn.as_posix(): b"dawn",
                **sidecars,
            })
            _write_manifest(td, source.as_uri(), sha, platform)
            cache_root = td / "cache"

            self.assertEqual(
                fetch_skia.main(["fetch", platform, "--cache-root", str(cache_root),
                                 "--cache-lock-timeout", "1"]),
                0,
            )
            dest = fetch_skia.keyed_cache_dest(str(cache_root), platform, sha)
            self.assertTrue(fetch_skia.cache_generation_valid(dest, platform, sha))
            self.assertEqual(fetch_skia.expected_library_path(platform, str(dest)), dest / skia)
            self.assertEqual(fetch_skia.expected_dawn_library_path(platform, str(dest)), dest / dawn)
            self.assertEqual((dest / skia).read_bytes(), b"skia")
            self.assertEqual((dest / dawn).read_bytes(), b"dawn")
            for name, payload in sidecars.items():
                self.assertEqual((dest / name).read_bytes(), payload)

    def test_stronger_receipt_generation_publishes_beside_legacy_v2(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"format-v2")
            root = td / "cache"
            legacy = root / f"darwin-arm64-{sha}-receipt-v2"
            legacy.mkdir(parents=True)
            sentinel = legacy / "legacy-generation"
            sentinel.write_text("retained", encoding="utf-8")

            self.assertEqual(
                fetch_skia.main([
                    "fetch", "darwin-arm64", "--cache-root", str(root),
                    "--cache-lock-timeout", "1",
                ]),
                0,
            )

            current = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)
            self.assertTrue(fetch_skia.cache_generation_valid(current, "darwin-arm64", sha))
            self.assertEqual(sentinel.read_text(encoding="utf-8"), "retained")

    def test_pin_rotation_retains_old_generation_and_publishes_new(self):
        with _in_tempdir() as td:
            _, sha1 = self._asset(td, b"v1")
            root = td / "cache"
            argv = ["fetch", "darwin-arm64", "--cache-root", str(root),
                    "--cache-lock-timeout", "1"]
            self.assertEqual(fetch_skia.main(argv), 0)
            old = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha1)
            _, sha2 = self._asset(td, b"v2")
            self.assertEqual(fetch_skia.main(argv), 0)
            new = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha2)
            self.assertTrue(old.is_dir())
            self.assertTrue(new.is_dir())
            self.assertEqual(
                (old / "build/mac-gpu/lib/Release/libskia.a").read_bytes(), b"v1"
            )
            self.assertEqual(
                (new / "build/mac-gpu/lib/Release/libskia.a").read_bytes(), b"v2"
            )

    def test_two_cold_publishers_converge_on_one_complete_generation(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"concurrent")
            root = td / "cache"
            argv = [sys.executable, str(SCRIPT), "darwin-arm64", "--cache-root",
                    str(root), "--cache-lock-timeout", "5"]
            first = subprocess.Popen(argv, cwd=td, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True)
            second = subprocess.Popen(argv, cwd=td, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True)
            first_out, first_err = first.communicate(timeout=10)
            second_out, second_err = second.communicate(timeout=10)
            self.assertEqual(first.returncode, 0, first_err + first_out)
            self.assertEqual(second.returncode, 0, second_err + second_out)
            dest = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)
            self.assertTrue(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))
            self.assertEqual(len([p for p in root.iterdir() if not p.name.startswith(".")]), 1)

    def test_invalid_existing_immutable_generation_is_not_mutated(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"valid")
            root = td / "cache"
            dest = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)
            dest.mkdir(parents=True)
            sentinel = dest / "do-not-mutate"
            sentinel.write_text("retained")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                rc = fetch_skia.main([
                    "fetch", "darwin-arm64", "--cache-root", str(root),
                    "--cache-lock-timeout", "1",
                ])
            self.assertEqual(rc, 1)
            self.assertEqual(sentinel.read_text(), "retained")
            self.assertIn("Move that exact generation aside", errors.getvalue())

    def test_checkout_build_symlink_seals_resolved_provider_bytes(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"linked")
            shared_build = td / "shared-build"
            shared_build.mkdir()
            dest = td / "checkout-provider"
            dest.mkdir()
            (dest / "build").symlink_to(shared_build, target_is_directory=True)

            self.assertEqual(
                fetch_skia.main(["fetch", "darwin-arm64", "--dest", str(dest)]),
                0,
            )
            self.assertTrue(
                fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha)
            )
            receipt = json.loads(
                (dest / fetch_skia.GENERATION_RECEIPT).read_text(encoding="utf-8")
            )
            self.assertIn(
                "build/mac-gpu/lib/Release/libskia.a",
                {entry["path"] for entry in receipt["files"]},
            )

    def test_stale_receipt_temporary_is_excluded_from_next_seal(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"interrupted")
            dest = td / "provider"
            self.assertEqual(
                fetch_skia.main(["fetch", "darwin-arm64", "--dest", str(dest)]),
                0,
            )
            receipt = dest / fetch_skia.GENERATION_RECEIPT
            receipt.unlink()
            temporary = dest / (fetch_skia.GENERATION_RECEIPT + ".tmp")
            temporary.write_text("stale partial receipt", encoding="utf-8")

            fetch_skia.write_generation_receipt(dest, "darwin-arm64", sha)

            self.assertFalse(temporary.exists())
            self.assertTrue(
                fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha)
            )
            payload = json.loads(receipt.read_text(encoding="utf-8"))["files"]
            self.assertNotIn(
                fetch_skia.GENERATION_RECEIPT + ".tmp",
                {entry["path"] for entry in payload},
            )

    def test_generation_receipt_order_is_host_independent(self):
        entries = [
            {"path": "build/include/core/SkBlender.h", "sha256": "b", "size": 1},
            {"path": "build/include/core/SkBlendMode.h", "sha256": "a", "size": 1},
        ]
        windows_order = sorted(
            entries,
            key=lambda item: pathlib.PureWindowsPath(str(item["path"])),
        )
        self.assertEqual(
            [str(item["path"]) for item in windows_order],
            [
                "build/include/core/SkBlender.h",
                "build/include/core/SkBlendMode.h",
            ],
        )

        canonical = fetch_skia._canonical_generation_payload(windows_order)

        self.assertEqual(
            [str(item["path"]) for item in canonical],
            [
                "build/include/core/SkBlendMode.h",
                "build/include/core/SkBlender.h",
            ],
        )

    def test_generation_rejects_missing_dawn_archive(self):
        with _in_tempdir() as td:
            sha = "a" * 64
            dest = fetch_skia.keyed_cache_dest(str(td), "darwin-arm64", sha)
            lib = fetch_skia.expected_library_path("darwin-arm64", str(dest))
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"skia")
            (dest / ".skia-asset-sha256").write_text(sha)
            self.assertFalse(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))

    def test_generation_rejects_nonempty_library_or_header_mutation(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"sealed")
            root = td / "cache"
            argv = ["fetch", "darwin-arm64", "--cache-root", str(root),
                    "--cache-lock-timeout", "1"]
            self.assertEqual(fetch_skia.main(argv), 0)
            dest = fetch_skia.keyed_cache_dest(str(root), "darwin-arm64", sha)

            library = fetch_skia.expected_library_path("darwin-arm64", str(dest))
            original_library = library.read_bytes()
            library.write_bytes(b"X" * len(original_library))
            self.assertFalse(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))
            library.write_bytes(original_library)

            header = dest / "build/include/include/core/SkTypes.h"
            original_header = header.read_bytes()
            header.write_bytes(b"Y" * len(original_header))
            self.assertFalse(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))
            self.assertEqual(fetch_skia.main(argv), 1)

    def test_rewritten_receipt_cannot_bless_mutated_provider(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"archive-anchored")
            dest = td / "provider"
            self.assertEqual(
                fetch_skia.main(["fetch", "darwin-arm64", "--dest", str(dest)]), 0
            )
            library = fetch_skia.expected_library_path("darwin-arm64", str(dest))
            library.write_bytes(b"attacker-replacement")
            # Simulate a cache writer regenerating the adjacent mutable receipt.
            with self.assertRaisesRegex(ValueError, "differs from authenticated"):
                fetch_skia.write_generation_receipt(dest, "darwin-arm64", sha)
            self.assertFalse(
                fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha)
            )

    def test_direct_warm_hit_rejects_missing_dawn_and_repairs(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"repair")
            dest = td / "baked"
            skia = fetch_skia.expected_library_path("darwin-arm64", str(dest))
            skia.parent.mkdir(parents=True)
            skia.write_bytes(b"skia-only")
            (dest / ".skia-asset-sha256").write_text(sha)
            self.assertEqual(
                fetch_skia.main(["fetch", "darwin-arm64", "--dest", str(dest)]), 0
            )
            self.assertTrue(
                fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha)
            )

    def test_archive_path_traversal_is_rejected_before_writing(self):
        with _in_tempdir() as td:
            source = td / "malicious.zip"
            sha = _make_zip(
                source,
                {
                    "build/mac-gpu/lib/Release/libskia.a": b"skia",
                    "../../outside-cache": b"escaped",
                },
            )
            _write_manifest(td, f"file://{source.as_posix()}", sha, "mac-arm64")
            rc = fetch_skia.main(
                ["fetch", "darwin-arm64", "--dest", str(td / "cache")]
            )
            self.assertEqual(rc, 1)
            self.assertFalse((td / "outside-cache").exists())

    def test_validate_only_accepts_complete_and_rejects_partial_destination(self):
        with _in_tempdir() as td:
            _, sha = self._asset(td, b"validated")
            dest = td / "release-bundle"
            self.assertEqual(
                fetch_skia.main(["fetch", "darwin-arm64", "--dest", str(dest)]), 0
            )
            self.assertEqual(
                fetch_skia.main(
                    ["fetch", "darwin-arm64", "--dest", str(dest), "--validate-only"]
                ),
                0,
            )
            dawn = fetch_skia.expected_dawn_library_path("darwin-arm64", str(dest))
            assert dawn is not None
            dawn.unlink()
            self.assertEqual(
                fetch_skia.main(
                    ["fetch", "darwin-arm64", "--dest", str(dest), "--validate-only"]
                ),
                1,
            )

    def test_generation_rejects_lfs_pointer_archive(self):
        with _in_tempdir() as td:
            sha = "b" * 64
            dest = fetch_skia.keyed_cache_dest(str(td), "darwin-arm64", sha)
            skia = fetch_skia.expected_library_path("darwin-arm64", str(dest))
            dawn = fetch_skia.expected_dawn_library_path("darwin-arm64", str(dest))
            skia.parent.mkdir(parents=True)
            skia.write_text("version https://git-lfs.github.com/spec/v1\n")
            assert dawn is not None
            dawn.write_bytes(b"dawn")
            (dest / ".skia-asset-sha256").write_text(sha)
            self.assertFalse(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))

    def test_ios_device_arm64_keeps_arch_subdir(self):
        # Device + simulator zips share build/ios-gpu/, so the arch subdir
        # under Release/ must be preserved (not flattened).
        p = fetch_skia.expected_library_path("ios-device-arm64")
        self.assertEqual(
            str(p),
            "external/skia-build/build/ios-gpu/lib/Release/device-arm64/libskia.a",
        )

    def test_ios_simulator_keeps_arch_subdir(self):
        # The fat simulator zip ships both simulator-arm64 and
        # simulator-x86_64; the sanity-check target is the arm64 slice.
        p = fetch_skia.expected_library_path("ios-simulator-arm64-x86_64")
        self.assertEqual(
            str(p),
            "external/skia-build/build/ios-gpu/lib/Release/simulator-arm64/libskia.a",
        )


class IosMatrixRegistration(unittest.TestCase):
    """iOS matrix slices must be wired and arch-preserving."""

    def test_ios_keys_present_in_matrix_map(self):
        self.assertIn("ios-device-arm64", fetch_skia.MATRIX_TO_MANIFEST)
        self.assertIn(
            "ios-simulator-arm64-x86_64", fetch_skia.MATRIX_TO_MANIFEST
        )

    def test_ios_keys_in_preserve_set(self):
        # The flatten step would collide device-arm64 / simulator-arm64
        # / simulator-x86_64 libskia.a copies into one Release/ dir.
        self.assertIn(
            "ios-device-arm64", fetch_skia._PRESERVE_ARCH_SUBDIR
        )
        self.assertIn(
            "ios-simulator-arm64-x86_64",
            fetch_skia._PRESERVE_ARCH_SUBDIR,
        )


class UnknownMatrixPlatform(unittest.TestCase):
    def test_missing_platform_argument_returns_usage_error(self):
        with _in_tempdir():
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = fetch_skia.main(["fetch_skia_for_release.py"])

        self.assertEqual(rc, 2)
        self.assertIn("usage:", err.getvalue())

    def test_returns_zero_with_warning(self):
        with _in_tempdir():
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "amiga-68k"]
                )

        self.assertEqual(rc, 0)
        self.assertIn("unknown matrix platform", err.getvalue())


class ManifestValidation(unittest.TestCase):
    def test_missing_manifest_fails_for_known_platform(self):
        with _in_tempdir():
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )
        self.assertEqual(rc, 1)

    def test_manifest_without_skia_dependency_fails(self):
        with _in_tempdir() as td:
            (td / "tools" / "deps").mkdir(parents=True)
            (td / "tools" / "deps" / "manifest.json").write_text(
                json.dumps({"dependencies": [{"name": "Other"}]}),
                encoding="utf-8",
            )

            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )

        self.assertEqual(rc, 1)

    def test_known_platform_without_asset_skips(self):
        with _in_tempdir() as td:
            (td / "tools" / "deps").mkdir(parents=True)
            manifest = {
                "dependencies": [
                    {
                        "name": "Skia",
                        "determinism": {"release_assets": {}},
                    }
                ]
            }
            (td / "tools" / "deps" / "manifest.json").write_text(
                json.dumps(manifest), encoding="utf-8"
            )

            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "windows-arm64"]
            )

        self.assertEqual(rc, 0)

    def test_known_platform_without_asset_reports_matrix_and_manifest_key(self):
        with _in_tempdir() as td:
            (td / "tools" / "deps").mkdir(parents=True)
            manifest = {
                "dependencies": [
                    {
                        "name": "Skia",
                        "determinism": {"release_assets": {}},
                    }
                ]
            }
            (td / "tools" / "deps" / "manifest.json").write_text(
                json.dumps(manifest), encoding="utf-8"
            )

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "windows-arm64"]
                )

        self.assertEqual(rc, 0)
        self.assertIn("matrix=windows-arm64", out.getvalue())
        self.assertIn("manifest key 'win-arm64'", out.getvalue())


class FlatLayoutSucceeds(unittest.TestCase):
    """Pre-m144 layout: libs flat under Release/ (no arch subdir)."""

    def test_darwin_arm64_flat(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/libskia.a": b"skia-flat",
                "build/include/include/core/SkCanvas.h": b"// header",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )
            self.assertEqual(rc, 0)
            expected = (
                td
                / "external/skia-build/build/mac-gpu/lib/Release/libskia.a"
            )
            self.assertTrue(expected.is_file())
            self.assertEqual(expected.read_bytes(), b"skia-flat")
            self.assertFalse((td / "skia-release-asset.zip").exists())


class ArchSubdirLayoutFlattens(unittest.TestCase):
    """chrome/m144 layout: libs under Release/<arch>/. Must flatten."""

    def test_darwin_arm64_arch_subdir(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                # Arch-subdir layout — what skia-builder chrome/m144 ships.
                "build/mac-gpu/lib/Release/arm64/libskia.a": b"skia-arch",
                "build/mac-gpu/lib/Release/arm64/libdawn_combined.a": b"dawn-arch",
                "build/mac-gpu/lib/Release/arm64/libskparagraph.a": b"para-arch",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )
            self.assertEqual(rc, 0, "fetch must succeed on arch-subdir layout")
            release_dir = (
                td / "external/skia-build/build/mac-gpu/lib/Release"
            )
            # Libs were flattened up from arm64/.
            for lib in ("libskia.a", "libdawn_combined.a", "libskparagraph.a"):
                self.assertTrue(
                    (release_dir / lib).is_file(),
                    f"{lib} should be flattened into Release/",
                )
            # arm64/ subdir was removed once emptied.
            self.assertFalse(
                (release_dir / "arm64").exists(),
                "arm64/ subdir should be removed after flatten",
            )

    def test_arch_subdir_with_nested_dir_keeps_nonempty_dir(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/arm64/libskia.a": b"skia-arch",
                "build/mac-gpu/lib/Release/arm64/obj/keep.txt": b"keep",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )

            self.assertEqual(rc, 0)
            release_dir = (
                td / "external/skia-build/build/mac-gpu/lib/Release"
            )
            self.assertTrue((release_dir / "libskia.a").is_file())
            self.assertTrue((release_dir / "arm64" / "obj" / "keep.txt").is_file())

    def test_linux_x64_arch_subdir(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-linux.zip"
            payload = {
                "build/linux-gpu/lib/Release/x64/libskia.a": b"linux-skia",
                "build/linux-gpu/lib/Release/x64/libdawn_combined.a": b"linux-dawn",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "linux-x64"
            )
            rc = fetch_skia.main(["fetch_skia_for_release.py", "linux-x64"])
            self.assertEqual(rc, 0)
            expected = (
                td
                / "external/skia-build/build/linux-gpu/lib/Release/libskia.a"
            )
            self.assertTrue(expected.is_file())
            self.assertEqual(expected.read_bytes(), b"linux-skia")

    def test_windows_x64_arch_subdir_with_cp1252_stdout(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-win.zip"
            payload = {
                "build/win-gpu/lib/Release/x64/skia.lib": b"windows-skia",
                "build/win-gpu/lib/Release/x64/skparagraph.lib": b"windows-para",
                # WindowsPath sorts these case-insensitively, unlike ZIP member
                # strings. The receipt must still match after x64 flattening.
                "build/include/include/core/SkBlendMode.h": b"blend-mode",
                "build/include/include/core/SkBlender.h": b"blender",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "win-x64"
            )

            with contextlib.redirect_stdout(_EncodingCheckedStream()):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "windows-x64"]
                )

            self.assertEqual(rc, 0)
            release_dir = (
                td / "external/skia-build/build/win-gpu/lib/Release"
            )
            self.assertEqual((release_dir / "skia.lib").read_bytes(), b"windows-skia")
            self.assertEqual(
                (release_dir / "skparagraph.lib").read_bytes(), b"windows-para"
            )

    def test_arch_subdir_does_not_clobber_existing_flat_file(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/arm64/libskia.a": b"arch-copy",
                "build/mac-gpu/lib/Release/libdawn_combined.a": b"already-flat",
                "build/mac-gpu/lib/Release/arm64/libdawn_combined.a": b"dawn",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )

            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )

            self.assertEqual(rc, 0)
            release_dir = (
                td / "external/skia-build/build/mac-gpu/lib/Release"
            )
            self.assertEqual((release_dir / "libskia.a").read_bytes(), b"arch-copy")
            self.assertEqual(
                (release_dir / "libdawn_combined.a").read_bytes(), b"already-flat"
            )
            self.assertTrue((release_dir / "arm64" / "libdawn_combined.a").is_file())

    def test_flat_expected_library_disables_all_arch_flattening(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/libskia.a": b"flat-skia",
                "build/mac-gpu/lib/Release/libdawn_combined.a": b"flat-dawn",
                "build/mac-gpu/lib/Release/arm64/libskparagraph.a": b"arch-paragraph",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")

            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 0)
            dest = td / "external/skia-build"
            release_dir = dest / "build/mac-gpu/lib/Release"
            self.assertEqual((release_dir / "libskia.a").read_bytes(), b"flat-skia")
            self.assertEqual(
                (release_dir / "arm64/libskparagraph.a").read_bytes(), b"arch-paragraph"
            )
            self.assertTrue(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))

    def test_arch_subdir_with_only_duplicate_flat_file_leaves_subdir(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/libskia.a": b"already-flat",
                "build/mac-gpu/lib/Release/arm64/libskia.a": b"duplicate",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )

            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )

            self.assertEqual(rc, 0)
            release_dir = (
                td / "external/skia-build/build/mac-gpu/lib/Release"
            )
            self.assertEqual((release_dir / "libskia.a").read_bytes(), b"already-flat")
            self.assertTrue((release_dir / "arm64" / "libskia.a").is_file())

    def test_empty_arch_subdir_is_removed_before_missing_lib_error(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/arm64/": b"",
                "build/mac-gpu/lib/Release/README.txt": b"no libs here",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )

            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )

            self.assertEqual(rc, 1)
            release_dir = (
                td / "external/skia-build/build/mac-gpu/lib/Release"
            )
            self.assertFalse((release_dir / "arm64").exists())


class MissingLibFails(unittest.TestCase):
    """Zip without libs anywhere must still surface a clear error."""

    def test_no_lib_anywhere(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-empty.zip"
            payload = {
                "build/mac-gpu/lib/Release/README.txt": b"no libs here",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )
            self.assertEqual(rc, 1, "missing libskia.a must exit non-zero")

    def test_no_lib_prints_directory_listing(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-empty.zip"
            payload = {
                "build/mac-gpu/lib/Release/README.txt": b"no libs here",
            }
            sha = _make_zip(zip_path, payload)
            _write_manifest(
                td, f"file://{zip_path.as_posix()}", sha, "mac-arm64"
            )

            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "darwin-arm64"]
                )

        self.assertEqual(rc, 1)
        self.assertIn(
            "expected materialized Skia/Dawn archives not found", err.getvalue()
        )
        self.assertIn("README.txt", err.getvalue())


class Sha256MismatchFails(unittest.TestCase):
    def test_bad_sha(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-mac.zip"
            payload = {
                "build/mac-gpu/lib/Release/arm64/libskia.a": b"skia-arch",
            }
            _ = _make_zip(zip_path, payload)
            _write_manifest(
                td,
                f"file://{zip_path.as_posix()}",
                "0" * 64,  # deliberately wrong
                "mac-arm64",
            )
            rc = fetch_skia.main(
                ["fetch_skia_for_release.py", "darwin-arm64"]
            )
            self.assertEqual(rc, 1, "sha256 mismatch must fail")


class PrivateArchiveCleanup(unittest.TestCase):
    def assert_no_private_archive(self, root: pathlib.Path) -> None:
        self.assertEqual(list(root.glob(".skia-release-asset-*.zip")), [])

    def test_network_failure_unlinks_unique_archive(self):
        with _in_tempdir() as td:
            _write_manifest(td, "https://example.invalid/skia.zip", "0" * 64,
                            "mac-arm64")
            with mock.patch.object(fetch_skia.urllib.request, "urlopen",
                                   side_effect=OSError("network dropped")):
                with self.assertRaisesRegex(OSError, "network dropped"):
                    fetch_skia.main(["fetch", "darwin-arm64"])
            self.assert_no_private_archive(td)

    def test_invalid_zip_unlinks_unique_archive(self):
        with _in_tempdir() as td:
            source = td / "not-a-zip.bin"
            source.write_bytes(b"not a zip")
            sha = hashlib.sha256(source.read_bytes()).hexdigest()
            _write_manifest(td, f"file://{source.as_posix()}", sha, "mac-arm64")
            with self.assertRaises(zipfile.BadZipFile):
                fetch_skia.main(["fetch", "darwin-arm64"])
            self.assert_no_private_archive(td)

    def test_extraction_failure_unlinks_unique_archive(self):
        with _in_tempdir() as td:
            source = td / "skia.zip"
            sha = _make_zip(
                source, {"build/mac-gpu/lib/Release/libskia.a": b"skia"}
            )
            _write_manifest(td, f"file://{source.as_posix()}", sha, "mac-arm64")
            original_open = zipfile.ZipFile.open

            def fail_member_open(self, name, *args, **kwargs):
                if not isinstance(name, str):
                    raise OSError("extract failed")
                return original_open(self, name, *args, **kwargs)

            with mock.patch.object(fetch_skia.zipfile.ZipFile, "open",
                                   new=fail_member_open):
                with self.assertRaisesRegex(OSError, "extract failed"):
                    fetch_skia.main(["fetch", "darwin-arm64"])
            self.assert_no_private_archive(td)

    def test_late_validation_failure_unlinks_unique_archive(self):
        with _in_tempdir() as td:
            source = td / "skia.zip"
            sha = _make_zip(
                source, {"build/mac-gpu/lib/Release/README.txt": b"no library"}
            )
            _write_manifest(td, f"file://{source.as_posix()}", sha, "mac-arm64")
            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 1)
            self.assert_no_private_archive(td)


class IdempotencyStamp(unittest.TestCase):
    """The `.skia-asset-sha256` stamp prevents stale cached Skia.

    A self-hosted CI runner checks out `clean: false`, so a prior fetch's
    `external/skia-build/` persists. The fetch must be skipped when the
    on-disk Skia matches the pinned asset, but MUST re-run when the
    manifest pin changes — a stale local libskia.a silently shadowing a
    new pin is exactly the non-reproducibility bug the stamp prevents.
    """

    def test_first_run_writes_stamp(self):
        with _in_tempdir() as td:
            zip_path = td / "skia.zip"
            sha = _make_zip(
                zip_path, {"build/mac-gpu/lib/Release/libskia.a": b"skia-v1"}
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")

            rc = fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"])

            self.assertEqual(rc, 0)
            stamp = td / "external/skia-build/.skia-asset-sha256"
            self.assertTrue(stamp.is_file(), "fetch must write the stamp")
            self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha)

    def test_second_run_skips_download_when_stamp_matches(self):
        with _in_tempdir() as td:
            zip_path = td / "skia.zip"
            sha = _make_zip(
                zip_path, {"build/mac-gpu/lib/Release/libskia.a": b"skia-v1"}
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")
            self.assertEqual(
                fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"]), 0
            )

            # Delete the asset source — a download attempt would now fail.
            # A correct skip leaves rc == 0.
            zip_path.unlink()
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "darwin-arm64"]
                )

            self.assertEqual(rc, 0, "matching stamp must skip the download")
            self.assertIn("skipping download", out.getvalue())

    def test_pin_change_forces_refetch(self):
        with _in_tempdir() as td:
            zip_v1 = td / "skia-v1.zip"
            sha_v1 = _make_zip(
                zip_v1, {"build/mac-gpu/lib/Release/libskia.a": b"skia-v1"}
            )
            _write_manifest(
                td, f"file://{zip_v1.as_posix()}", sha_v1, "mac-arm64"
            )
            self.assertEqual(
                fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"]), 0
            )
            lib = td / "external/skia-build/build/mac-gpu/lib/Release/libskia.a"
            self.assertEqual(lib.read_bytes(), b"skia-v1")

            # Bump the manifest pin to a different asset.
            zip_v2 = td / "skia-v2.zip"
            sha_v2 = _make_zip(
                zip_v2,
                {"build/mac-gpu/lib/Release/libskia.a": b"skia-v2-different"},
            )
            self.assertNotEqual(sha_v1, sha_v2)
            _write_manifest(
                td, f"file://{zip_v2.as_posix()}", sha_v2, "mac-arm64"
            )

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "darwin-arm64"]
                )

            self.assertEqual(rc, 0)
            self.assertEqual(
                lib.read_bytes(),
                b"skia-v2-different",
                "stale Skia must be replaced when the manifest pin changes",
            )
            stamp = td / "external/skia-build/.skia-asset-sha256"
            self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha_v2)

    def test_pin_change_replaces_flat_library_with_new_arch_library(self):
        with _in_tempdir() as td:
            zip_v1 = td / "skia-v1.zip"
            sha_v1 = _make_zip(
                zip_v1,
                {
                    "build/mac-gpu/lib/Release/libskia.a": b"old-flat",
                    "build/mac-gpu/lib/Release/libdawn_combined.a": b"old-dawn",
                },
            )
            _write_manifest(td, f"file://{zip_v1.as_posix()}", sha_v1, "mac-arm64")
            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 0)

            zip_v2 = td / "skia-v2.zip"
            sha_v2 = _make_zip(
                zip_v2,
                {
                    "build/mac-gpu/lib/Release/arm64/libskia.a": b"new-arch",
                    "build/mac-gpu/lib/Release/arm64/libdawn_combined.a": b"new-dawn",
                },
            )
            _write_manifest(td, f"file://{zip_v2.as_posix()}", sha_v2, "mac-arm64")
            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 0)

            release = td / "external/skia-build/build/mac-gpu/lib/Release"
            self.assertEqual((release / "libskia.a").read_bytes(), b"new-arch")
            self.assertEqual((release / "libdawn_combined.a").read_bytes(), b"new-dawn")
            self.assertFalse((release / "arm64").exists())

    def test_direct_refetch_preserves_checkout_metadata_outside_archive_roots(self):
        with _in_tempdir() as td:
            dest = td / "external/skia-build"
            tracked_version = dest / "VERSION.md"
            tracked_header = dest / "include/core/SkTypes.h"
            tracked_version.parent.mkdir(parents=True)
            tracked_header.parent.mkdir(parents=True)
            tracked_version.write_text("tracked version\n", encoding="utf-8")
            tracked_header.write_text("tracked header\n", encoding="utf-8")
            stale = dest / "build/old-gpu/lib/Release/libstale.a"
            stale.parent.mkdir(parents=True)
            stale.write_bytes(b"stale")

            zip_path = td / "skia.zip"
            sha = _make_zip(
                zip_path,
                {"build/mac-gpu/lib/Release/libskia.a": b"fresh"},
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")

            self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 0)
            self.assertEqual(tracked_version.read_text(encoding="utf-8"), "tracked version\n")
            self.assertEqual(tracked_header.read_text(encoding="utf-8"), "tracked header\n")
            self.assertFalse(stale.exists(), "the archive-owned build tree must be replaced")
            self.assertTrue(fetch_skia.cache_generation_valid(dest, "darwin-arm64", sha))

            zip_path.unlink()
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(fetch_skia.main(["fetch", "darwin-arm64"]), 0)
            self.assertIn("skipping download", out.getvalue())

    def test_missing_lib_with_stamp_refetches(self):
        with _in_tempdir() as td:
            zip_path = td / "skia.zip"
            sha = _make_zip(
                zip_path, {"build/mac-gpu/lib/Release/libskia.a": b"skia-v1"}
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")
            self.assertEqual(
                fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"]), 0
            )

            # A wiped/partial workspace: stamp survives, library is gone.
            lib = td / "external/skia-build/build/mac-gpu/lib/Release/libskia.a"
            lib.unlink()

            rc = fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"])

            self.assertEqual(rc, 0)
            self.assertTrue(
                lib.is_file(),
                "a missing library must re-fetch even when the stamp exists",
            )

    def test_missing_stamp_refetches_despite_matching_version_doc(self):
        with _in_tempdir() as td:
            zip_path = td / "skia-build-mac-arm64-gpu-release.zip"
            sha = _make_zip(
                zip_path,
                {
                    "build/mac-gpu/lib/Release/libskia.a": b"fresh-skia",
                    "build/mac-gpu/lib/Release/libdawn_combined.a": b"fresh-dawn",
                },
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")

            lib = td / fetch_skia.expected_library_path("darwin-arm64")
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"legacy-cache")
            dawn = td / fetch_skia.expected_dawn_library_path("darwin-arm64")
            dawn.write_bytes(b"legacy-dawn-cache")
            version = td / "external/skia-build/VERSION.md"
            version.write_text(
                "\n".join(
                    [
                        "## Release Asset Digests",
                        "| Asset | SHA-256 |",
                        "|-------|---------|",
                        f"| `skia-build-mac-arm64-gpu-release.zip` | `{sha}` |",
                    ]
                ),
                encoding="utf-8",
            )

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = fetch_skia.main(
                    ["fetch_skia_for_release.py", "darwin-arm64"]
                )

            self.assertEqual(rc, 0)
            stamp = td / "external/skia-build/.skia-asset-sha256"
            self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha)
            self.assertEqual(lib.read_bytes(), b"fresh-skia")
            self.assertEqual(dawn.read_bytes(), b"fresh-dawn")
            self.assertIn("without a verified asset stamp", out.getvalue())

    def test_version_doc_digest_mismatch_refetches(self):
        with _in_tempdir() as td:
            zip_path = td / "skia.zip"
            sha = _make_zip(
                zip_path, {"build/mac-gpu/lib/Release/libskia.a": b"fresh"}
            )
            _write_manifest(td, f"file://{zip_path.as_posix()}", sha, "mac-arm64")

            lib = td / fetch_skia.expected_library_path("darwin-arm64")
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"legacy-cache")
            version = td / "external/skia-build/VERSION.md"
            version.write_text(
                "| `skia.zip` | `" + ("0" * 64) + "` |\n",
                encoding="utf-8",
            )

            rc = fetch_skia.main(["fetch_skia_for_release.py", "darwin-arm64"])

            self.assertEqual(rc, 0)
            self.assertEqual(lib.read_bytes(), b"fresh")
            stamp = td / "external/skia-build/.skia-asset-sha256"
            self.assertEqual(stamp.read_text(encoding="utf-8").strip(), sha)


if __name__ == "__main__":
    # Silence the script's progress prints during tests — unittest's own
    # output is what we want to see.
    _real_stdout = sys.stdout
    sys.stdout = io.StringIO()
    try:
        result = unittest.main(verbosity=2, exit=False).result
    finally:
        sys.stdout = _real_stdout
    print(
        f"\nfetch_skia_for_release tests: "
        f"ran {result.testsRun}, "
        f"failures={len(result.failures)}, "
        f"errors={len(result.errors)}"
    )
    sys.exit(0 if result.wasSuccessful() else 1)
