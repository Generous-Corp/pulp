#!/usr/bin/env python3
"""Resolve the locked web SDK for a standalone browser editor build."""

from __future__ import annotations

import argparse
import hashlib
import os
import sys
import tarfile
import tempfile
from pathlib import Path

# CMake invokes the helper with isolated Python.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle_vellum_sdk as sdk  # noqa: E402
import pulp_lock  # noqa: E402
import vellum_release as release  # noqa: E402

PACKAGE = "view/lib/cmake/VellumWebView"
REQUIRED = {
    "view/NOTICE.md", "view/include/vellum/web/browser_window_host.hpp",
    "view/lib/libvellum_web_view.a",
    *(f"{PACKAGE}/VellumWebView{part}.cmake" for part in ("Config", "Editor", "Targets", "Targets-release")),
}


def _fail(error: OSError) -> None:
    raise error


def web_manifest_digest(web: Path, source_commit: str) -> str:
    """Check the complete web/ tree that CMake will see, including on cache hits."""
    manifest = web / "manifest.json"
    if web.is_symlink() or manifest.is_symlink() or not manifest.is_file():
        raise ValueError("expected a web SDK with web/manifest.json")
    payload = manifest.read_bytes()
    record = pulp_lock.loads(payload.decode("utf-8"))
    if record.get("schema") != "vellum.web-payload.v1" or record.get("source_commit") != source_commit:
        raise ValueError("web SDK manifest schema or source commit mismatch")
    files, view = record.get("files"), record.get("view")
    if (not isinstance(files, dict) or not isinstance(view, dict)
            or files.keys() & view.keys() or not REQUIRED.issubset(view)):
        raise ValueError("incomplete web SDK manifest")
    remaining = {**files, **view}
    for base, dirs, names in os.walk(web, onerror=_fail):
        for name in dirs:
            path = Path(base) / name
            if path.is_symlink():
                raise ValueError(f"unexpected web SDK link: {path}")
        for name in names:
            path = Path(base) / name
            if path == manifest:
                continue
            key = path.relative_to(web).as_posix()
            if path.is_symlink():
                raise ValueError(f"unexpected web SDK link: {path}")
            if not path.is_file() or remaining.pop(key, None) != {
                "size": path.stat().st_size, "sha256": release.file_digest(path)
            }:
                raise ValueError(f"changed or unexpected web SDK file: {key}")
    if remaining:
        raise ValueError(f"missing web SDK file: {min(remaining)}")
    return hashlib.sha256(payload).hexdigest()


def resolve(lock: Path, build: Path, archive: Path | None, root: Path | None) -> Path:
    data = pulp_lock.load(lock)
    errors = pulp_lock.validate(data)
    if errors:
        raise ValueError("; ".join(errors))
    vellum = data["vellum"]
    pin = vellum["sdk"].get(release.WEB_SDK)
    if pin is None:
        if root and not archive:
            # A source build can supply its own package before a web SDK is pinned.
            return root.absolute()
        raise ValueError("pulp.lock has no web-wasm32 SDK. Supply VellumWebView_ROOT for a local build.")
    tag, digest = vellum["tag"], pin["digest"]
    name = release.sdk_asset_name(tag, release.WEB_SDK)
    if pin["url"] != release.download_url(tag, name):
        raise ValueError(f"pulp.lock must name the web SDK release asset {name}")

    def checked(web: Path) -> Path:
        if web_manifest_digest(web, vellum["sha"]) != pin["manifest_digest"]:
            raise ValueError("web SDK manifest digest differs from pulp.lock")
        return web / "view"

    if archive and release.file_digest(archive) != digest:
        raise ValueError("web SDK archive digest differs from pulp.lock")
    if root:
        if root.name != "view":
            raise ValueError("VellumWebView_ROOT must name the web SDK's web/view folder")
        return checked(root.absolute().parent)

    # Keep the payload private to the build. A new pin gets a different directory.
    cache = build / "_deps" / "vellum-web"
    with sdk.staging_lock(cache):
        web = cache / digest
        if web.exists() or web.is_symlink():
            return checked(web)
        if archive is None:
            archive = sdk._pinned_archive(release.Fetcher(), tag, digest, pin["url"], cache, release.WEB_SDK)
        with tempfile.TemporaryDirectory(dir=cache) as raw:
            scratch = Path(raw)
            private = sdk._private_copy(archive, scratch / "sdk.tar.gz", digest)
            unpacked = scratch / "sdk"
            unpacked.mkdir()
            sdk._safe_extract(private, unpacked, regular_only=True)
            checked(unpacked / "web")
            (unpacked / "web").rename(web)
    return web / "view"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lock", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--root", type=Path)
    args = parser.parse_args()
    try:
        print(resolve(args.lock, args.build, args.archive, args.root))
    except (OSError, ValueError, tarfile.TarError, release.Refusal) as exc:
        print(f"Vellum web SDK: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
