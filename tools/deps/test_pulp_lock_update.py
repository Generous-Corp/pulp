#!/usr/bin/env python3
"""Offline tests for tools/deps/pulp_lock_update.py: fixtures and a fake fetcher, no network."""

from __future__ import annotations

import contextlib
import difflib
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import audit
import pulp_lock
import pulp_lock_update as plu

# Repository files the updater rewrites and these tests copy, named literally
# so the script-test input scan selects this test when one of them changes.
REPO = Path(__file__).resolve().parents[2]
LOCK_FILE = Path(sys.argv[1]) if len(sys.argv) > 1 else REPO / "pulp.lock"
MANIFEST = REPO / "tools/deps/manifest.json"
DEPENDENCIES = REPO / "DEPENDENCIES.md"
NOTICE = REPO / "NOTICE.md"
UPDATER = REPO / "tools/deps/pulp_lock_update.py"

OLD_LOCK = pulp_lock.load(LOCK_FILE)
OLD_TAG = OLD_LOCK["vellum"]["tag"]
_major, _minor, _patch = plu.semver(OLD_TAG)
NEW_TAG = f"v{_major}.{_minor}.{_patch + 1}"
NEW_SHA = "1234567890abcdef1234567890abcdef12345678"
ANNOTATED = "fedcba0987654321fedcba0987654321fedcba09"
BASE = f"https://github.com/Generous-Corp/vellum/releases/download/{NEW_TAG}/"


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


STAGEABLE = (("sdk/lib/cmake/Vellum/VellumConfig.cmake", b"set(Vellum_FOUND TRUE)\n"),
             ("sdk/share/doc/Vellum/NOTICE.md", b"Vellum notice\n"),
             ("vellum_cli.py", b"print('vellum')\n"))


def sdk_archive_bytes(members=STAGEABLE) -> bytes:
    """A small, byte-stable Vellum SDK archive the stager accepts: the updater extracts it to hash its manifest."""
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", mtime=0) as zipped:
        with tarfile.open(fileobj=zipped, mode="w") as tar:
            for name, data in members:
                info = tarfile.TarInfo(name)
                info.size, info.mode = len(data), 0o644
                tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


SDK_BYTES = sdk_archive_bytes()


def manifest_digest(data: bytes) -> str:
    with tempfile.TemporaryDirectory() as raw:
        archive = Path(raw) / "sdk.tar.gz"
        archive.write_bytes(data)
        return plu.archive_manifest_digest(archive, sha(data))


def skia_entry() -> dict:
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))["dependencies"]
    return next(dep for dep in manifest if dep["name"] == "Skia")


def renderer_lock(digest: str | None = None) -> bytes:
    """A renderer lock the repository's Skia entry agrees with, unless `digest` says otherwise."""
    skia = skia_entry()
    pinned = digest or skia["determinism"]["release_assets"]["mac-universal"]["sha256"]
    return json.dumps({"schema": "gpu-runtime.renderer-lock.v1", "milestone": skia["version"],
                       "platforms": {"macos-arm64": {"sha256": pinned, "archives": {}}}}).encode()


def listing(tag: str, *, prerelease: bool = False, draft: bool = False) -> dict:
    """A releases-listing entry that carries the darwin-arm64 SDK asset."""
    return {"tag_name": tag, "prerelease": prerelease, "draft": draft,
            "assets": [{"name": f"vellum-{asset}-{tag.removeprefix('v')}-darwin-arm64.tar.gz"}
                       for asset in ("sdk", "gpu-runtime")]}


class FakeFetcher(plu.Fetcher):
    """A release listing and one release, held in memory."""

    def __init__(self, tag: str = NEW_TAG, *, sdk: bytes = SDK_BYTES, gpu: bytes = b"gpu bytes",
                 lock_bytes: bytes | None = None) -> None:
        super().__init__()
        self.sdk, self.gpu = sdk, gpu
        self.lock_bytes = lock_bytes if lock_bytes is not None else renderer_lock()
        self.tag = tag
        self.sums_extra: dict[str, str] = {}
        self.drop_sums: set[str] = set()
        self.drop_assets: set[str] = set()
        self.side_digest: str | None = None  # vellum-gpu-runtime.sha256 content override
        self.sums_text: str | None = None
        self.prerelease = False
        self.immutable = True
        self.digest_override: dict[str, str] = {}
        self.tag_object: dict = {"type": "commit", "sha": NEW_SHA}
        self.tag_objects: dict[str, dict] = {}
        self.releases: list[dict] = []
        self.size_delta = 0
        self.url_override: dict[str, str] = {}
        self.downloads: list[str] = []
        self.api_calls: list[str] = []

    @property
    def version(self) -> str:
        return self.tag.removeprefix("v")

    def files(self) -> dict[str, bytes]:
        sdk_name = f"vellum-sdk-{self.version}-darwin-arm64.tar.gz"
        gpu_name = f"vellum-gpu-runtime-{self.version}-darwin-arm64.tar.gz"
        sums = {sdk_name: sha(self.sdk), **self.sums_extra}
        if self.side_digest is None:
            side = f"{sha(self.gpu)}  {gpu_name}\n"
        else:
            side = f"{self.side_digest}  {gpu_name}\n"
        text = self.sums_text if self.sums_text is not None else "".join(
            f"{digest}  {name}\n" for name, digest in sums.items() if name not in self.drop_sums)
        return {"SHA256SUMS": text.encode(), sdk_name: self.sdk, gpu_name: self.gpu,
                "vellum-gpu-runtime.sha256": side.encode()}

    def api(self, path: str):
        self.api_calls.append(path)
        if path.startswith("repos/Generous-Corp/vellum/releases?"):
            return self.releases if path.endswith("page=1") else []
        if path == f"repos/Generous-Corp/vellum/releases/tags/{self.tag}":
            assets = []
            for name, data in self.files().items():
                if name in self.drop_assets:
                    continue
                assets.append({"name": name, "size": len(data) + self.size_delta,
                               "digest": "sha256:" + self.digest_override.get(name, sha(data)),
                               "browser_download_url": self.url_override.get(name, f"{BASE.replace(NEW_TAG, self.tag)}{name}")})
            return {"tag_name": self.tag, "draft": False, "prerelease": self.prerelease,
                    "immutable": self.immutable, "assets": assets}
        if path == f"repos/Generous-Corp/vellum/git/ref/tags/{self.tag}":
            return {"ref": f"refs/tags/{self.tag}", "object": self.tag_object}
        if path.startswith("repos/Generous-Corp/vellum/git/tags/"):
            return {"object": self.tag_objects[path.rsplit("/", 1)[1]]}
        raise plu.Refusal(f"unexpected api read {path}")

    def download(self, url: str, destination: Path) -> None:
        self.downloads.append(url)
        destination.write_bytes(self.files()[url.rsplit("/", 1)[1]])

    def raw(self, repository: str, commit: str, path: str) -> bytes:
        assert (commit, path) == (NEW_SHA, "gpu-runtime/renderer-lock.json")
        return self.lock_bytes


class Tree:
    """A scratch copy of the four files the updater rewrites."""

    def __init__(self, case: unittest.TestCase) -> None:
        self.dir = tempfile.TemporaryDirectory()
        case.addCleanup(self.dir.cleanup)
        self.root = Path(self.dir.name)
        (self.root / "tools/deps").mkdir(parents=True)
        for source, name in ((LOCK_FILE, "pulp.lock"), (MANIFEST, "tools/deps/manifest.json"),
                             (DEPENDENCIES, "DEPENDENCIES.md"), (NOTICE, "NOTICE.md")):
            shutil.copyfile(source, self.root / name)
        # The fake release publishes darwin-arm64 unless a test adds more, so the
        # scratch lock starts there however many platforms the real one pins.
        path = self.root / "pulp.lock"
        lock = json.loads(path.read_text(encoding="utf-8"))
        for kind in ("sdk", "gpu_runtime"):
            lock["vellum"][kind] = {"darwin-arm64": lock["vellum"][kind]["darwin-arm64"]}
        path.write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")

    def read(self, name: str) -> str:
        return (self.root / name).read_text(encoding="utf-8")

    def snapshot(self) -> dict[str, str]:
        return {n: self.read(n) for n in ("pulp.lock", "tools/deps/manifest.json", "DEPENDENCIES.md", "NOTICE.md")}


def run(tree: Tree, fetcher: FakeFetcher, **kwargs) -> str:
    kwargs.setdefault("tag", NEW_TAG)
    kwargs.setdefault("latest", False)
    return plu.update(tree.root, fetcher, log=lambda _line: None, **kwargs)


class UpdaterTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tree = Tree(self)
        self.before = self.tree.snapshot()

    def assertRefused(self, fetcher: FakeFetcher, needle: str, **kwargs) -> None:
        with self.assertRaises(plu.Refusal) as caught:
            run(self.tree, fetcher, **kwargs)
        self.assertIn(needle, str(caught.exception))
        self.assertEqual(self.tree.snapshot(), self.before, "a refusal must leave the tree untouched")

    # -- the happy path -----------------------------------------------------

    def test_bump_rewrites_lock_and_mirrors(self) -> None:
        fetcher = FakeFetcher(lock_bytes=renderer_lock())
        self.assertEqual(run(self.tree, fetcher), NEW_TAG)
        lock = json.loads(self.tree.read("pulp.lock"))
        version = NEW_TAG.removeprefix("v")
        self.assertEqual(list(lock), list(OLD_LOCK))
        self.assertEqual(list(lock["vellum"]), list(OLD_LOCK["vellum"]))
        self.assertEqual(lock["vellum"], {
            "tag": NEW_TAG, "sha": NEW_SHA,
            "sdk": {"darwin-arm64": {"url": f"{BASE}vellum-sdk-{version}-darwin-arm64.tar.gz",
                                     "digest": sha(SDK_BYTES),
                                     "manifest_digest": manifest_digest(SDK_BYTES)}},
            "gpu_runtime": {"darwin-arm64": {"digest": sha(b"gpu bytes")}}})
        self.assertEqual(lock["render_toolchain"]["lock_digest"], sha(renderer_lock()))
        self.assertEqual(pulp_lock.validate(lock), [])
        manifest = json.loads(self.tree.read("tools/deps/manifest.json"))["dependencies"]
        self.assertEqual(audit.pulp_lock_agreement(manifest, self.tree.root, lambda *_: renderer_lock()), [])
        self.assertNotIn(OLD_LOCK["vellum"]["sha"], self.tree.read("NOTICE.md"))
        self.assertIn(f"| vellum-sdk | {version} |", self.tree.read("DEPENDENCIES.md"))

    def test_latest_pin_requires_every_platform_and_updates_gpu_only_entries(self) -> None:
        lock = json.loads(self.tree.read("pulp.lock"))
        lock["vellum"]["gpu_runtime"]["linux-x64"] = {"digest": "0" * 64}
        path = self.tree.root / "pulp.lock"
        path.write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
        linux_name = f"vellum-gpu-runtime-{NEW_TAG[1:]}-linux-x64.tar.gz"
        linux_bytes = b"Linux gpu-runtime"

        class MultiPlatformRelease(FakeFetcher):
            def files(self):
                return {**super().files(), linux_name: linux_bytes}

        fetcher = MultiPlatformRelease()
        fetcher.sums_extra[linux_name] = sha(linux_bytes)
        candidate = listing(NEW_TAG)
        candidate["assets"].append({"name": linux_name})
        fetcher.releases = [listing("v99.0.0"), candidate]
        self.assertEqual(run(self.tree, fetcher, tag=None, latest=True), NEW_TAG)
        vellum = json.loads(path.read_text(encoding="utf-8"))["vellum"]
        self.assertNotIn("linux-x64", vellum["sdk"])
        self.assertEqual(vellum["gpu_runtime"]["linux-x64"], {"digest": sha(linux_bytes)})

    def platform_release(self, sdk: dict[str, bytes], gpu: dict[str, bytes] | None = None) -> FakeFetcher:
        """The fake release, also publishing SDK and gpu-runtime archives for more platforms."""
        extra = {f"vellum-sdk-{NEW_TAG[1:]}-{key}.tar.gz": data for key, data in sdk.items()}
        extra.update({f"vellum-gpu-runtime-{NEW_TAG[1:]}-{key}.tar.gz": data
                      for key, data in (gpu or {}).items()})

        class MultiPlatformRelease(FakeFetcher):
            def files(self):
                return {**super().files(), **extra}

        fetcher = MultiPlatformRelease()
        fetcher.sums_extra.update({name: sha(data) for name, data in extra.items()})
        return fetcher

    # Each phone archive names its platform, which the updater's own check of the lock requires.
    PUBLISHED = {key: sdk_archive_bytes(STAGEABLE + ((f"sdk/lib/{key}.a", key.encode()), (
                     "sdk/mirror/share/provenance/platform/record.json",
                     json.dumps({"schema": "vellum.framework-platform-closure.v1", "platform": key}).encode())))
                 for key in ("darwin-x64", "darwin-universal", "ios-device-arm64",
                             "ios-simulator-arm64", "android-arm64-v8a", "android-x86_64")}

    def test_bump_adds_every_published_platform(self) -> None:
        fetcher = self.platform_release(self.PUBLISHED, {"darwin-universal": b"universal gpu"})
        run(self.tree, fetcher)
        lock = json.loads(self.tree.read("pulp.lock"))
        vellum = lock["vellum"]
        self.assertEqual(set(vellum["sdk"]), {"darwin-arm64", *self.PUBLISHED})
        for key, data in self.PUBLISHED.items():
            self.assertEqual(vellum["sdk"][key], {
                "url": f"{BASE}vellum-sdk-{NEW_TAG[1:]}-{key}.tar.gz",
                "digest": sha(data), "manifest_digest": manifest_digest(data)})
        # An SDK-only platform gets no gpu-runtime entry.
        self.assertEqual(vellum["gpu_runtime"], {"darwin-arm64": {"digest": sha(b"gpu bytes")},
                                                 "darwin-universal": {"digest": sha(b"universal gpu")}})
        self.assertEqual(pulp_lock.validate(lock), [])

    UNIVERSAL_GPU = f"vellum-gpu-runtime-{NEW_TAG[1:]}-darwin-universal.tar.gz"
    UNIVERSAL_SIDECAR = "vellum-gpu-runtime-darwin-universal.sha256"

    def release_like_0_2_14(self, change: dict[str, bytes | None] | None = None) -> FakeFetcher:
        """Universal and x64 gpu-runtimes listed only in files named for the platform.

        <change> replaces a file's bytes, or removes the file when it maps to None.
        """
        extra: dict[str, bytes | None] = {}
        for key in ("darwin-universal", "darwin-x64"):
            archive, data = f"vellum-gpu-runtime-{NEW_TAG[1:]}-{key}.tar.gz", f"{key} gpu".encode()
            extra[archive] = data
            extra[f"vellum-gpu-runtime-{key}.sha256"] = f"{sha(data)}  {archive}\n".encode()
        extra.update(change or {})

        class PlatformChecksumRelease(FakeFetcher):
            def files(self):
                files = {**super().files(), **extra}
                return {name: data for name, data in files.items() if data is not None}

        return PlatformChecksumRelease()

    def test_gpu_digests_in_files_named_for_the_platform_are_accepted(self) -> None:
        run(self.tree, self.release_like_0_2_14())
        self.assertEqual(json.loads(self.tree.read("pulp.lock"))["vellum"]["gpu_runtime"], {
            "darwin-arm64": {"digest": sha(b"gpu bytes")},
            "darwin-universal": {"digest": sha(b"darwin-universal gpu")},
            "darwin-x64": {"digest": sha(b"darwin-x64 gpu")}})

    def test_a_platforms_checksum_file_must_be_there_and_list_its_archive(self) -> None:
        good = sha(b"darwin-universal gpu")
        for content, reason in (
                (None, "neither SHA256SUMS nor"),
                (f"{good}  vellum-gpu-runtime-{NEW_TAG[1:]}-darwin-x64.tar.gz\n".encode(), "does not list"),
                (b"not a checksum\n", "is not '<64 hex>")):
            with self.subTest(reason=reason):
                self.assertRefused(self.release_like_0_2_14({self.UNIVERSAL_SIDECAR: content}), reason)

    def test_a_platforms_checksum_file_must_agree_with_every_other_source(self) -> None:
        good, bad = sha(b"darwin-universal gpu"), sha(b"other")
        wrong = {self.UNIVERSAL_SIDECAR: f"{bad}  {self.UNIVERSAL_GPU}\n".encode()}
        self.assertRefused(self.release_like_0_2_14(wrong), "its checksum file says")
        # Every other source is right, so only the platform's own file can cause the refusal.
        fetcher = self.release_like_0_2_14(wrong)
        fetcher.sums_extra[self.UNIVERSAL_GPU] = good
        self.assertRefused(fetcher, "disagree")
        shared = f"{sha(b'gpu bytes')}  vellum-gpu-runtime-{NEW_TAG[1:]}-darwin-arm64.tar.gz\n{good}  {self.UNIVERSAL_GPU}\n"
        self.assertRefused(self.release_like_0_2_14(
            {**wrong, "vellum-gpu-runtime.sha256": shared.encode()}), "disagree")

    def test_a_platforms_checksum_file_is_verified_like_the_others(self) -> None:
        fetcher = self.release_like_0_2_14()
        fetcher.digest_override = {self.UNIVERSAL_SIDECAR: sha(b"another file")}
        self.assertRefused(fetcher, "does not match the digest GitHub records")
        fetcher = self.release_like_0_2_14()
        fetcher.url_override = {self.UNIVERSAL_SIDECAR: f"https://example.com/{self.UNIVERSAL_SIDECAR}"}
        self.assertRefused(fetcher, "is not served from")

    def test_naming_the_pinned_tag_adds_the_platforms_it_left_out(self) -> None:
        run(self.tree, FakeFetcher())
        before = self.tree.snapshot()
        fetcher = self.platform_release(self.PUBLISHED)
        run(self.tree, fetcher, dry_run=True)
        self.assertEqual(self.tree.snapshot(), before)
        run(self.tree, fetcher)
        after = self.tree.snapshot()
        old, new = json.loads(before.pop("pulp.lock"))["vellum"], json.loads(after.pop("pulp.lock"))["vellum"]
        self.assertEqual(after, before, "adding platforms changes only pulp.lock")
        self.assertEqual(set(new["sdk"]), {"darwin-arm64", *self.PUBLISHED})
        self.assertEqual(new["sdk"]["darwin-arm64"], old["sdk"]["darwin-arm64"])

    def test_a_pinned_platform_missing_from_the_release_is_refused(self) -> None:
        run(self.tree, self.platform_release(self.PUBLISHED))
        self.before = self.tree.snapshot()
        fewer = {key: data for key, data in self.PUBLISHED.items() if key != "darwin-x64"}
        self.assertRefused(self.platform_release(fewer), "darwin-x64.tar.gz asset")

    def test_a_new_platform_with_a_wrong_digest_is_refused(self) -> None:
        fetcher = self.platform_release(self.PUBLISHED)
        name = f"vellum-sdk-{NEW_TAG[1:]}-darwin-x64.tar.gz"
        fetcher.sums_extra[name] = fetcher.digest_override[name] = "0" * 64
        self.assertRefused(fetcher, f"{name} digest mismatch")

    def test_a_new_platform_that_cannot_be_staged_is_reported_and_left_out(self) -> None:
        broken = sdk_archive_bytes(STAGEABLE[:1])
        lines: list[str] = []
        plu.update(self.tree.root, self.platform_release({**self.PUBLISHED, "ios-device-arm64": broken}),
                   tag=NEW_TAG, latest=False, log=lines.append)
        sdk = json.loads(self.tree.read("pulp.lock"))["vellum"]["sdk"]
        self.assertEqual(set(sdk), {"darwin-arm64", *self.PUBLISHED} - {"ios-device-arm64"})
        self.assertTrue(any("WARNING" in line and "ios-device-arm64" in line for line in lines), lines)

    def test_an_unknown_platform_name_gets_no_entry(self) -> None:
        # The renderer name wasm32 is not the web SDK's release platform.
        run(self.tree, self.platform_release({"plan9-mips": SDK_BYTES, "wasm32": SDK_BYTES}))
        self.assertEqual(set(json.loads(self.tree.read("pulp.lock"))["vellum"]["sdk"]), {"darwin-arm64"})

    def test_web_sdk_pins_its_own_manifest_and_requires_the_tag_commit(self) -> None:
        names = ["view/NOTICE.md", "view/include/vellum/web/browser_window_host.hpp",
                 "view/lib/libvellum_web_view.a"]
        names.extend(f"view/lib/cmake/VellumWebView/VellumWebView{name}.cmake"
                     for name in ("Config", "Editor", "Targets", "Targets-release"))
        view = {name: {"size": 3, "sha256": sha(b"web")} for name in names}

        def published(commit):
            manifest = json.dumps({"schema": "vellum.web-payload.v1", "source_commit": commit,
                                   "files": {}, "view": view}).encode()
            package = sdk_archive_bytes([("web/manifest.json", manifest),
                                         *((f"web/{name}", b"web") for name in names)])
            return manifest, package

        manifest, package = published(NEW_SHA)
        run(self.tree, self.platform_release({"web-wasm32": package}))
        vellum = json.loads(self.tree.read("pulp.lock"))["vellum"]
        self.assertEqual(vellum["sdk"]["web-wasm32"], {
            "url": f"{BASE}vellum-sdk-{NEW_TAG[1:]}-web-wasm32.tar.gz",
            "digest": sha(package), "manifest_digest": sha(manifest)})
        self.assertNotIn("web-wasm32", vellum["gpu_runtime"])
        self.before = self.tree.snapshot()
        self.assertRefused(self.platform_release({"web-wasm32": published("a" * 40)[1]}),
                           "source commit mismatch")
        self.assertRefused(self.platform_release({"web-wasm32": SDK_BYTES}), "web/manifest.json")
        self.assertRefused(self.platform_release({}), "web-wasm32.tar.gz")

    def test_current_v1_release_migrates_without_changing_the_pins(self) -> None:
        self.pin_fake_release()
        expected = self.tree.snapshot()
        lock = json.loads(expected["pulp.lock"])
        vellum = lock["vellum"]
        sdk = vellum["sdk"]["darwin-arm64"]
        v1 = {**lock, "schema": "pulp.lock.v1", "vellum": {
            "tag": vellum["tag"], "sha": vellum["sha"],
            "sdk_url": sdk["url"], "sdk_digest": sdk["digest"],
            "sdk_manifest_digest": sdk["manifest_digest"],
            "gpu_runtime_digest": vellum["gpu_runtime"]["darwin-arm64"]["digest"],
        }}
        path = self.tree.root / "pulp.lock"
        path.write_text(json.dumps(v1, indent=2) + "\n", encoding="utf-8")
        before = self.tree.snapshot()
        self.assertEqual(run(self.tree, FakeFetcher(), tag=NEW_TAG, dry_run=True), NEW_TAG)
        self.assertEqual(self.tree.snapshot(), before)
        self.assertEqual(run(self.tree, FakeFetcher(), tag=NEW_TAG), NEW_TAG)
        self.assertEqual(self.tree.snapshot(), expected)

    def test_formatting_is_preserved(self) -> None:
        run(self.tree, FakeFetcher())
        for name, old in self.before.items():
            new = self.tree.read(name)
            changed = [line for line in difflib.ndiff(old.splitlines(), new.splitlines()) if line[:2] in ("- ", "+ ")]
            self.assertTrue(changed, name)
            # A pin edit changes a handful of lines; a reformat would change them all.
            self.assertLessEqual(len(changed), 14, f"{name} changed more than the pin lines")
        self.assertTrue(self.tree.read("pulp.lock").endswith("}\n"))

    def test_dry_run_writes_nothing(self) -> None:
        self.assertEqual(run(self.tree, FakeFetcher(), dry_run=True), NEW_TAG)
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_annotated_tag_is_dereferenced_through_nested_tags(self) -> None:
        fetcher = FakeFetcher()
        fetcher.tag_object = {"type": "tag", "sha": ANNOTATED}
        fetcher.tag_objects = {ANNOTATED: {"type": "tag", "sha": "ab" * 20},
                               "ab" * 20: {"type": "commit", "sha": NEW_SHA}}
        run(self.tree, fetcher)
        self.assertEqual(json.loads(self.tree.read("pulp.lock"))["vellum"]["sha"], NEW_SHA)

    # -- refusals ------------------------------------------------------------

    def pin_fake_release(self, manifest: str | None = None) -> None:
        """Point the scratch lock at the fake NEW_TAG release, as if it were already pinned."""
        lock = json.loads(self.tree.read("pulp.lock"))
        lock["vellum"].update(tag=NEW_TAG, sha=NEW_SHA)
        lock["vellum"]["sdk"]["darwin-arm64"] = {
            "url": f"{BASE}vellum-sdk-{NEW_TAG.removeprefix('v')}-darwin-arm64.tar.gz",
            "digest": sha(SDK_BYTES),
            "manifest_digest": manifest if manifest is not None else manifest_digest(SDK_BYTES),
        }
        lock["vellum"]["gpu_runtime"]["darwin-arm64"] = {"digest": sha(b"gpu bytes")}
        lock["render_toolchain"]["lock_digest"] = sha(renderer_lock())
        (self.tree.root / "pulp.lock").write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")

    def test_anchor_only_fills_a_missing_anchor_and_nothing_else(self) -> None:
        self.pin_fake_release()
        lock = json.loads(self.tree.read("pulp.lock"))
        del lock["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"]
        (self.tree.root / "pulp.lock").write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
        before = self.tree.snapshot()
        plu.anchor_only(self.tree.root, FakeFetcher(), log=lambda _line: None)
        after = json.loads(self.tree.read("pulp.lock"))
        self.assertEqual(after["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"], manifest_digest(SDK_BYTES))
        self.assertEqual(list(after["vellum"]), list(OLD_LOCK["vellum"]))
        del after["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"]
        self.assertEqual(after, lock)
        for name in ("tools/deps/manifest.json", "DEPENDENCIES.md", "NOTICE.md"):
            self.assertEqual(self.tree.read(name), before[name])
        self.assertEqual(pulp_lock.validate(json.loads(self.tree.read("pulp.lock"))), [])

    def test_anchor_only_corrects_a_wrong_anchor(self) -> None:
        self.pin_fake_release(manifest="0" * 64)
        plu.anchor_only(self.tree.root, FakeFetcher(), log=lambda _line: None)
        self.assertEqual(json.loads(self.tree.read("pulp.lock"))["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"],
                         manifest_digest(SDK_BYTES))

    def test_anchor_only_refuses_a_release_that_no_longer_matches_the_pin(self) -> None:
        self.pin_fake_release(manifest="0" * 64)
        before = self.tree.snapshot()
        other = sdk_archive_bytes(STAGEABLE + (("extra.txt", b"x\n"),))
        with self.assertRaises(plu.Refusal) as caught:
            plu.anchor_only(self.tree.root, FakeFetcher(sdk=other), log=lambda _line: None)
        self.assertIn("no longer matches the lock", str(caught.exception))
        self.assertEqual(self.tree.snapshot(), before)

    def test_anchor_only_refuses_a_renderer_lock_that_no_longer_matches(self) -> None:
        self.pin_fake_release(manifest="0" * 64)
        plu.anchor_only(self.tree.root, FakeFetcher(), log=lambda _line: None, dry_run=True)  # control
        before = self.tree.snapshot()
        with self.assertRaises(plu.Refusal) as caught:
            plu.anchor_only(self.tree.root, FakeFetcher(lock_bytes=renderer_lock("f" * 64)), log=lambda _line: None)
        self.assertIn("render_toolchain.lock_digest", str(caught.exception))
        self.assertEqual(self.tree.snapshot(), before)

    def test_check_accepts_only_a_lock_that_matches_the_release_and_writes_nothing(self) -> None:
        self.pin_fake_release()
        good = self.tree.snapshot()
        lines: list[str] = []
        self.assertEqual(plu.anchor_only(self.tree.root, FakeFetcher(), log=lines.append, check=True), NEW_TAG)
        for value in (NEW_SHA, sha(SDK_BYTES), manifest_digest(SDK_BYTES), sha(b"gpu bytes"), sha(renderer_lock())):
            self.assertIn(value, "\n".join(lines))
        for where, message in (
                (("vellum", "sha"), "no longer matches the lock"),
                (("vellum", "sdk", "darwin-arm64", "digest"), "no longer matches the lock"),
                (("vellum", "gpu_runtime", "darwin-arm64", "digest"), "no longer matches the lock"),
                (("vellum", "sdk", "darwin-arm64", "manifest_digest"), "staging manifest does not match"),
                (("render_toolchain", "lock_digest"), "render_toolchain.lock_digest")):
            with self.subTest(where=where):
                lock = json.loads(good["pulp.lock"])
                entry = lock
                for key in where[:-1]:
                    entry = entry[key]
                entry[where[-1]] = "0" * len(entry[where[-1]])
                (self.tree.root / "pulp.lock").write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
                before = self.tree.snapshot()
                with self.assertRaisesRegex(plu.Refusal, message):
                    plu.anchor_only(self.tree.root, FakeFetcher(), log=lambda _line: None, check=True)
                self.assertEqual(self.tree.snapshot(), before)

    def test_check_refuses_a_release_that_can_still_change(self) -> None:
        self.pin_fake_release()
        mutable = FakeFetcher()
        mutable.immutable = False
        with self.assertRaisesRegex(plu.Refusal, "immutable"):
            plu.anchor_only(self.tree.root, mutable, log=lambda _line: None, check=True)

    def test_anchor_only_refuses_a_lock_whose_vellum_is_not_an_object(self) -> None:
        lock = json.loads(self.tree.read("pulp.lock"))
        lock["vellum"] = ["not", "an", "object"]
        (self.tree.root / "pulp.lock").write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
        with self.assertRaises(plu.Refusal) as caught:
            plu.anchor_only(self.tree.root, FakeFetcher(), log=lambda _line: None)
        self.assertIn("vellum must be an object", str(caught.exception))

    def test_an_archive_whose_notice_is_not_utf8_leaves_the_pin_unchanged(self) -> None:
        latin1 = sdk_archive_bytes(tuple((n, b"caf\xe9\n" if n.endswith("NOTICE.md") else d) for n, d in STAGEABLE))
        self.assertRefused(FakeFetcher(sdk=latin1), "is not UTF-8")

    def test_an_sdk_archive_that_cannot_be_staged_refuses(self) -> None:
        # The manifest anchor comes from staging the archive; bytes that are not
        # a tarball (or that escape the staging root) cannot give one.
        self.assertRefused(FakeFetcher(sdk=b"not a tarball"), "cannot be staged to compute its manifest")

    def test_a_checksummed_archive_the_stager_rejects_leaves_the_pin_unchanged(self) -> None:
        # Every digest matches the release, but staging needs Vellum's notice.
        bare = sdk_archive_bytes(tuple(m for m in STAGEABLE if not m[0].endswith("NOTICE.md")))
        self.assertRefused(FakeFetcher(sdk=bare), "no sdk/share/doc/Vellum/NOTICE.md")

    def test_digest_mismatch_refuses(self) -> None:
        fetcher = FakeFetcher()
        name = f"vellum-sdk-{fetcher.version}-darwin-arm64.tar.gz"
        fetcher.sums_extra = {name: sha(b"other bytes")}
        # GitHub agrees with SHA256SUMS; only the downloaded bytes differ.
        fetcher.digest_override = {name: sha(b"other bytes")}
        self.assertRefused(fetcher, "digest mismatch")

    def test_mutable_release_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.immutable = False
        self.assertRefused(fetcher, "not immutable")
        self.assertEqual(fetcher.downloads, [])

    def test_github_digest_disagreeing_with_sha256sums_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.digest_override = {f"vellum-sdk-{fetcher.version}-darwin-arm64.tar.gz": sha(b"other bytes")}
        self.assertRefused(fetcher, "GitHub records")

    def test_sha256sums_not_matching_its_github_digest_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.digest_override = {"SHA256SUMS": sha(b"another list")}
        self.assertRefused(fetcher, "SHA256SUMS does not match the digest GitHub records")

    def test_gpu_runtime_digest_mismatch_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.side_digest = sha(b"not the archive")
        fetcher.digest_override = {
            f"vellum-gpu-runtime-{fetcher.version}-darwin-arm64.tar.gz": sha(b"not the archive"),
            "vellum-gpu-runtime.sha256": sha(f"{sha(b'not the archive')}  vellum-gpu-runtime-{fetcher.version}-darwin-arm64.tar.gz\n".encode())}
        self.assertRefused(fetcher, "digest mismatch")

    def test_missing_sha256sums_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.drop_assets = {"SHA256SUMS"}
        self.assertRefused(fetcher, "no SHA256SUMS asset")

    def test_sums_without_the_sdk_entry_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.drop_sums = {f"vellum-sdk-{fetcher.version}-darwin-arm64.tar.gz"}
        self.assertRefused(fetcher, "does not list")

    def test_malformed_and_duplicate_sums_refuse(self) -> None:
        fetcher = FakeFetcher()
        fetcher.sums_text = "not a digest line\n"
        self.assertRefused(fetcher, "SHA256SUMS line 1")
        name = f"vellum-sdk-{fetcher.version}-darwin-arm64.tar.gz"
        fetcher.sums_text = f"{sha(b'sdk bytes')}  {name}\n{sha(b'sdk bytes')}  {name}\n"
        self.assertRefused(fetcher, "twice")

    def test_missing_asset_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.drop_assets = {f"vellum-gpu-runtime-{fetcher.version}-darwin-arm64.tar.gz"}
        self.assertRefused(fetcher, "no vellum-gpu-runtime")

    def test_bad_tags_refuse(self) -> None:
        for bad in ("v0.2", "0.2.4", f"{NEW_TAG}-rc1", "vX.Y.Z", ""):
            with self.subTest(tag=bad), self.assertRaises(plu.Refusal):
                run(self.tree, FakeFetcher(), tag=bad)
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_prerelease_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.prerelease = True
        self.assertRefused(fetcher, "draft or prerelease")

    def test_gpu_digest_only_in_sidecar_is_accepted_and_neither_refuses(self) -> None:
        fetcher = FakeFetcher()
        run(self.tree, fetcher, dry_run=True)  # gpu archive is not in SHA256SUMS: the sidecar carries it
        fetcher = FakeFetcher()
        fetcher.drop_assets = {"vellum-gpu-runtime.sha256"}
        self.assertRefused(fetcher, "neither SHA256SUMS nor")

    def test_sums_and_sidecar_disagreement_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.sums_extra = {f"vellum-gpu-runtime-{fetcher.version}-darwin-arm64.tar.gz": sha(b"x")}
        fetcher.side_digest = sha(b"gpu bytes")
        self.assertRefused(fetcher, "disagree")

    def test_size_mismatch_refuses(self) -> None:
        fetcher = FakeFetcher()
        fetcher.size_delta = 1
        self.assertRefused(fetcher, "bytes, the release says")

    def test_noncanonical_download_url_refuses(self) -> None:
        fetcher = FakeFetcher()
        name = f"vellum-sdk-{fetcher.version}-darwin-arm64.tar.gz"
        fetcher.url_override = {name: f"https://example.com/{name}"}
        self.assertRefused(fetcher, "is not served from")

    def test_downgrade_refuses_unless_allowed(self) -> None:
        old = "v0.0.1"
        fetcher = FakeFetcher(tag=old)
        with self.assertRaises(plu.Refusal) as caught:
            run(self.tree, fetcher, tag=old)
        self.assertIn("downgrade", str(caught.exception))
        self.assertEqual(fetcher.downloads, [])
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_changed_renderer_lock_the_skia_pin_follows_updates_the_digest(self) -> None:
        lock_bytes = renderer_lock() + b"\n"  # same content, different bytes, so a different digest
        run(self.tree, FakeFetcher(lock_bytes=lock_bytes))
        self.assertEqual(json.loads(self.tree.read("pulp.lock"))["render_toolchain"]["lock_digest"], sha(lock_bytes))

    def test_renderer_lock_the_skia_pin_does_not_follow_refuses(self) -> None:
        self.assertRefused(FakeFetcher(lock_bytes=renderer_lock("f" * 64)), "render-toolchain update")

    def test_noncanonical_lock_formatting_refuses(self) -> None:
        path = self.tree.root / "pulp.lock"
        path.write_text(json.dumps(json.loads(path.read_text(encoding="utf-8"))), encoding="utf-8")
        self.before = self.tree.snapshot()
        self.assertRefused(FakeFetcher(), "canonical formatting")

    def test_manifest_with_an_unexpected_pin_count_refuses(self) -> None:
        path = self.tree.root / "tools/deps/manifest.json"
        path.write_text(path.read_text(encoding="utf-8").replace(
            f'"ref": "{OLD_LOCK["vellum"]["sha"]}"', '"ref": "' + "0" * 40 + '"', 1), encoding="utf-8")
        self.before = self.tree.snapshot()
        with self.assertRaises(plu.Refusal):
            run(self.tree, FakeFetcher())
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_failed_write_restores_every_file(self) -> None:
        real = os.replace
        calls = []

        def flaky(src, dst):
            calls.append(dst)
            if len(calls) == 3:
                raise OSError("disk full")
            return real(src, dst)

        with mock.patch.object(plu.os, "replace", flaky), self.assertRaises(plu.Refusal):
            run(self.tree, FakeFetcher())
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_a_planted_staging_symlink_is_not_followed(self) -> None:
        outside = self.tree.root.parent / "outside-victim.txt"
        outside.write_text("keep", encoding="utf-8")
        try:
            (self.tree.root / "pulp.lock.update-tmp").symlink_to(outside)
            run(self.tree, FakeFetcher())
            self.assertEqual(outside.read_text(encoding="utf-8"), "keep")
        finally:
            outside.unlink(missing_ok=True)
        leftovers = [p.name for p in self.tree.root.rglob("*.update-tmp") if not p.is_symlink()]
        self.assertEqual(leftovers, [])

    # -- --latest and same-tag behaviour ----------------------------------------

    def test_latest_takes_the_highest_semver_not_the_newest_listed(self) -> None:
        fetcher = FakeFetcher()
        fetcher.releases = [
            listing("v9.9.9", prerelease=True),
            listing("v8.0.0", draft=True),
            listing("not-a-tag"),
            {"tag_name": "v10.0.0", "prerelease": False, "draft": False, "assets": []},  # no SDK asset
            listing(NEW_TAG),
            listing(OLD_TAG),
        ]
        self.assertEqual(plu.latest_tag(fetcher), NEW_TAG)
        self.assertEqual(run(self.tree, fetcher, tag=None, latest=True), NEW_TAG)
        self.assertEqual(json.loads(self.tree.read("pulp.lock"))["vellum"]["tag"], NEW_TAG)

    def test_latest_equal_to_the_pin_downloads_and_writes_nothing(self) -> None:
        fetcher = FakeFetcher(tag=OLD_TAG)
        fetcher.releases = [listing(OLD_TAG)]
        self.assertEqual(run(self.tree, fetcher, tag=None, latest=True), OLD_TAG)
        self.assertEqual(fetcher.downloads, [])
        self.assertEqual(self.tree.snapshot(), self.before)

    def test_latest_with_no_release_refuses(self) -> None:
        with self.assertRaises(plu.Refusal):
            run(self.tree, FakeFetcher(), tag=None, latest=True)

    def test_naming_both_or_neither_refuses(self) -> None:
        for kwargs in ({"tag": NEW_TAG, "latest": True}, {"tag": None, "latest": False}):
            with self.subTest(**kwargs), self.assertRaises(plu.Refusal):
                run(self.tree, FakeFetcher(), **kwargs)

    def test_pinned_tag_republished_with_other_bytes_refuses(self) -> None:
        fetcher = FakeFetcher(tag=OLD_TAG)
        fetcher.tag_object = {"type": "commit", "sha": OLD_LOCK["vellum"]["sha"]}
        fetcher.raw = lambda *_: renderer_lock()  # type: ignore[method-assign]
        self.assertRefused(fetcher, "no longer matches", tag=OLD_TAG)


class DependencyRecordTests(unittest.TestCase):
    def test_the_records_name_only_fields_the_lock_has(self) -> None:
        # The updater moves versions and commits, not this wording, so a field
        # the lock dropped would stay in the records through every bump.
        vellum = OLD_LOCK["vellum"]
        named = 0
        for record_file in (DEPENDENCIES, NOTICE, MANIFEST):
            text = record_file.read_text(encoding="utf-8")
            for field, entry in re.findall(r"\bvellum\.([a-z_]+)(?:\[platform\]\.([a-z_]+))?", text):
                if not field.startswith(("sdk", "gpu_runtime", "tag", "sha")):
                    continue
                named += 1
                with self.subTest(file=record_file.name, field=field, entry=entry):
                    self.assertIn(field, vellum)
                    for record in vellum[field].values() if entry else ():
                        self.assertIn(entry, record)
        self.assertGreater(named, 2)


class CommandLineTests(unittest.TestCase):
    def test_refusal_exits_one_with_a_message_and_success_writes_the_output_file(self) -> None:
        tree = Tree(self)
        out = Path(tree.dir.name) / "github-output"
        errors = io.StringIO()
        with mock.patch.object(plu, "Fetcher", lambda use_ghread=False: FakeFetcher(sdk=SDK_BYTES)), \
                contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(plu.main(["--root", str(tree.root), "--tag", "v1"]), 1)
            self.assertIn("refused", errors.getvalue())
            self.assertEqual(plu.main(["--root", str(tree.root), "--tag", NEW_TAG,
                                       "--github-output", str(out)]), 0)
        self.assertEqual(out.read_text(encoding="utf-8"), f"tag={NEW_TAG}\n")

    def test_check_exits_one_for_a_wrong_anchor_that_a_dry_run_only_reports(self) -> None:
        tree = Tree(self)
        lock = json.loads(tree.read("pulp.lock"))
        lock["vellum"].update(tag=NEW_TAG, sha=NEW_SHA)
        lock["vellum"]["sdk"]["darwin-arm64"] = {
            "url": f"{BASE}vellum-sdk-{NEW_TAG.removeprefix('v')}-darwin-arm64.tar.gz",
            "digest": sha(SDK_BYTES), "manifest_digest": "0" * 64}
        lock["vellum"]["gpu_runtime"]["darwin-arm64"] = {"digest": sha(b"gpu bytes")}
        lock["render_toolchain"]["lock_digest"] = sha(renderer_lock())
        (tree.root / "pulp.lock").write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
        with mock.patch.object(plu, "Fetcher", lambda use_ghread=False: FakeFetcher()), \
                contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(plu.main(["--root", str(tree.root), "--anchor-only", "--dry-run"]), 0)
            self.assertEqual(plu.main(["--root", str(tree.root), "--check"]), 1)
            out = tree.root / "github_output"
            with self.assertRaises(SystemExit) as refused:
                plu.main(["--root", str(tree.root), "--check", "--github-output", str(out)])
            self.assertEqual(refused.exception.code, 2)
            self.assertFalse(out.exists())

    def test_updater_names_no_network_helper_beyond_the_fetcher(self) -> None:
        self.assertTrue(UPDATER.is_file())
        self.assertIn("class Fetcher", UPDATER.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
