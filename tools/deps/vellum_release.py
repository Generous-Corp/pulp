#!/usr/bin/env python3
"""Resolve and verify published Vellum releases.

The read-only half of moving to a Vellum release: list releases, pick the
highest published non-prerelease tag, read the release's SHA256SUMS (and the
gpu-runtime archive's own checksum file), and download an asset only if its
bytes match the published digest. pulp.lock's updater and the
configure-time SDK fetch (tools/scripts/bundle_vellum_sdk.py) both use it, so a
release is judged the same way wherever it is consumed.

These are integrity checks: an asset must match the release's own SHA256SUMS
and the digest GitHub records for it, and the release must be immutable. They
do not prove who published the release; a pinned release is anchored by the
digest pulp.lock records.

Tests replace Fetcher with a fake; nothing here writes outside the destination
the caller names.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import tempfile
import time
import urllib.request
from pathlib import Path
from typing import Any, Iterable

REPOSITORY = "Generous-Corp/vellum"
REPOSITORY_URL = f"https://github.com/{REPOSITORY}"
PLATFORM = "darwin-arm64"
WEB_SDK = "web-wasm32"
# The platform names Pulp's configure can derive for a target, spelled the way
# Vellum names its release archives (tools/cmake/PulpVellumLock.cmake).
PLATFORMS = (
    "darwin-arm64", "darwin-universal", "darwin-x64",
    "ios-device-arm64", "ios-simulator-arm64",
    "android-arm64-v8a", "android-x86_64",
    "linux-arm64", "linux-x64", "windows-arm64", "windows-x64",
)
TAG = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)$")
SUMS_LINE = re.compile(r"^([0-9a-f]{64}) [ *]([A-Za-z0-9._-]+)$")
MAX_RELEASE_PAGES = 10
CHUNK = 1 << 20
GPU_SIDECAR = "vellum-gpu-runtime.sha256"


class Refusal(Exception):
    """The release was refused; nothing was written."""


def semver(tag: str) -> tuple[int, int, int]:
    match = TAG.fullmatch(tag)
    if not match:
        raise Refusal(f"{tag!r} is not a release tag such as v0.2.4")
    return tuple(int(part) for part in match.groups())  # type: ignore[return-value]


def sdk_asset_name(tag: str, platform: str = PLATFORM) -> str:
    return f"vellum-sdk-{tag.removeprefix('v')}-{platform}.tar.gz"


def gpu_asset_name(tag: str, platform: str = PLATFORM) -> str:
    return f"vellum-gpu-runtime-{tag.removeprefix('v')}-{platform}.tar.gz"


def gpu_checksum_names(platform: str = PLATFORM) -> tuple[str, str]:
    """The checksum files that can list a gpu-runtime archive.

    vellum-gpu-runtime.sha256 lists the darwin-arm64 archive. Each other
    platform's archive has a checksum file named for that platform.
    """
    return GPU_SIDECAR, f"vellum-gpu-runtime-{platform}.sha256"


def published_platforms(names: Iterable[str], tag: str) -> tuple[list[str], list[str]]:
    """The known platforms whose SDK and gpu-runtime archives are among <names>."""
    present = set(names)
    return ([p for p in (*PLATFORMS, WEB_SDK) if sdk_asset_name(tag, p) in present],
            [p for p in PLATFORMS if gpu_asset_name(tag, p) in present])


def download_url(tag: str, name: str) -> str:
    return f"{REPOSITORY_URL}/releases/download/{tag}/{name}"


class Fetcher:
    """Network access: GitHub API reads and asset downloads."""

    user_agent = "pulp-vellum-release"

    def __init__(self, timeout: float = 60, attempts: int = 3) -> None:
        self.timeout = timeout
        self.attempts = attempts

    def api(self, path: str) -> Any:
        request = urllib.request.Request(
            f"https://api.github.com/{path}",
            headers={"Accept": "application/vnd.github+json", "User-Agent": self.user_agent})
        token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
        if token:
            request.add_header("Authorization", f"Bearer {token}")
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                return json.load(response)
        except (OSError, ValueError) as error:
            raise Refusal(f"cannot read {path}: {error}") from error

    def download(self, url: str, destination: Path) -> None:
        """Download to a temporary sibling and rename, so a cut-off transfer leaves nothing."""
        destination.parent.mkdir(parents=True, exist_ok=True)
        last: OSError | None = None
        for attempt in range(self.attempts):
            handle, raw = tempfile.mkstemp(prefix=f".{destination.name}-", dir=destination.parent)
            os.close(handle)
            partial = Path(raw)
            try:
                request = urllib.request.Request(url, headers={"User-Agent": self.user_agent})
                with urllib.request.urlopen(request, timeout=self.timeout) as response, \
                        partial.open("wb") as out:
                    shutil.copyfileobj(response, out, CHUNK)
                os.replace(partial, destination)
                return
            except OSError as error:
                last = error
                partial.unlink(missing_ok=True)
                if attempt + 1 < self.attempts:
                    time.sleep(2 * (attempt + 1))
        raise Refusal(f"cannot download {url}: {last}")


def latest_tag(fetcher: Fetcher, platform: str = PLATFORM, *,
               sdk_platforms: tuple[str, ...] | None = None,
               gpu_platforms: tuple[str, ...] = ()) -> str:
    """Highest semver among published, non-prerelease releases (not the newest by date).

    Require the SDK for <platform> by default, or all explicitly named SDK
    and gpu-runtime assets when choosing a new lock pin.
    """
    if sdk_platforms is None:
        sdk_platforms = (platform,)
    best: tuple[tuple[int, int, int], str] | None = None
    for page in range(1, MAX_RELEASE_PAGES + 1):
        releases = fetcher.api(f"repos/{REPOSITORY}/releases?per_page=100&page={page}")
        if not isinstance(releases, list):
            raise Refusal("releases listing is not a list")
        if not releases:
            break
        for release in releases:
            name = release.get("tag_name", "")
            if release.get("draft") or release.get("prerelease") or not TAG.fullmatch(name):
                continue
            names = {a.get("name") for a in release.get("assets", []) if isinstance(a, dict)}
            required = {sdk_asset_name(name, key) for key in sdk_platforms}
            required.update(gpu_asset_name(name, key) for key in gpu_platforms)
            if not required <= names:
                continue
            key = semver(name)
            if best is None or key > best[0]:
                best = (key, name)
    if best is None:
        if sdk_platforms == (platform,) and not gpu_platforms:
            raise Refusal(f"no published, non-prerelease Vellum release with a {platform} SDK found")
        raise Refusal("no published, non-prerelease Vellum release carries all platforms in pulp.lock")
    return best[1]


def parse_sums(text: str) -> dict[str, str]:
    """SHA256SUMS as {file name: digest}; any malformed or repeated line refuses."""
    sums: dict[str, str] = {}
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        match = SUMS_LINE.fullmatch(line)
        if not match:
            raise Refusal(f"SHA256SUMS line {number} is not '<64 hex>  <name>'")
        digest, name = match.groups()
        if name in sums:
            raise Refusal(f"SHA256SUMS lists {name} twice")
        sums[name] = digest
    return sums


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(CHUNK), b""):
            digest.update(chunk)
    return digest.hexdigest()


class Release:
    """A published release's assets and the digests it publishes for them."""

    def __init__(self, tag: str, assets: dict[str, dict[str, Any]], digests: dict[str, str]) -> None:
        self.tag, self.assets, self.digests = tag, assets, digests

    def fetch(self, fetcher: Fetcher, name: str, destination: Path) -> Path:
        """Download one asset and refuse it unless its size and digest match the release."""
        if name not in self.assets:
            raise Refusal(f"release {self.tag} has no {name} asset")
        if name not in self.digests:
            raise Refusal(f"release {self.tag} publishes no checksum for {name}")
        fetcher.download(download_url(self.tag, name), destination)
        size = self.assets[name].get("size")
        if isinstance(size, int) and destination.stat().st_size != size:
            actual = destination.stat().st_size
            destination.unlink(missing_ok=True)
            raise Refusal(f"{name} is {actual} bytes, the release says {size}")
        actual_digest = file_digest(destination)
        if actual_digest != self.digests[name]:
            destination.unlink(missing_ok=True)
            raise Refusal(f"{name} digest mismatch: published {self.digests[name]}, "
                          f"downloaded {actual_digest}")
        return destination


def read_release(fetcher: Fetcher, tag: str, workdir: Path, *, platform: str = PLATFORM,
                 need_gpu: bool = True, need_sdk: bool = True) -> Release:
    """Read a release and its published checksums; downloads only the checksum files.

    The release must be immutable. SHA256SUMS must list the SDK archive. The
    gpu-runtime archive's digest comes from SHA256SUMS or a checksum file of
    its own (gpu_checksum_names), and all that list it must agree. A file named
    for the platform must list that platform's archive. Every
    asset used must be served from the release's own download URL and carry the
    sha256 digest GitHub records for it; the checksum files must hash to theirs,
    and each archive's must equal the checksum the release publishes.
    """
    semver(tag)
    release = fetcher.api(f"repos/{REPOSITORY}/releases/tags/{tag}")
    if not isinstance(release, dict) or release.get("tag_name") != tag:
        raise Refusal(f"release for {tag} not found")
    if release.get("draft") or release.get("prerelease"):
        raise Refusal(f"{tag} is a draft or prerelease")
    if release.get("immutable") is not True:
        raise Refusal(f"release {tag} is not immutable, so its assets could be replaced")
    assets = {a["name"]: a for a in release.get("assets", []) if isinstance(a, dict) and "name" in a}
    sdk_name, gpu_name = sdk_asset_name(tag, platform), gpu_asset_name(tag, platform)
    needed = ["SHA256SUMS"] + ([sdk_name] if need_sdk else []) + ([gpu_name] if need_gpu else [])
    for name in needed:
        if name not in assets:
            raise Refusal(f"release {tag} has no {name} asset")
    canonical = download_url(tag, "")
    sidecars = gpu_checksum_names(platform)
    for name in ("SHA256SUMS", sdk_name, gpu_name, *sidecars):
        asset = assets.get(name)
        if asset is not None and asset.get("browser_download_url") != canonical + name:
            raise Refusal(f"{name} is not served from {canonical}")

    def recorded(name: str) -> str:
        """The sha256 GitHub records for an asset; every asset used must have one."""
        value = assets[name].get("digest")
        if not isinstance(value, str) or not re.fullmatch(r"sha256:[0-9a-f]{64}", value):
            raise Refusal(f"release {tag} records no sha256 digest for {name}")
        return value.removeprefix("sha256:")

    def text_of(name: str) -> str:
        destination = workdir / name
        fetcher.download(canonical + name, destination)
        size = assets[name].get("size")
        if isinstance(size, int) and destination.stat().st_size != size:
            raise Refusal(f"{name} is {destination.stat().st_size} bytes, the release says {size}")
        if file_digest(destination) != recorded(name):
            raise Refusal(f"{name} does not match the digest GitHub records for it")
        return destination.read_text(encoding="utf-8")

    sums = parse_sums(text_of("SHA256SUMS"))
    digests = {}
    if need_sdk:
        if sdk_name not in sums:
            raise Refusal(f"SHA256SUMS does not list {sdk_name}")
        digests[sdk_name] = sums[sdk_name]
    expected_gpu = {sums[gpu_name]} if gpu_name in sums else set()
    for sidecar in sidecars:
        if sidecar in assets:
            side = parse_sums(text_of(sidecar))
            if gpu_name in side:
                expected_gpu.add(side[gpu_name])
            elif sidecar != GPU_SIDECAR:
                raise Refusal(f"{sidecar} does not list {gpu_name}")
    if len(expected_gpu) > 1:
        raise Refusal(f"SHA256SUMS and {' or '.join(sidecars)} disagree on {gpu_name}")
    if expected_gpu:
        digests[gpu_name] = next(iter(expected_gpu))
    elif need_gpu:
        raise Refusal(f"neither SHA256SUMS nor {' or '.join(sidecars)} lists {gpu_name}")
    for name, digest in digests.items():
        if name in assets and recorded(name) != digest:
            source = "SHA256SUMS" if name in sums else "its checksum file"
            raise Refusal(f"{name}: {source} says {digest}, GitHub records {recorded(name)}")
    return Release(tag, assets, digests)
