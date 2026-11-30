#!/usr/bin/env python3
"""Move pulp.lock's Vellum pin to a published, digest-verified Vellum release.

    python3 tools/deps/pulp_lock_update.py --latest
    python3 tools/deps/pulp_lock_update.py --tag v0.2.4 [--dry-run]

Given a Vellum release tag the updater reads the release (read-only), requires
its published SHA256SUMS, downloads the SDK and gpu-runtime archives into a
temporary directory, hashes them, resolves the tag's commit, and checks the
renderer lock at that commit. Only after every check passes does it write
anything: pulp.lock, and the places the strict dependency audit requires to
agree with it (tools/deps/manifest.json, DEPENDENCIES.md, NOTICE.md). The
archives are hashed as bytes and never extracted.

Refusals exit 1 and leave the tree untouched: a non-semver tag, a draft or
prerelease, a missing asset or SHA256SUMS entry, a digest or size mismatch, a
downgrade, a tag that no longer resolves to the pinned commit, or a renderer
lock change the Skia pin does not already follow (that is a render-toolchain
update, see .agents/skills/render-toolchain-update/SKILL.md).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path
from typing import Any, Callable

import audit
import pulp_lock

ROOT = Path(__file__).resolve().parents[2]
REPOSITORY = "Generous-Corp/vellum"
REPOSITORY_URL = f"https://github.com/{REPOSITORY}"
PLATFORM = "darwin-arm64"
RENDERER_LOCK_PATH = "gpu-runtime/renderer-lock.json"
TAG = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)$")
SUMS_LINE = re.compile(r"^([0-9a-f]{64}) [ *]([A-Za-z0-9._-]+)$")
MAX_RELEASE_PAGES = 10
CHUNK = 1 << 20


class Refusal(Exception):
    """The update was refused; nothing was written."""


def semver(tag: str) -> tuple[int, int, int]:
    match = TAG.fullmatch(tag)
    if not match:
        raise Refusal(f"{tag!r} is not a release tag such as v0.2.4")
    return tuple(int(part) for part in match.groups())  # type: ignore[return-value]


# ---------------------------------------------------------------------------
# Read-only access to the release. Tests replace Fetcher with a fake.
# ---------------------------------------------------------------------------

class Fetcher:
    """Network access: GitHub API reads, asset downloads, and raw file bytes."""

    def __init__(self, use_ghread: bool = False) -> None:
        self.use_ghread = use_ghread

    def api(self, path: str) -> Any:
        if self.use_ghread:
            result = subprocess.run(["ghread", "api", path], capture_output=True, text=True,
                                    encoding="utf-8", check=False, timeout=120)
            if result.returncode != 0:
                raise Refusal(f"ghread api {path} failed: {result.stderr.strip() or result.returncode}")
            return json.loads(result.stdout)
        request = urllib.request.Request(
            f"https://api.github.com/{path}",
            headers={"Accept": "application/vnd.github+json", "User-Agent": "pulp-lock-update"})
        token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
        if token:
            request.add_header("Authorization", f"Bearer {token}")
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                return json.load(response)
        except (OSError, ValueError) as error:
            raise Refusal(f"cannot read {path}: {error}") from error

    def download(self, url: str, destination: Path) -> None:
        request = urllib.request.Request(url, headers={"User-Agent": "pulp-lock-update"})
        try:
            with urllib.request.urlopen(request, timeout=300) as response, destination.open("wb") as out:
                shutil.copyfileobj(response, out, CHUNK)
        except OSError as error:
            raise Refusal(f"cannot download {url}: {error}") from error

    def raw(self, repository: str, commit: str, path: str) -> bytes:
        try:
            return audit.read_vellum_pin_bytes(repository, commit, path)
        except audit.VellumPinUnavailable as error:
            raise Refusal(str(error)) from error


# ---------------------------------------------------------------------------
# Resolution and verification.
# ---------------------------------------------------------------------------

def latest_tag(fetcher: Fetcher) -> str:
    """Highest semver among published, non-prerelease releases (not the newest by date)."""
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
            key = semver(name)
            if best is None or key > best[0]:
                best = (key, name)
    if best is None:
        raise Refusal("no published, non-prerelease Vellum release found")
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


def tag_commit(fetcher: Fetcher, tag: str) -> str:
    """The commit a tag points at, dereferencing annotated (and nested) tag objects."""
    ref = fetcher.api(f"repos/{REPOSITORY}/git/ref/tags/{tag}")
    if not isinstance(ref, dict) or ref.get("ref") != f"refs/tags/{tag}":
        raise Refusal(f"tag {tag} did not resolve to exactly refs/tags/{tag}")
    obj = ref.get("object") or {}
    for _ in range(5):
        kind, sha = obj.get("type"), obj.get("sha", "")
        if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{40}", sha):
            raise Refusal(f"tag {tag} resolves to a malformed object id")
        if kind == "commit":
            return sha
        if kind != "tag":
            raise Refusal(f"tag {tag} points at a {kind}, not a commit")
        obj = (fetcher.api(f"repos/{REPOSITORY}/git/tags/{sha}") or {}).get("object") or {}
    raise Refusal(f"tag {tag} is nested too deeply")


class Verified:
    """Everything proved about one release; built only after every check passed."""

    def __init__(self, tag: str, sha: str, sdk_url: str, sdk_digest: str, gpu_digest: str,
                 renderer_lock: bytes, sdk_archive: Path, gpu_archive: Path) -> None:
        self.tag, self.sha, self.sdk_url = tag, sha, sdk_url
        self.sdk_digest, self.gpu_digest = sdk_digest, gpu_digest
        self.renderer_lock = renderer_lock
        self.sdk_archive, self.gpu_archive = sdk_archive, gpu_archive


def verify_release(fetcher: Fetcher, tag: str, workdir: Path) -> Verified:
    semver(tag)
    version = tag.removeprefix("v")
    release = fetcher.api(f"repos/{REPOSITORY}/releases/tags/{tag}")
    if not isinstance(release, dict) or release.get("tag_name") != tag:
        raise Refusal(f"release for {tag} not found")
    if release.get("draft") or release.get("prerelease"):
        raise Refusal(f"{tag} is a draft or prerelease")
    assets = {a["name"]: a for a in release.get("assets", []) if isinstance(a, dict) and "name" in a}
    sdk_name = f"vellum-sdk-{version}-{PLATFORM}.tar.gz"
    gpu_name = f"vellum-gpu-runtime-{version}-{PLATFORM}.tar.gz"
    for needed in ("SHA256SUMS", sdk_name, gpu_name):
        if needed not in assets:
            raise Refusal(f"release {tag} has no {needed} asset")
    canonical = f"{REPOSITORY_URL}/releases/download/{tag}/"
    for name in ("SHA256SUMS", sdk_name, gpu_name, "vellum-gpu-runtime.sha256"):
        asset = assets.get(name)
        if asset is not None and asset.get("browser_download_url") != canonical + name:
            raise Refusal(f"{name} is not served from {canonical}")

    def fetch(name: str) -> Path:
        destination = workdir / name
        fetcher.download(canonical + name, destination)
        size = assets[name].get("size")
        if isinstance(size, int) and destination.stat().st_size != size:
            raise Refusal(f"{name} is {destination.stat().st_size} bytes, the release says {size}")
        return destination

    sums = parse_sums(fetch("SHA256SUMS").read_text(encoding="utf-8"))
    if sdk_name not in sums:
        raise Refusal(f"SHA256SUMS does not list {sdk_name}")
    expected_gpu = {sums[gpu_name]} if gpu_name in sums else set()
    if "vellum-gpu-runtime.sha256" in assets:
        side = parse_sums(fetch("vellum-gpu-runtime.sha256").read_text(encoding="utf-8"))
        if gpu_name in side:
            expected_gpu.add(side[gpu_name])
    if not expected_gpu:
        raise Refusal(f"neither SHA256SUMS nor vellum-gpu-runtime.sha256 lists {gpu_name}")
    if len(expected_gpu) != 1:
        raise Refusal(f"SHA256SUMS and vellum-gpu-runtime.sha256 disagree on {gpu_name}")

    sdk_archive, gpu_archive = fetch(sdk_name), fetch(gpu_name)
    sdk_digest, gpu_digest = file_digest(sdk_archive), file_digest(gpu_archive)
    if sdk_digest != sums[sdk_name]:
        raise Refusal(f"{sdk_name} digest mismatch: published {sums[sdk_name]}, downloaded {sdk_digest}")
    if gpu_digest != next(iter(expected_gpu)):
        raise Refusal(f"{gpu_name} digest mismatch: published {next(iter(expected_gpu))}, downloaded {gpu_digest}")

    sha = tag_commit(fetcher, tag)
    renderer_lock = fetcher.raw(REPOSITORY_URL, sha, RENDERER_LOCK_PATH)
    return Verified(tag, sha, canonical + sdk_name, sdk_digest, gpu_digest, renderer_lock,
                    sdk_archive, gpu_archive)


# ---------------------------------------------------------------------------
# Rewriting the files that must agree with the lock.
# ---------------------------------------------------------------------------

def _replace_exactly(text: str, old: str, new: str, count: int, what: str) -> str:
    found = text.count(old)
    if found != count:
        raise Refusal(f"{what}: expected {count} occurrence(s) of {old!r}, found {found}")
    return text.replace(old, new)


def _sub_exactly(pattern: str, replacement: str, text: str, what: str, flags: int = 0) -> str:
    result, found = re.subn(pattern, replacement, text, flags=flags)
    if found != 1:
        raise Refusal(f"{what}: expected one match, found {found}")
    return result


def rewrite_lock(lock_text: str, old: dict[str, Any], v: Verified, renderer_digest: str) -> str:
    if json.dumps(old, indent=2) + "\n" != lock_text:
        raise Refusal("pulp.lock is not in canonical formatting (2-space JSON, trailing newline); "
                      "refusing to reformat it")
    new = json.loads(lock_text)
    new["vellum"].update(tag=v.tag, sha=v.sha, sdk_url=v.sdk_url,
                         sdk_digest=v.sdk_digest, gpu_runtime_digest=v.gpu_digest)
    new["render_toolchain"]["lock_digest"] = renderer_digest
    return json.dumps(new, indent=2) + "\n"


def rewrite_manifest(text: str, old_tag: str, old_sha: str, new_tag: str, new_sha: str) -> str:
    old_v, new_v = old_tag.removeprefix("v"), new_tag.removeprefix("v")
    out = _replace_exactly(text, old_sha, new_sha, 3, "manifest.json commit pins")
    out = _replace_exactly(out, f'"version": "{old_v} ({old_sha[:8]})"',
                           f'"version": "{new_v} ({new_sha[:8]})"', 1, "manifest.json vellum-gpu-runtime version")
    out = _sub_exactly(r'("name": "vellum-sdk",(?:(?!\n    \}).)*?"version": ")' + re.escape(old_v) + '"',
                       lambda m: m.group(1) + new_v + '"', out, "manifest.json vellum-sdk version", re.S)
    # The text edit must equal the intended structured edit, nothing more.
    expected = json.loads(text)
    for dep in expected["dependencies"]:
        if dep.get("name") == "vellum-gpu-runtime":
            dep["version"] = f"{new_v} ({new_sha[:8]})"
            dep["upstream"]["ref"] = dep["upstream"]["commit"] = new_sha
        elif dep.get("name") == "vellum-sdk":
            dep["version"] = new_v
        elif dep.get("name") == "Skia":
            dep["vellum_renderer_drift_check"]["commit"] = new_sha
    if json.loads(out) != expected:
        raise Refusal("manifest.json edit changed more than the Vellum pin fields")
    return out


def rewrite_dependencies_md(text: str, old_tag: str, old_sha: str, new_tag: str, new_sha: str) -> str:
    old_v, new_v = old_tag.removeprefix("v"), new_tag.removeprefix("v")
    out = _sub_exactly(r"(?m)^(\| vellum-gpu-runtime \| )" + re.escape(f"{old_v} ({old_sha[:8]})") + r" \|",
                       lambda m: f"{m.group(1)}{new_v} ({new_sha[:8]}) |", text,
                       "DEPENDENCIES.md vellum-gpu-runtime row")
    return _sub_exactly(r"(?m)^(\| vellum-sdk \| )" + re.escape(old_v) + r" \|",
                        lambda m: f"{m.group(1)}{new_v} |", out, "DEPENDENCIES.md vellum-sdk row")


def rewrite_notice_md(text: str, old_sha: str, new_sha: str) -> str:
    return _replace_exactly(text, old_sha, new_sha, 1, "NOTICE.md gpu-runtime commit")


def check_staged(root: Path, lock_text: str, manifest_text: str, v: Verified) -> None:
    """Run the strict lock validation and the audit's agreement checks on the staged result."""
    new_lock = json.loads(lock_text)
    problems = pulp_lock.validate(new_lock, tag_sha=v.sha, sdk_archive=v.sdk_archive,
                                  gpu_archive=v.gpu_archive)
    manifest = json.loads(manifest_text)["dependencies"]

    def read_bytes(_repository: str, commit: str, path: str) -> bytes:
        if commit != v.sha or path != RENDERER_LOCK_PATH:
            raise audit.VellumPinUnavailable(f"unexpected read of {commit}:{path}")
        return v.renderer_lock

    with tempfile.TemporaryDirectory() as staging:
        (Path(staging) / "pulp.lock").write_text(lock_text, encoding="utf-8")
        problems += audit.pulp_lock_agreement(manifest, Path(staging), read_bytes)
    status, drift = audit.vellum_renderer_drift(
        manifest, lambda r, c, p: read_bytes(r, c, p).decode("utf-8"))
    if status in ("mismatch", "unavailable") or drift:
        problems += drift or [f"renderer pin check is {status}"]
    if problems:
        raise Refusal(
            "the new pin fails the strict audit; if the renderer lock changed this is a "
            "render-toolchain update (Skia pin first):\n  - " + "\n  - ".join(problems))


def write_all(files: dict[Path, str]) -> None:
    """Replace every file, or none: originals are restored if any replacement fails."""
    originals = {path: path.read_bytes() for path in files}
    done: list[Path] = []
    try:
        for path, text in files.items():
            # mkstemp creates the file exclusively (O_EXCL, mode 0600): a planted
            # symlink at a predictable name cannot redirect the write.
            handle, name = tempfile.mkstemp(prefix=path.name + ".", suffix=".update-tmp", dir=path.parent)
            temporary = Path(name)
            try:
                with os.fdopen(handle, "w", encoding="utf-8", newline="") as stream:
                    stream.write(text)
                os.chmod(temporary, path.stat().st_mode & 0o7777)
                os.replace(temporary, path)
            finally:
                temporary.unlink(missing_ok=True)
            done.append(path)
    except OSError as error:
        for path in done:
            path.write_bytes(originals[path])
        raise Refusal(f"could not write {error.filename}: {error}") from error


def update(root: Path, fetcher: Fetcher, *, tag: str | None, latest: bool,
           allow_downgrade: bool = False, dry_run: bool = False,
           log: Callable[[str], None] = print) -> str:
    """Move the pin; returns the tag now pinned. Raises Refusal and writes nothing on any failure."""
    lock_path = root / "pulp.lock"
    lock_text = lock_path.read_text(encoding="utf-8")
    old = pulp_lock.load(lock_path)
    errors = pulp_lock.validate(old)
    if errors:
        raise Refusal("current pulp.lock is invalid: " + "; ".join(errors))
    current = old["vellum"]["tag"]
    if latest == (tag is not None):
        raise Refusal("name exactly one of a tag or --latest")
    target = latest_tag(fetcher) if latest else tag
    assert target is not None
    if semver(target) < semver(current) and not allow_downgrade:
        raise Refusal(f"{target} is older than the pinned {current}; refusing to downgrade")
    if latest and target == current:
        log(f"pulp.lock already pins the newest Vellum release, {current}")
        return current

    with tempfile.TemporaryDirectory(prefix="vellum-release-") as scratch:
        verified = verify_release(fetcher, target, Path(scratch))
        if target == current:
            same = (verified.sha, verified.sdk_digest, verified.gpu_digest) == (
                old["vellum"]["sha"], old["vellum"]["sdk_digest"], old["vellum"]["gpu_runtime_digest"])
            if not same:
                raise Refusal(f"{current} is pinned but the published release no longer matches the lock")
            log(f"pulp.lock matches the published {current}")
            return current
        renderer_digest = hashlib.sha256(verified.renderer_lock).hexdigest()
        new_lock = rewrite_lock(lock_text, old, verified, renderer_digest)
        old_sha = old["vellum"]["sha"]
        manifest_path = root / "tools/deps/manifest.json"
        deps_path, notice_path = root / "DEPENDENCIES.md", root / "NOTICE.md"
        new_manifest = rewrite_manifest(manifest_path.read_text(encoding="utf-8"),
                                        current, old_sha, target, verified.sha)
        new_deps = rewrite_dependencies_md(deps_path.read_text(encoding="utf-8"),
                                           current, old_sha, target, verified.sha)
        new_notice = rewrite_notice_md(notice_path.read_text(encoding="utf-8"), old_sha, verified.sha)
        check_staged(root, new_lock, new_manifest, verified)
        if dry_run:
            log(f"dry run: {current} -> {target} verified; nothing written")
            return target
        write_all({lock_path: new_lock, manifest_path: new_manifest,
                   deps_path: new_deps, notice_path: new_notice})
    log(f"pinned Vellum {target} ({verified.sha})")
    return target


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    which = parser.add_mutually_exclusive_group(required=True)
    which.add_argument("--tag", help="Vellum release tag, for example v0.2.4")
    which.add_argument("--latest", action="store_true", help="the highest published non-prerelease tag")
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--ghread", action="store_true", help="read the API through the ghread wrapper")
    parser.add_argument("--allow-downgrade", action="store_true")
    parser.add_argument("--dry-run", action="store_true", help="verify everything, write nothing")
    parser.add_argument("--github-output", type=Path, help="append tag=<pinned tag> for a workflow step")
    args = parser.parse_args(argv)
    try:
        pinned = update(args.root, Fetcher(args.ghread), tag=args.tag, latest=args.latest,
                        allow_downgrade=args.allow_downgrade, dry_run=args.dry_run)
    except Refusal as error:
        print(f"pulp_lock_update: refused: {error}", file=sys.stderr)
        return 1
    if args.github_output:
        with args.github_output.open("a", encoding="utf-8") as handle:
            handle.write(f"tag={pinned}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
