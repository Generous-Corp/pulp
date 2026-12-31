#!/usr/bin/env python3
"""Configure-time Vellum resolution, end to end, with no network.

Each case configures a small LANGUAGES NONE project that includes
tools/cmake/PulpVellumResolve.cmake and then calls find_package(Vellum). The
fetch is the real tools/scripts/bundle_vellum_sdk.py, with only its transport
replaced (PULP_VELLUM_TEST_FETCHER names this file, whose Fetcher serves
releases from a fixture directory, logs every request, and goes offline on
demand). Verification, staging and the CMake precedence rules are the real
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
# The fake network. bundle_vellum_sdk.py loads this file as its transport when
# PULP_VELLUM_TEST_FETCHER names it; every digest check still runs.
# ---------------------------------------------------------------------------

import vellum_release  # noqa: E402

sys.path.insert(0, str(HERE))
import bundle_vellum_sdk  # noqa: E402


class Fetcher(vellum_release.Fetcher):
    """Serves releases from PULP_VELLUM_TEST_FIXTURE, logs requests, goes offline on demand."""

    def __init__(self) -> None:
        super().__init__()
        self.fixture = Path(os.environ["PULP_VELLUM_TEST_FIXTURE"])

    def _log(self, what: str) -> None:
        with (self.fixture / "calls.log").open("a", encoding="utf-8") as log:
            log.write(what + "\n")
        if (self.fixture / "OFFLINE").exists():
            raise vellum_release.Refusal(f"cannot reach {what}: network is unreachable")

    def api(self, path: str):
        self._log(f"api {path}")
        if path.startswith(f"repos/{vellum_release.REPOSITORY}/releases?"):
            page = int(path.rsplit("page=", 1)[1])
            return json.loads((self.fixture / "releases.json").read_text(encoding="utf-8")) if page == 1 else []
        tag = path.rsplit("/", 1)[1]
        release = self.fixture / "releases" / tag / "release.json"
        if not release.is_file():
            raise vellum_release.Refusal(f"cannot read {path}: HTTP Error 404")
        return json.loads(release.read_text(encoding="utf-8"))

    def download(self, url: str, destination: Path) -> None:
        self._log(f"download {url}")
        tag, name = url.removeprefix(CANONICAL).split("/", 1)
        source = self.fixture / "releases" / tag / name
        if not source.is_file():
            raise vellum_release.Refusal(f"cannot download {url}: HTTP Error 404")
        if (self.fixture / "SLOW").exists():
            import time
            time.sleep(1.5)
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)


# ---------------------------------------------------------------------------
# Fixture construction.
# ---------------------------------------------------------------------------

def sdk_archive(tag: str, platform: str | None = None) -> bytes:
    version = tag.removeprefix("v")
    files = {
        "sdk/lib/cmake/Vellum/VellumConfig.cmake":
            "if(NOT TARGET Vellum::Value)\n  add_library(Vellum::Value INTERFACE IMPORTED)\nendif()\n"
            f'set(Vellum_FIXTURE_TAG "{tag}")\n',
        "sdk/lib/cmake/Vellum/VellumConfigVersion.cmake":
            f'set(PACKAGE_VERSION "{version}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n',
        "sdk/share/doc/Vellum/NOTICE.md": f"Vellum {version} notice\n",
    }
    if platform:
        files["sdk/mirror/share/provenance/platform/record.json"] = json.dumps(
            {"schema": "vellum.framework-platform-closure.v1", "platform": platform})
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as tar:
        for name, text in files.items():
            data = text.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


def publish(fixture: Path, tag: str, *, prerelease: bool = False, draft: bool = False,
            corrupt_sums: bool = False, immutable: bool = True, sdk_asset: bool = True,
            github_digest: str | None = None) -> str:
    """Publish a fake release and return its SDK archive digest."""
    version = tag.removeprefix("v")
    directory = fixture / "releases" / tag
    directory.mkdir(parents=True, exist_ok=True)
    sdk_name = f"vellum-sdk-{version}-darwin-arm64.tar.gz"
    data = sdk_archive(tag)
    (directory / sdk_name).write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    # corrupt_sums: the release metadata is consistent (SHA256SUMS and GitHub's
    # digest agree) but the archive bytes are not what they describe.
    listed = "0" * 64 if corrupt_sums else digest
    (directory / "SHA256SUMS").write_text(f"{listed}  {sdk_name}\n", encoding="utf-8")
    recorded = {"SHA256SUMS": hashlib.sha256((directory / "SHA256SUMS").read_bytes()).hexdigest(),
                sdk_name: github_digest or listed}
    names = ["SHA256SUMS"] + ([sdk_name] if sdk_asset else [])
    assets = [{"name": name, "size": (directory / name).stat().st_size,
               "digest": "sha256:" + recorded[name],
               "browser_download_url": f"{CANONICAL}{tag}/{name}"}
              for name in names]
    release = {"tag_name": tag, "draft": draft, "prerelease": prerelease, "immutable": immutable,
               "assets": assets}
    (directory / "release.json").write_text(json.dumps(release), encoding="utf-8")
    listing_path = fixture / "releases.json"
    listing = json.loads(listing_path.read_text(encoding="utf-8")) if listing_path.exists() else []
    listing.append({"tag_name": tag, "draft": draft, "prerelease": prerelease,
                    "assets": [{"name": name} for name in names]})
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


class ResolveCase(unittest.TestCase):
    """The fixture: a release server, a lock, a project and a staging root."""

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
        pinned_archive = self.fixture / "releases" / PINNED / f"vellum-sdk-{PINNED.removeprefix('v')}-darwin-arm64.tar.gz"
        self.pinned_manifest = bundle_vellum_sdk.archive_manifest_digest(pinned_archive, self.pinned_digest)
        self.lock = self.base / "pulp.lock"
        self.lock.write_text(json.dumps({
            "schema": "pulp.lock.v2",
            "vellum": {
                "tag": PINNED, "sha": "a" * 40,
                "sdk": {"darwin-arm64": {
                    "url": f"{CANONICAL}{PINNED}/vellum-sdk-1.0.0-darwin-arm64.tar.gz",
                    "digest": self.pinned_digest, "manifest_digest": self.pinned_manifest,
                }},
                "gpu_runtime": {"darwin-arm64": {"digest": GPU_DIGEST}},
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
        environment.update(PULP_VELLUM_SDK_ROOT=str(self.sdk_root), PULP_VELLUM_SDK_CACHE=str(self.cache),
                           PULP_VELLUM_TEST_FETCHER=str(Path(__file__).resolve()),
                           PULP_VELLUM_TEST_FIXTURE=str(self.fixture))
        environment.update(env or {})
        proc = subprocess.run(
            [CMAKE, "-S", str(self.project), "-B", str(build),
             f"-DPULP_VELLUM_LOCK_FILE={self.lock}", f"-DPython3_EXECUTABLE={sys.executable}", *args],
            capture_output=True, text=True, encoding="utf-8", env=environment, timeout=300)
        return Result(proc, self.calls()[before:])

    def assertConfigured(self, result: Result) -> None:
        self.assertEqual(result.code, 0, result.output)

    def assertRefused(self, result: Result, *fragments: str) -> None:
        self.assertNotEqual(result.code, 0, result.output)
        # CMake wraps error text at the terminal width, so how a sentence breaks
        # depends on the length of the path in it.
        output = " ".join(result.output.split())
        for fragment in fragments:
            self.assertIn(fragment, output)

    def user_sdk(self, version: str) -> Path:
        prefix = self.base / f"user-sdk-{version}"
        with tarfile.open(fileobj=io.BytesIO(sdk_archive(f"v{version}")), mode="r:gz") as tar:
            if sys.version_info >= (3, 12):
                tar.extractall(prefix, filter="data")
            else:
                tar.extractall(prefix)
        return prefix / "sdk"


class VellumResolveTests(ResolveCase):
    # -- default -------------------------------------------------------------

    def test_nothing_requested_resolves_nothing(self) -> None:
        result = self.configure()
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])
        self.assertNotIn("Pulp: Vellum", result.output)
        self.assertNotIn("Pulp: no prebuilt Vellum", result.output)

    @needs_darwin_arm64
    def test_removing_the_darwin_sdk_entry_stops_configure(self) -> None:
        lock = json.loads(self.lock.read_text(encoding="utf-8"))
        del lock["vellum"]["sdk"]["darwin-arm64"]
        self.lock.write_text(json.dumps(lock), encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum")
        self.assertRefused(result, "none is prebuilt for darwin-arm64", "is pinned for: no platform")
        self.assertEqual(result.calls, [])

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
    def test_without_home_the_user_profile_holds_the_staging(self) -> None:
        # PowerShell and cmd set USERPROFILE and no HOME.
        profile = self.base / "a profile"
        result = self.configure("-DPULP_UI=vellum", env={
            "HOME": "", "USERPROFILE": str(profile), "PULP_VELLUM_SDK_ROOT": "", "PULP_VELLUM_SDK_CACHE": ""})
        self.assertConfigured(result)
        staged = f"{profile}/.local/share/pulp/vellum/{PINNED}/share/pulp/vellum-sdk/1.0.0/sdk"
        self.assertIn(staged, result.fixture_line())
        self.assertTrue((profile / ".cache/pulp/vellum-sdk").is_dir())

    @needs_darwin_arm64
    def test_without_any_home_configure_stops(self) -> None:
        # Never a directory in the root of the drive.
        for variable, other in (("PULP_VELLUM_SDK_ROOT", "PULP_VELLUM_SDK_CACHE"),
                                ("PULP_VELLUM_SDK_CACHE", "PULP_VELLUM_SDK_ROOT")):
            with self.subTest(missing=variable):
                result = self.configure("-DPULP_UI=vellum", env={
                    "HOME": "", "USERPROFILE": "", variable: "", other: str(self.base / "set")})
                self.assertRefused(result, "neither HOME nor USERPROFILE is set",
                                   f"set {variable} to a directory")
                self.assertEqual(result.calls, [])

    @needs_darwin_arm64
    def test_a_staging_without_a_manifest_is_staged_again(self) -> None:
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))
        staged = self.sdk_root / PINNED / "share/pulp/vellum-sdk" / PINNED.removeprefix("v")
        # What a host staged before the manifest existed.
        (staged / "pulp-sdk-manifest.txt").unlink()
        (staged / "sdk" / "stale.txt").write_text("from the old staging\n", encoding="utf-8")
        again = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(again)
        self.assertIn(f"vellum={PINNED}", again.fixture_line())
        self.assertTrue((staged / "pulp-sdk-manifest.txt").is_file())
        self.assertFalse((staged / "sdk" / "stale.txt").exists())

    @needs_darwin_arm64
    def test_a_staging_whose_manifest_names_another_archive_is_staged_again(self) -> None:
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))
        staged = self.sdk_root / PINNED / "share/pulp/vellum-sdk" / PINNED.removeprefix("v")
        manifest = staged / "pulp-sdk-manifest.txt"
        lines = manifest.read_text(encoding="utf-8").splitlines(keepends=True)
        expected_head = lines[0]
        lines[0] = "pulp.vellum-sdk-manifest.v3\t" + "0" * 64 + "\n"
        manifest.write_text("".join(lines), encoding="utf-8")
        (staged / "sdk" / "stale.txt").write_text("from the other archive\n", encoding="utf-8")
        again = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(again)
        self.assertIn(f"vellum={PINNED}", again.fixture_line())
        self.assertEqual(manifest.read_text(encoding="utf-8").splitlines(keepends=True)[0],
                         expected_head)
        self.assertFalse((staged / "sdk" / "stale.txt").exists())

    @needs_darwin_arm64
    def test_a_staging_edited_together_with_its_manifest_is_refused(self) -> None:
        # The forgery the lock anchor exists for: a staged file and its manifest
        # line changed together still agree with each other, not with the lock.
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))
        staged = self.sdk_root / PINNED / "share/pulp/vellum-sdk" / PINNED.removeprefix("v")
        manifest = staged / "pulp-sdk-manifest.txt"
        lines = manifest.read_text(encoding="utf-8").splitlines(keepends=True)
        index = next(i for i, line in enumerate(lines) if line.startswith("file\t"))
        relative = lines[index].rstrip("\n").split("\t")[2]
        forged = b"forged\n"
        (staged / relative).write_bytes(forged)
        forged_digest = hashlib.sha256(forged).hexdigest()
        lines[index] = f"file\t{forged_digest}\t{relative}\n"
        manifest.write_text("".join(lines), encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum")
        self.assertNotEqual(result.code, 0, result.output)
        unwrapped = " ".join(result.output.split())  # CMake wraps the error text
        self.assertIn("not pulp.lock's vellum.sdk_manifest_digest", unwrapped)
        self.assertIn("(the staged SDK and its integrations)", unwrapped)

    @needs_darwin_arm64
    def test_a_changed_staged_file_under_the_anchored_manifest_is_refused(self) -> None:
        # The manifest is untouched and still the one pulp.lock anchors; the
        # package configure would load is not what it lists.
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))
        staged = self.sdk_root / PINNED / "share/pulp/vellum-sdk" / PINNED.removeprefix("v")
        config = staged / "sdk/lib/cmake/Vellum/VellumConfig.cmake"
        config.write_text(config.read_text(encoding="utf-8") + "message(STATUS changed)\n", encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum")
        self.assertNotEqual(result.code, 0, result.output)
        unwrapped = " ".join(result.output.split())
        self.assertIn("differ from the anchored staging manifest", unwrapped)
        self.assertNotIn("-- changed", result.output)  # the changed package never ran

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
        self.assertRefused(result, f"Vellum {PINNED} (pinned) could not be staged or verified",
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
        self.assertRefused(result, "Vellum (latest) could not be staged or verified")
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

    def test_user_vellum_dir_wins_and_warns_on_version(self) -> None:
        sdk = self.user_sdk("1.9.9")
        result = self.configure("-DPULP_UI=vellum", f"-DVellum_DIR={sdk}/lib/cmake/Vellum")
        self.assertConfigured(result)
        self.assertIn("vellum=v1.9.9", result.fixture_line())
        self.assertEqual(result.calls, [])
        self.assertIn("version '1.9.9'", result.output)
        self.assertIn(f"tested with Vellum {PINNED}", result.output)

    @needs_darwin_arm64
    def test_user_prefix_path_wins_over_an_earlier_resolution(self) -> None:
        build = self.base / "user-build"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", build=build))
        sdk = self.user_sdk("1.9.9")
        result = self.configure(f"-DCMAKE_PREFIX_PATH={sdk}", build=build)
        self.assertConfigured(result)
        self.assertIn("vellum=v1.9.9", result.fixture_line())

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

    def pin_platform(self, platform: str, recorded: str | None = None) -> tuple[str, Path]:
        """Pin a distinct SDK archive for <platform>, whose own record names <recorded>, and publish it."""
        lock = json.loads(self.lock.read_text(encoding="utf-8"))
        name = f"vellum-sdk-{PINNED.removeprefix('v')}-{platform}.tar.gz"
        directory = self.fixture / "releases" / PINNED
        archive = directory / name
        archive.write_bytes(sdk_archive(PINNED, recorded or platform) + platform.encode())
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        lock["vellum"]["sdk"][platform] = {
            "url": f"{CANONICAL}{PINNED}/{name}", "digest": digest,
            "manifest_digest": bundle_vellum_sdk.archive_manifest_digest(archive, digest)}
        self.lock.write_text(json.dumps(lock), encoding="utf-8")
        release_path = directory / "release.json"
        release = json.loads(release_path.read_text(encoding="utf-8"))
        with (directory / "SHA256SUMS").open("a", encoding="utf-8") as sums:
            sums.write(f"{digest}  {name}\n")
        release["assets"].append({"name": name, "size": archive.stat().st_size, "digest": f"sha256:{digest}",
                                  "browser_download_url": f"{CANONICAL}{PINNED}/{name}"})
        sums = next(a for a in release["assets"] if a["name"] == "SHA256SUMS")
        sums["size"] = (directory / "SHA256SUMS").stat().st_size
        sums["digest"] = "sha256:" + hashlib.sha256((directory / "SHA256SUMS").read_bytes()).hexdigest()
        release_path.write_text(json.dumps(release), encoding="utf-8")
        return digest, archive

    def staged(self, platform: str) -> Path:
        version = PINNED.removeprefix("v")
        return self.sdk_root / platform / PINNED / "share/pulp/vellum-sdk" / version

    @needs_darwin
    def test_each_apple_target_fetches_its_own_archive_by_digest(self) -> None:
        targets = {
            "darwin-x64": ["-DCMAKE_OSX_ARCHITECTURES=x86_64"],
            "darwin-universal": ["-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"],
            "ios-device-arm64": ["-DCMAKE_SYSTEM_NAME=iOS", "-DCMAKE_OSX_ARCHITECTURES=arm64",
                                 "-DCMAKE_OSX_SYSROOT=iphoneos"],
            "ios-simulator-arm64": ["-DCMAKE_SYSTEM_NAME=iOS", "-DCMAKE_OSX_ARCHITECTURES=arm64",
                                    "-DCMAKE_OSX_SYSROOT=iphonesimulator"],
        }
        digests = {platform: self.pin_platform(platform)[0] for platform in targets}
        for platform, args in targets.items():
            with self.subTest(platform=platform):
                result = self.configure("-DPULP_UI=vellum", *args)
                self.assertConfigured(result)
                self.assertIn(f"{platform}/{PINNED}", result.fixture_line())
                downloads = [call for call in result.calls if call.endswith(".tar.gz")]
                self.assertEqual(downloads, [
                    f"download {CANONICAL}{PINNED}/vellum-sdk-{PINNED.removeprefix('v')}-{platform}.tar.gz"])
                recorded = self.staged(platform) / "pulp-sdk-digest.txt"
                self.assertEqual(recorded.read_text(encoding="utf-8").strip(), digests[platform])

    @needs_darwin
    def test_a_phone_archive_pinned_under_another_platform_is_refused(self) -> None:
        simulator = ["-DPULP_UI=vellum", "-DCMAKE_SYSTEM_NAME=iOS", "-DCMAKE_OSX_ARCHITECTURES=arm64",
                     "-DCMAKE_OSX_SYSROOT=iphonesimulator"]
        digest, archive = self.pin_platform("ios-simulator-arm64", recorded="ios-device-arm64")
        mismatch = "record 'ios-device-arm64', expected 'ios-simulator-arm64'"
        result = self.configure(*simulator)
        self.assertNotEqual(result.code, 0, result.output)
        self.assertIn(mismatch, " ".join(result.output.split()))
        self.assertFalse(self.staged("ios-simulator-arm64").exists())
        # The same tree, already staged by a Pulp that did not look at the record.
        bundle_vellum_sdk._publish(archive, digest, PINNED, self.sdk_root / "ios-simulator-arm64" / PINNED,
                                   ROOT / "integrations", "darwin-arm64")
        result = self.configure(*simulator)
        self.assertNotEqual(result.code, 0, result.output)
        self.assertIn(mismatch, " ".join(result.output.split()))

    @needs_darwin
    def test_universal_does_not_depend_on_architecture_order(self) -> None:
        self.pin_platform("darwin-universal")
        result = self.configure("-DPULP_UI=vellum", "-DCMAKE_OSX_ARCHITECTURES=x86_64;arm64")
        self.assertConfigured(result)
        self.assertIn(f"darwin-universal/{PINNED}", result.fixture_line())

    @needs_darwin
    def test_intel_macos_rejects_the_arm64_archive(self) -> None:
        digest, archive = self.pin_platform("darwin-x64")
        arm64 = archive.with_name(archive.name.replace("darwin-x64", "darwin-arm64"))
        intel = ["-DPULP_UI=vellum", "-DCMAKE_OSX_ARCHITECTURES=x86_64"]
        # Served under the Intel name.
        shutil.copyfile(arm64, archive)
        self.assertRefused(self.configure(*intel), "could not be staged or verified")
        self.assertFalse(self.staged("darwin-x64").exists())
        # Named by the caller.
        named = self.configure(*intel, f"-DPULP_VELLUM_SDK_ARCHIVE={arm64}")
        self.assertRefused(named, "SDK archive digest mismatch", digest)

    @needs_darwin
    def test_intel_macos_without_an_entry_stops_and_names_the_pinned_platforms(self) -> None:
        for request, asked in (("-DPULP_UI=vellum", "PULP_UI=vellum"),
                               ("-DPULP_ENABLE_PULP_VELLUM=ON", "PULP_ENABLE_PULP_VELLUM")):
            with self.subTest(request=request):
                result = self.configure(request, "-DCMAKE_OSX_ARCHITECTURES=x86_64")
                self.assertRefused(result, f"{asked} needs a Vellum SDK and none is prebuilt for darwin-x64",
                                   f"Vellum {PINNED} is pinned for: darwin-arm64", "-DPULP_UI=none")
                self.assertEqual(result.calls, [])

    def test_linux_without_an_entry_stops(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DCMAKE_SYSTEM_NAME=Linux",
                                "-DCMAKE_SYSTEM_PROCESSOR=x86_64")
        self.assertRefused(result, "none is prebuilt for linux-x64", "-DPULP_UI=none")
        self.assertEqual(result.calls, [])

    def test_linux_uses_its_own_pinned_sdk_entry(self) -> None:
        lock = json.loads(self.lock.read_text(encoding="utf-8"))
        sdk = lock["vellum"]["sdk"]["darwin-arm64"]
        linux_archive = "vellum-sdk-1.0.0-linux-x64.tar.gz"
        linux_bytes = sdk_archive(PINNED) + b"distinct Linux archive bytes"
        self.cache.mkdir(exist_ok=True)
        archive = self.cache / linux_archive
        archive.write_bytes(linux_bytes)
        digest = hashlib.sha256(linux_bytes).hexdigest()
        lock["vellum"]["sdk"]["linux-x64"] = {
            "url": sdk["url"].replace("darwin-arm64.tar.gz", "linux-x64.tar.gz"),
            "digest": digest,
            "manifest_digest": bundle_vellum_sdk.archive_manifest_digest(archive, digest),
        }
        self.lock.write_text(json.dumps(lock), encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum", "-DCMAKE_SYSTEM_NAME=Linux",
                                "-DCMAKE_SYSTEM_PROCESSOR=x86_64")
        self.assertConfigured(result)
        self.assertIn(f"vellum={PINNED}", result.fixture_line())
        self.assertIn(f"linux-x64/{PINNED}", result.fixture_line())
        self.assertEqual(result.calls, [])

    def test_explicit_option_on_unsupported_platform_names_the_fix(self) -> None:
        result = self.configure("-DPULP_ENABLE_PULP_VELLUM=ON", "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64")
        self.assertRefused(result, "PULP_ENABLE_PULP_VELLUM needs a Vellum SDK", "-DPULP_UI=none")
        self.assertEqual(result.calls, [])


class ReviewFindingTests(ResolveCase):
    """Cases for the supply-chain review's findings; shares the fixture above."""

    def read_cache(self, build: Path) -> dict[str, str]:
        values = {}
        for line in (build / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
            if line and not line.startswith(("#", "//")) and "=" in line and ":" in line.split("=", 1)[0]:
                key, value = line.split("=", 1)
                values[key.split(":", 1)[0]] = value
        return values

    def environment(self) -> dict[str, str]:
        environment = {k: v for k, v in os.environ.items()
                       if k not in ("PULP_UI", "PULP_VELLUM", "CMAKE_PREFIX_PATH", "Vellum_DIR")}
        environment.update(PULP_VELLUM_SDK_ROOT=str(self.sdk_root), PULP_VELLUM_SDK_CACHE=str(self.cache),
                           PULP_VELLUM_TEST_FETCHER=str(Path(__file__).resolve()),
                           PULP_VELLUM_TEST_FIXTURE=str(self.fixture))
        return environment

    def test_review_scripted_suboption_alone_requests_nothing(self) -> None:
        (self.fixture / "OFFLINE").touch()
        result = self.configure("-DPULP_ENABLE_PULP_VELLUM=OFF", "-DPULP_ENABLE_PULP_VELLUM_SCRIPTED=ON")
        self.assertConfigured(result)
        self.assertEqual(result.fixture_line(), "vellum=none")
        self.assertEqual(result.calls, [])

    @needs_darwin_arm64
    def test_review_ui_none_round_trip_restores_the_options(self) -> None:
        build = self.base / "round-trip"
        options = ("-DPULP_ENABLE_PULP_VELLUM_AUDIO=ON", "-DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON",
                   "-DPULP_ENABLE_PULP_VELLUM_SCRIPTED=ON")
        self.assertConfigured(self.configure("-DPULP_UI=vellum", *options, build=build))
        self.assertConfigured(self.configure("-DPULP_UI=none", build=build))
        off = self.read_cache(build)
        for option in ("PULP_ENABLE_PULP_VELLUM", "PULP_ENABLE_PULP_VELLUM_AUDIO",
                       "PULP_ENABLE_PULP_VELLUM_COMPONENTS"):
            self.assertEqual(off[option], "OFF", option)
        self.assertConfigured(self.configure("-DPULP_UI=vellum", build=build))
        on = self.read_cache(build)
        for option in ("PULP_ENABLE_PULP_VELLUM", "PULP_ENABLE_PULP_VELLUM_AUDIO",
                       "PULP_ENABLE_PULP_VELLUM_COMPONENTS", "PULP_ENABLE_PULP_VELLUM_SCRIPTED"):
            self.assertEqual(on[option], "ON", option)

    @needs_darwin_arm64
    def test_review_mutable_release_is_refused(self) -> None:
        publish(self.fixture, "v1.0.7", immutable=False)
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=v1.0.7")
        self.assertRefused(result, "not immutable")
        self.assertFalse((self.sdk_root / "v1.0.7").exists())

    @needs_darwin_arm64
    def test_review_github_digest_must_match_sha256sums(self) -> None:
        publish(self.fixture, "v1.0.8", github_digest="f" * 64)
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=v1.0.8")
        self.assertRefused(result, "SHA256SUMS says")
        self.assertFalse((self.sdk_root / "v1.0.8").exists())

    @needs_darwin_arm64
    def test_review_fetch_command_cannot_be_overridden(self) -> None:
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM_FETCH_COMMAND=false")
        self.assertConfigured(result)
        self.assertIn(f"vellum={PINNED}", result.fixture_line())
        self.assertTrue(any(call.startswith("download") for call in result.calls))

    @needs_darwin_arm64
    def test_review_concurrent_configures_stage_once(self) -> None:
        (self.fixture / "SLOW").touch()
        procs = [subprocess.Popen(
            [CMAKE, "-S", str(self.project), "-B", str(self.base / f"parallel{n}"),
             f"-DPULP_VELLUM_LOCK_FILE={self.lock}", f"-DPython3_EXECUTABLE={sys.executable}",
             "-DPULP_UI=vellum"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            env=self.environment()) for n in range(2)]
        outputs = [proc.communicate(timeout=300)[0] for proc in procs]
        for proc, output in zip(procs, outputs):
            self.assertEqual(proc.returncode, 0, output)
        archive = f"download {CANONICAL}{PINNED}/vellum-sdk-1.0.0-darwin-arm64.tar.gz"
        self.assertEqual(self.calls().count(archive), 1, self.calls())

    @needs_darwin_arm64
    def test_review_latest_offline_names_the_staged_release(self) -> None:
        self.assertConfigured(self.configure("-DPULP_UI=vellum"))
        (self.fixture / "OFFLINE").touch()
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest")
        self.assertRefused(result, f"staged here: {PINNED}", f"PULP_VELLUM={PINNED}")

    @needs_darwin_arm64
    def test_review_refetching_a_remembered_latest_keeps_its_lookup_time(self) -> None:
        build = self.base / "latest-time"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest", build=build))
        # Age the remembered answer by an hour, relative to the stamp the
        # module wrote, in the cache file itself: a -D for an INTERNAL entry
        # would also win over the module's own write.
        cache_file = build / "CMakeCache.txt"
        text = cache_file.read_text(encoding="utf-8")
        current = self.read_cache(build)["_PULP_VELLUM_LATEST_AT"]
        earlier = str(int(current) - 3600)
        cache_file.write_text(text.replace(f"_PULP_VELLUM_LATEST_AT:INTERNAL={current}",
                                           f"_PULP_VELLUM_LATEST_AT:INTERNAL={earlier}"), encoding="utf-8")
        self.assertEqual(self.read_cache(build)["_PULP_VELLUM_LATEST_AT"], earlier)
        shutil.rmtree(self.sdk_root)
        again = self.configure(build=build)
        self.assertConfigured(again)
        self.assertIn(f"vellum={NEWER}", again.fixture_line())
        self.assertFalse(any(call.startswith("api repos/Generous-Corp/vellum/releases?") for call in again.calls))
        self.assertEqual(self.read_cache(build)["_PULP_VELLUM_LATEST_AT"], earlier)

    @needs_darwin_arm64
    def test_review_refresh_looks_latest_up_again(self) -> None:
        build = self.base / "latest-refresh"
        self.assertConfigured(self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest", build=build))
        again = self.configure("-DPULP_VELLUM_REFRESH=ON", build=build)
        self.assertConfigured(again)
        self.assertTrue(any(call.startswith("api repos/Generous-Corp/vellum/releases?") for call in again.calls))
        self.assertEqual(self.read_cache(build)["PULP_VELLUM_REFRESH"], "OFF")

    @needs_darwin_arm64
    def test_review_dropping_the_prefix_path_resolves_again(self) -> None:
        build = self.base / "prefix-drop"
        sdk = self.user_sdk("1.9.9")
        first = self.configure("-DPULP_UI=vellum", f"-DCMAKE_PREFIX_PATH={sdk}", build=build)
        self.assertIn("vellum=v1.9.9", first.fixture_line())
        dropped = self.configure("-DCMAKE_PREFIX_PATH=", build=build)
        self.assertConfigured(dropped)
        self.assertIn(f"vellum={PINNED}", dropped.fixture_line())

    def test_review_user_sdk_with_another_major_is_refused(self) -> None:
        sdk = self.user_sdk("9.9.9")
        result = self.configure("-DPULP_UI=vellum", f"-DVellum_DIR={sdk}/lib/cmake/Vellum")
        self.assertRefused(result, "is version 9.9.9", "needs Vellum 1.x")

    @needs_darwin_arm64
    def test_review_pulp_toml_reads_only_the_top_level(self) -> None:
        (self.project / "pulp.toml").write_text(
            f'sdk_version = "0.1.0"\n\n[dependencies]\nvellum = "{NEWER}"\n', encoding="utf-8")
        result = self.configure("-DPULP_UI=vellum")
        self.assertConfigured(result)
        self.assertIn(f"vellum={PINNED}", result.fixture_line())

    @needs_darwin_arm64
    def test_review_latest_skips_a_release_without_an_sdk(self) -> None:
        publish(self.fixture, "v1.4.0", sdk_asset=False)
        result = self.configure("-DPULP_UI=vellum", "-DPULP_VELLUM=latest")
        self.assertConfigured(result)
        self.assertIn(f"vellum={NEWER}", result.fixture_line())


class ReleaseVerificationTests(unittest.TestCase):
    """vellum_release rules the configure path depends on."""

    def test_gpu_sidecar_must_agree_with_sha256sums(self) -> None:
        import vellum_release

        class Fixed(vellum_release.Fetcher):
            def __init__(self, files: dict[str, str]) -> None:
                super().__init__()
                self.files = files

            def api(self, path: str):
                archives = {sdk: "1" * 64, gpu: "3" * 64}
                return {"tag_name": "v1.0.0", "immutable": True, "assets": [
                    {"name": name, "browser_download_url": f"{CANONICAL}v1.0.0/{name}",
                     "digest": "sha256:" + archives.get(name, hashlib.sha256(text.encode()).hexdigest())}
                    for name, text in self.files.items()]}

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
    unittest.main()
