#!/usr/bin/env python3
"""Configure-time Vellum resolution, end to end, with no network.

Each case configures a small LANGUAGES NONE project that includes
tools/cmake/PulpVellumResolve.cmake and then calls find_package(Vellum). The
fetch command is the real tools/scripts/bundle_vellum_sdk.py, run through this
file with its network layer (vellum_release.Fetcher) replaced by a fake that
serves releases from a fixture directory, logs every request, and goes offline
on demand. Verification, staging and the CMake precedence rules are the real
code.
"""

from __future__ import annotations

import hashlib
import io
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
# What the cases exercise, named so the script-inputs scanner can see them.
RESOLVER = ROOT / "tools/cmake/PulpVellumResolve.cmake"
LOCK_READER = ROOT / "tools/cmake/PulpVellumLock.cmake"
HELPER = ROOT / "tools/scripts/bundle_vellum_sdk.py"
RELEASE = ROOT / "tools/deps/vellum_release.py"
sys.path.insert(0, str(RELEASE.parent))
sys.path.insert(0, str(HELPER.parent))

CMAKE = os.environ.get("PULP_TEST_CMAKE") or "cmake"
# The prebuilt SDK exists only for darwin-arm64, and the fixture targets the
# host, so the cases that resolve a release run only there.
DARWIN_ARM64 = platform.system() == "Darwin" and platform.machine() == "arm64"
needs_darwin_arm64 = unittest.skipUnless(
    DARWIN_ARM64, "the fixture targets this host, and only darwin-arm64 has a prebuilt Vellum SDK")
needs_darwin = unittest.skipUnless(platform.system() == "Darwin", "CMAKE_OSX_ARCHITECTURES applies on macOS only")

PINNED, NEWER, OTHER, PRERELEASE, DRAFT = "v1.0.0", "v1.1.0", "v1.0.5", "v1.2.0", "v1.3.0"
GPU_DIGEST = "e" * 64
CANONICAL = "https://github.com/Generous-Corp/vellum/releases/download/"


# ---------------------------------------------------------------------------
# The fake network, used when this file runs as the fetch command.
# ---------------------------------------------------------------------------

def run_as_helper(fixture: Path, argv: list[str]) -> int:
    import bundle_vellum_sdk
    import vellum_release

    class FakeFetcher(vellum_release.Fetcher):
        def _log(self, what: str) -> None:
            with (fixture / "calls.log").open("a", encoding="utf-8") as log:
                log.write(what + "\n")
            if (fixture / "OFFLINE").exists():
                raise vellum_release.Refusal(f"cannot reach {what}: network is unreachable")

        def api(self, path: str):
            self._log(f"api {path}")
            if path.startswith(f"repos/{vellum_release.REPOSITORY}/releases?"):
                page = int(path.rsplit("page=", 1)[1])
                return json.loads((fixture / "releases.json").read_text(encoding="utf-8")) if page == 1 else []
            tag = path.rsplit("/", 1)[1]
            release = fixture / "releases" / tag / "release.json"
            if not release.is_file():
                raise vellum_release.Refusal(f"cannot read {path}: HTTP Error 404")
            return json.loads(release.read_text(encoding="utf-8"))

        def download(self, url: str, destination: Path) -> None:
            self._log(f"download {url}")
            tag, name = url.removeprefix(CANONICAL).split("/", 1)
            source = fixture / "releases" / tag / name
            if not source.is_file():
                raise vellum_release.Refusal(f"cannot download {url}: HTTP Error 404")
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)

    vellum_release.Fetcher = FakeFetcher  # type: ignore[misc]
    sys.argv = ["bundle_vellum_sdk.py", *argv]
    return bundle_vellum_sdk.main()


# ---------------------------------------------------------------------------
# Fixture construction.
# ---------------------------------------------------------------------------

def sdk_archive(tag: str) -> bytes:
    version = tag.removeprefix("v")
    files = {
        "sdk/lib/cmake/Vellum/VellumConfig.cmake":
            "if(NOT TARGET Vellum::Value)\n  add_library(Vellum::Value INTERFACE IMPORTED)\nendif()\n"
            f'set(Vellum_FIXTURE_TAG "{tag}")\n',
        "sdk/lib/cmake/Vellum/VellumConfigVersion.cmake":
            f'set(PACKAGE_VERSION "{version}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n',
        "sdk/share/doc/Vellum/NOTICE.md": f"Vellum {version} notice\n",
    }
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as tar:
        for name, text in files.items():
            data = text.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


def publish(fixture: Path, tag: str, *, prerelease: bool = False, draft: bool = False,
            corrupt_sums: bool = False) -> str:
    """Publish a fake release and return its SDK archive digest."""
    version = tag.removeprefix("v")
    directory = fixture / "releases" / tag
    directory.mkdir(parents=True, exist_ok=True)
    sdk_name = f"vellum-sdk-{version}-darwin-arm64.tar.gz"
    data = sdk_archive(tag)
    (directory / sdk_name).write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    listed = "0" * 64 if corrupt_sums else digest
    (directory / "SHA256SUMS").write_text(f"{listed}  {sdk_name}\n", encoding="utf-8")
    assets = [{"name": name, "size": (directory / name).stat().st_size,
               "browser_download_url": f"{CANONICAL}{tag}/{name}"}
              for name in ("SHA256SUMS", sdk_name)]
    release = {"tag_name": tag, "draft": draft, "prerelease": prerelease, "assets": assets}
    (directory / "release.json").write_text(json.dumps(release), encoding="utf-8")
    listing_path = fixture / "releases.json"
    listing = json.loads(listing_path.read_text(encoding="utf-8")) if listing_path.exists() else []
    listing.append({"tag_name": tag, "draft": draft, "prerelease": prerelease})
    listing_path.write_text(json.dumps(listing), encoding="utf-8")
    return digest


PROJECT = """cmake_minimum_required(VERSION 3.24)
project(vellum_resolve_fixture LANGUAGES NONE)
include("{resolver}")
pulp_resolve_vellum()
if(PULP_ENABLE_PULP_VELLUM)
    find_package(Vellum CONFIG REQUIRED)
    message(STATUS "FIXTURE vellum=${{Vellum_FIXTURE_TAG}} dir=${{Vellum_DIR}}")
else()
    message(STATUS "FIXTURE vellum=none")
endif()
"""


class Result:
    def __init__(self, proc: subprocess.CompletedProcess[str], calls: list[str]) -> None:
        self.code, self.output, self.calls = proc.returncode, proc.stdout + proc.stderr, calls

    def fixture_line(self) -> str:
        lines = [line for line in self.output.splitlines() if "FIXTURE " in line]
        return lines[-1].split("FIXTURE ", 1)[1] if lines else ""


class VellumResolveTests(unittest.TestCase):
    def setUp(self) -> None:
        for path in (RESOLVER, LOCK_READER, HELPER, RELEASE):
            self.assertTrue(path.is_file(), path)
        self.tmp = tempfile.TemporaryDirectory(prefix="pulp-vellum-resolve-")
        self.base = Path(self.tmp.name)
        self.fixture = self.base / "fixture"
        self.fixture.mkdir()
        self.pinned_digest = publish(self.fixture, PINNED)
        publish(self.fixture, OTHER)
        publish(self.fixture, NEWER)
        publish(self.fixture, PRERELEASE, prerelease=True)
        publish(self.fixture, DRAFT, draft=True)
        self.lock = self.base / "pulp.lock"
        self.lock.write_text(json.dumps({
            "schema": "pulp.lock.v1",
            "vellum": {
                "tag": PINNED, "sha": "a" * 40,
                "sdk_url": f"{CANONICAL}{PINNED}/vellum-sdk-1.0.0-darwin-arm64.tar.gz",
                "sdk_digest": self.pinned_digest, "gpu_runtime_digest": GPU_DIGEST,
            },
            "render_toolchain": {"lock_digest": "b" * 64},
        }, indent=2) + "\n", encoding="utf-8")
        self.project = self.base / "project"
        self.project.mkdir()
        (self.project / "CMakeLists.txt").write_text(PROJECT.format(resolver=RESOLVER.as_posix()), encoding="utf-8")
        self.sdk_root = self.base / "share-vellum"
        self.cache = self.base / "cache"
        self.builds = 0

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def calls(self) -> list[str]:
        log = self.fixture / "calls.log"
        return log.read_text(encoding="utf-8").splitlines() if log.exists() else []

    def configure(self, *args: str, build: Path | None = None, env: dict[str, str] | None = None) -> Result:
        if build is None:
            self.builds += 1
            build = self.base / f"build{self.builds}"
        before = len(self.calls())
        environment = {k: v for k, v in os.environ.items()
                       if k not in ("PULP_UI", "PULP_VELLUM", "CMAKE_PREFIX_PATH", "Vellum_DIR")}
        environment.update(PULP_VELLUM_SDK_ROOT=str(self.sdk_root), PULP_VELLUM_SDK_CACHE=str(self.cache))
        environment.update(env or {})
        fetch = f"{sys.executable};{Path(__file__).resolve()};--as-helper;{self.fixture}"
        proc = subprocess.run(
            [CMAKE, "-S", str(self.project), "-B", str(build),
             f"-DPULP_VELLUM_LOCK_FILE={self.lock}", f"-DPULP_VELLUM_FETCH_COMMAND={fetch}", *args],
            capture_output=True, text=True, encoding="utf-8", env=environment, timeout=300)
        return Result(proc, self.calls()[before:])

    def assertConfigured(self, result: Result) -> None:
        self.assertEqual(result.code, 0, result.output)

    def assertRefused(self, result: Result, *fragments: str) -> None:
        self.assertNotEqual(result.code, 0, result.output)
        for fragment in fragments:
            self.assertIn(fragment, result.output)

    # -- default -------------------------------------------------------------

    def test_nothing_requested_resolves_nothing(self) -> None:
        result = self.configure()
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        self.assertNotIn("Pulp: Vellum", result.output)
        self.assertNotIn("Pulp: no prebuilt Vellum", result.output)

    # -- pinned --------------------------------------------------------------

    @needs_darwin_arm64
    def test_pinned_fetch_is_verified_then_cached(self) -> None:
        first = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(first)
        self.assertIn(f"vellum={PINNED}", first.fixture_line())
        self.assertIn(f"download {CANONICAL}{PINNED}/SHA256SUMS", first.calls)
        self.assertIn(f"download {CANONICAL}{PINNED}/vellum-sdk-1.0.0-darwin-arm64.tar.gz", first.calls)
        self.assertNotIn("untested", first.output)
        # A fresh build directory finds the staged SDK with no network.
        second = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(second)
        self.assertIn(f"vellum={PINNED}", second.fixture_line())
        self.assertEqual(second.calls, [])

    @needs_darwin_arm64
    def test_option_alone_requests_vellum(self) -> None:
        result = self.configure("-DPULP_ENABLE_PULP_VELLUM=ON")
        self.assertConfigured(result)
        self.assertIn(f"vellum={PINNED}", result.fixture_line())

    @needs_darwin_arm64
    def test_pinned_refuses_published_checksum_that_differs_from_lock(self) -> None:
        sums = self.fixture / "releases" / PINNED / "SHA256SUMS"
        sums.write_text(sums.read_text(encoding="utf-8").replace(self.pinned_digest, "0" * 64), encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum")
        self.assertRefused(result, "pulp.lock vellum.sdk_digest")
        self.assertFalse((self.sdk_root / PINNED).exists())

    @needs_darwin_arm64
    def test_pinned_refuses_archive_that_differs_from_lock(self) -> None:
        archive = self.fixture / "releases" / PINNED / "vellum-sdk-1.0.0-darwin-arm64.tar.gz"
        archive.write_bytes(sdk_archive(OTHER))
        result = self.configure("-DPULP_UI=vellum")
        self.assertRefused(result, "digest mismatch")
        self.assertFalse((self.sdk_root / PINNED).exists())
        self.assertFalse((self.cache / archive.name).exists())

    @needs_darwin_arm64
    def test_cut_off_cached_archive_is_fetched_again(self) -> None:
        self.cache.mkdir()
        (self.cache / "vellum-sdk-1.0.0-darwin-arm64.tar.gz").write_bytes(b"cut off")
        result = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(result)
        self.assertIn(f"vellum={PINNED}", result.fixture_line())

    @needs_darwin_arm64
    def test_offline_names_what_is_missing_and_the_fix(self) -> None:
        (self.fixture / "OFFLINE").touch()
        result = self.configure("-DPULP_UI=vellum")
        self.assertRefused(result, f"Vellum {PINNED} (pinned) is not staged and could not be fetched",
                           "network is unreachable", "-DPULP_UI=none")

    # -- latest and explicit -------------------------------------------------

    @needs_darwin_arm64
    def test_latest_resolves_newest_published_release(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest")
        self.assertConfigured(result)
        self.assertIn(f"vellum={NEWER}", result.fixture_line())
        self.assertIn("pairing is untested", result.output)
        self.assertEqual(result.output.count("pairing is untested"), 1)
        self.assertTrue(any(call.startswith("api repos/Generous-Corp/vellum/releases?") for call in result.calls))

    @needs_darwin_arm64
    def test_latest_is_not_looked_up_again_on_reconfigure(self) -> None:
        build = self.base / "latest-build"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest", build=build))
        again = self.configure(build=build)
        self.assertConfigured(again)
        self.assertIn(f"vellum={NEWER}", again.fixture_line())
        self.assertEqual(again.calls, [])

    @needs_darwin_arm64
    def test_latest_offline_is_an_error_not_the_pinned_release(self) -> None:
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))  # pinned is staged
        (self.fixture / "OFFLINE").touch()
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest")
        self.assertRefused(result, "Vellum (latest) is not staged and could not be fetched")
        self.assertNotIn(f"vellum={PINNED}", result.fixture_line())

    @needs_darwin_arm64
    def test_explicit_version_is_staged_and_warned(self) -> None:
        result = self.configure("-DPULP_UI=vellum", f"-DPULP_VELLUM={OTHER}")
        self.assertConfigured(result)
        self.assertIn(f"vellum={OTHER}", result.fixture_line())
        self.assertIn(f"selects Vellum {OTHER}", result.output)
        self.assertIn("pairing is untested", result.output)

    @needs_darwin_arm64
    def test_explicit_version_checksum_mismatch_is_refused(self) -> None:
        publish(self.fixture, "v1.0.6", corrupt_sums=True)
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=v1.0.6")
        self.assertRefused(result, "digest mismatch")
        self.assertFalse((self.sdk_root / "v1.0.6").exists())

    @needs_darwin_arm64
    def test_unknown_selection_is_refused(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=newest")
        self.assertRefused(result, "PULP_VELLUM='newest'")

    @needs_darwin_arm64
    def test_environment_and_pulp_toml_select_a_release(self) -> None:
        from_env = self.configure("-DPULP_UI=vellum", env={"PULP_VELLUM": OTHER})
        self.assertConfigured(from_env)
        self.assertIn(f"vellum={OTHER}", from_env.fixture_line())
        (self.project / "pulp.toml").write_text(f'sdk_version = "0.1.0"\nvellum = "{NEWER}"\n', encoding="utf-8")
        from_toml = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(from_toml)
        self.assertIn(f"vellum={NEWER}", from_toml.fixture_line())
        # -D wins over the environment and pulp.toml.
        from_cli = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=pinned", env={"PULP_VELLUM": OTHER})
        self.assertIn(f"vellum={PINNED}", from_cli.fixture_line())

    @needs_darwin_arm64
    def test_changing_the_selection_switches_release(self) -> None:
        build = self.base / "switch-build"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", build=build))
        switched = self.configure(f"-DPULP_VELLUM={OTHER}", build=build)
        self.assertConfigured(switched)
        self.assertIn(f"vellum={OTHER}", switched.fixture_line())
        back = self.configure("-DPULP_VELLUM=pinned", build=build)
        self.assertIn(f"vellum={PINNED}", back.fixture_line())

    # -- a developer-supplied SDK --------------------------------------------

    def user_sdk(self, version: str) -> Path:
        prefix = self.base / f"user-sdk-{version}"
        with tarfile.open(fileobj=io.BytesIO(sdk_archive(f"v{version}")), mode="r:gz") as tar:
            if sys.version_info >= (3, 12):
                tar.extractall(prefix, filter="data")
            else:
                tar.extractall(prefix)
        return prefix / "sdk"

    def test_user_vellum_dir_wins_and_warns_on_version(self) -> None:
        sdk = self.user_sdk("9.9.9")
        result = self.configure("-DPULP_UI=vellum", f"-DVellum_DIR={sdk}/lib/cmake/Vellum")
        self.assertConfigured(result)
        self.assertIn("vellum=v9.9.9", result.fixture_line())
        self.assertEqual(result.calls, [])
        self.assertIn("version '9.9.9'", result.output)
        self.assertIn(f"tested with Vellum {PINNED}", result.output)

    @needs_darwin_arm64
    def test_user_prefix_path_wins_over_an_earlier_resolution(self) -> None:
        build = self.base / "user-build"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", build=build))
        sdk = self.user_sdk("9.9.9")
        result = self.configure(f"-DCMAKE_PREFIX_PATH={sdk}", build=build)
        self.assertConfigured(result)
        self.assertIn("vellum=v9.9.9", result.fixture_line())

    def test_user_sdk_at_the_pinned_version_does_not_warn(self) -> None:
        sdk = self.user_sdk("1.0.0")
        result = self.configure("-DPULP_UI=vellum", env={"CMAKE_PREFIX_PATH": str(sdk)})
        self.assertConfigured(result)
        self.assertNotIn("tested with", result.output)
        self.assertEqual(result.calls, [])

    # -- opting out and other platforms ----------------------------------------

    def test_ui_none_fetches_nothing_and_turns_options_off(self) -> None:
        (self.fixture / "OFFLINE").touch()
        result = self.configure("-DPULP_UI=none", "-DPULP_ENABLE_PULP_VELLUM=ON",
                                "-DPULP_ENABLE_PULP_VELLUM_GRAPH=ON")
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        self.assertIn("PULP_UI=none turns PULP_ENABLE_PULP_VELLUM_GRAPH off", result.output)

    def test_ui_none_from_environment(self) -> None:
        result = self.configure("-DPULP_ENABLE_PULP_VELLUM=ON", env={"PULP_UI": "none"})
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])

    @needs_darwin_arm64
    def test_ui_none_from_environment_applies_to_an_existing_build(self) -> None:
        build = self.base / "existing-build"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", build=build))
        (self.fixture / "OFFLINE").touch()
        shutil.rmtree(self.sdk_root)
        result = self.configure(build=build, env={"PULP_UI": "none"})
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        # The environment unchanged, a -D on a later configure wins again.
        (self.fixture / "OFFLINE").unlink()
        again = self.configure("-DPULP_UI=vellum", build=build, env={"PULP_UI": "none"})
        self.assertConfigured(again)
        self.assertIn(f"vellum={PINNED}", again.fixture_line())

    def test_cli_ui_wins_over_environment_on_first_configure(self) -> None:
        result = self.configure("-DPULP_UI=none", "-DPULP_ENABLE_PULP_VELLUM=ON", env={"PULP_UI": "vellum"})
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])

    @needs_darwin
    def test_intel_macos_falls_back_to_none_with_one_line(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DCMAKE_OSX_ARCHITECTURES=x86_64")
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        self.assertEqual(result.output.count("no prebuilt Vellum SDK for macOS x86_64"), 1)

    def test_linux_falls_back_to_none_with_one_line(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DCMAKE_SYSTEM_NAME=Linux",
                                "-DCMAKE_SYSTEM_PROCESSOR=x86_64")
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        self.assertEqual(result.output.count("no prebuilt Vellum SDK for Linux"), 1)

    def test_explicit_option_on_unsupported_platform_names_the_fix(self) -> None:
        result = self.configure("-DPULP_ENABLE_PULP_VELLUM=ON", "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64")
        self.assertRefused(result, "PULP_ENABLE_PULP_VELLUM needs a Vellum SDK", "-DPULP_UI=none")
        self.assertEqual(result.calls, [])


class ReleaseVerificationTests(unittest.TestCase):
    """vellum_release rules the configure path depends on."""

    def test_gpu_sidecar_must_agree_with_sha256sums(self) -> None:
        import vellum_release

        class Fixed(vellum_release.Fetcher):
            def __init__(self, files: dict[str, str]) -> None:
                super().__init__()
                self.files = files

            def api(self, path: str):
                return {"tag_name": "v1.0.0", "assets": [
                    {"name": name, "browser_download_url": f"{CANONICAL}v1.0.0/{name}"} for name in self.files]}

            def download(self, url: str, destination: Path) -> None:
                destination.write_text(self.files[url.rsplit("/", 1)[1]], encoding="utf-8")

        sdk, gpu = "vellum-sdk-1.0.0-darwin-arm64.tar.gz", "vellum-gpu-runtime-1.0.0-darwin-arm64.tar.gz"
        files = {"SHA256SUMS": f"{'1' * 64}  {sdk}\n{'2' * 64}  {gpu}\n",
                 "vellum-gpu-runtime.sha256": f"{'3' * 64}  {gpu}\n", sdk: "", gpu: ""}
        with tempfile.TemporaryDirectory() as raw:
            with self.assertRaisesRegex(vellum_release.Refusal, "disagree"):
                vellum_release.read_release(Fixed(files), "v1.0.0", Path(raw))
            files["SHA256SUMS"] = f"{'1' * 64}  {sdk}\n"
            release = vellum_release.read_release(Fixed(files), "v1.0.0", Path(raw))
            self.assertEqual(release.digests[gpu], "3" * 64)

    def test_malformed_sums_are_refused(self) -> None:
        import vellum_release
        with self.assertRaises(vellum_release.Refusal):
            vellum_release.parse_sums("not a sums line\n")


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--as-helper":
        raise SystemExit(run_as_helper(Path(sys.argv[2]), sys.argv[3:]))
    unittest.main()
