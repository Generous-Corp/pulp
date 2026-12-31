#!/usr/bin/env python3
"""Move pulp.lock's Vellum pin to a published, digest-verified Vellum release.

    python3 tools/deps/pulp_lock_update.py --latest
    python3 tools/deps/pulp_lock_update.py --tag v0.2.4 [--dry-run]
    python3 tools/deps/pulp_lock_update.py --anchor-only [--dry-run]
    python3 tools/deps/pulp_lock_update.py --check

The lock gains an entry for every platform the release publishes that Pulp can
name (vellum_release.published_platforms). A platform already in the lock must be in the
release, so an entry is never dropped. Naming the pinned tag again adds the
platforms a pin made without them left out. A new platform whose verified SDK
archive cannot be staged is reported and gets no entry.

``--anchor-only`` keeps the pinned release and recomputes the manifest anchor
for each SDK archive. Every other pin must already match the release.
Successful writes use pulp.lock.v2, including updates from the v1 Darwin pin.

``--check`` writes nothing and exits 1 unless every pin, manifest anchors
included, matches the published release. tools/ci/vellum_pin_check.py runs it on
pull requests that change pulp.lock. It reads only pulp.lock under ``--root``.

Given a Vellum release tag the updater reads the release (read-only), requires
its published SHA256SUMS, downloads the SDK and gpu-runtime archives into a
temporary directory, hashes them, resolves the tag's commit, and checks the
renderer lock at that commit. It also extracts the SDK archive the way staging
does (tools/scripts/bundle_vellum_sdk.py) and records the sha256 of the staging
manifest produced for each platform, which anchors that platform's staged
copy. Only after every check passes does it write anything: pulp.lock, and the
places the strict dependency audit requires to agree with it
(tools/deps/manifest.json, DEPENDENCIES.md, NOTICE.md).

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
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Any, Callable

import audit
import pulp_lock
import vellum_release

sys.path.append(str(Path(__file__).resolve().parents[2] / "tools" / "scripts"))
from bundle_vellum_sdk import archive_manifest_digest  # noqa: E402
from vellum_release import (REPOSITORY, REPOSITORY_URL, Refusal, file_digest,
                            latest_tag, parse_sums, semver)

ROOT = Path(__file__).resolve().parents[2]
RENDERER_LOCK_PATH = "gpu-runtime/renderer-lock.json"

__all__ = ["Fetcher", "Refusal", "file_digest", "latest_tag", "parse_sums", "semver", "update"]


# ---------------------------------------------------------------------------
# Read-only access to the release. Tests replace Fetcher with a fake.
# Release lookup and checksum rules live in vellum_release.py, shared with the
# configure-time SDK fetch.
# ---------------------------------------------------------------------------

class Fetcher(vellum_release.Fetcher):
    """Network access: GitHub API reads, asset downloads, and raw file bytes."""

    user_agent = "pulp-lock-update"

    def __init__(self, use_ghread: bool = False) -> None:
        super().__init__(timeout=300)
        self.use_ghread = use_ghread

    def api(self, path: str) -> Any:
        if self.use_ghread:
            result = subprocess.run(["ghread", "api", path], capture_output=True, text=True,
                                    encoding="utf-8", check=False, timeout=120)
            if result.returncode != 0:
                raise Refusal(f"ghread api {path} failed: {result.stderr.strip() or result.returncode}")
            return json.loads(result.stdout)
        return super().api(path)

    def raw(self, repository: str, commit: str, path: str) -> bytes:
        try:
            return audit.read_vellum_pin_bytes(repository, commit, path)
        except audit.VellumPinUnavailable as error:
            raise Refusal(str(error)) from error


# ---------------------------------------------------------------------------
# Resolution and verification.
# ---------------------------------------------------------------------------

def tag_commit(fetcher: Fetcher, tag: str) -> str:
    """The commit a tag points at, dereferencing annotated (and nested) tag objects."""
    ref = fetcher.api(f"repos/{REPOSITORY}/git/ref/tags/{tag}")
    if not isinstance(ref, dict) or ref.get("ref") != f"refs/tags/{tag}":
        raise Refusal(f"tag {tag} did not resolve to exactly refs/tags/{tag}")
    obj = ref.get("object") or {}
    for _ in range(5):
        kind, sha = obj.get("type"), obj.get("sha", "")
        if not isinstance(sha, str) or not re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", sha):
            raise Refusal(f"tag {tag} resolves to a malformed object id")
        if kind == "commit":
            return sha
        if kind != "tag":
            raise Refusal(f"tag {tag} points at a {kind}, not a commit")
        obj = (fetcher.api(f"repos/{REPOSITORY}/git/tags/{sha}") or {}).get("object") or {}
    raise Refusal(f"tag {tag} is nested too deeply")


class Verified:
    """Everything proved about one release; built only after every check passed."""

    def __init__(self, tag: str, sha: str, renderer_lock: bytes) -> None:
        self.tag, self.sha = tag, sha
        self.renderer_lock = renderer_lock
        self.sdk: dict[str, dict[str, str]] = {}
        self.gpu_runtime: dict[str, dict[str, str]] = {}
        self.sdk_archives: dict[str, Path] = {}
        self.gpu_archives: dict[str, Path] = {}
        self.left_out: dict[str, str] = {}  # published platforms whose SDK cannot be staged


def release_assets(fetcher: Fetcher, tag: str) -> set[str]:
    """The asset names of release <tag>; read_release verifies each one used."""
    release = fetcher.api(f"repos/{REPOSITORY}/releases/tags/{tag}")
    assets = release.get("assets") if isinstance(release, dict) else None
    if not isinstance(assets, list):
        raise Refusal(f"release for {tag} not found")
    return {a["name"] for a in assets if isinstance(a, dict) and isinstance(a.get("name"), str)}


def verify_release(fetcher: Fetcher, tag: str, workdir: Path, vellum: dict, *,
                   add_published: bool = False) -> Verified:
    """Verify every archive the lock pins, and with <add_published> every other one it could."""
    sdk_platforms, gpu_platforms = set(vellum["sdk"]), set(vellum["gpu_runtime"])
    if add_published:
        semver(tag)
        sdk_published, gpu_published = vellum_release.published_platforms(
            release_assets(fetcher, tag), tag)
        sdk_platforms.update(sdk_published)
        gpu_platforms.update(gpu_published)
    platforms = sorted(sdk_platforms | gpu_platforms)
    if not platforms:
        raise Refusal("pulp.lock has no Vellum SDK or gpu-runtime platforms to update")
    sha = tag_commit(fetcher, tag)
    verified = Verified(tag, sha, fetcher.raw(REPOSITORY_URL, sha, RENDERER_LOCK_PATH))
    for platform in platforms:
        need_sdk = platform in sdk_platforms
        need_gpu = platform in gpu_platforms
        release = vellum_release.read_release(fetcher, tag, workdir, platform=platform,
                                             need_sdk=need_sdk, need_gpu=need_gpu)
        if need_sdk:
            name = vellum_release.sdk_asset_name(tag, platform)
            archive = release.fetch(fetcher, name, workdir / name)
            digest = release.digests[name]
            try:
                manifest = archive_manifest_digest(archive, digest, platform=platform, source_commit=sha)
            except (OSError, ValueError, tarfile.TarError) as error:
                if platform not in vellum["sdk"]:
                    # Its bytes match the release, but Pulp could not stage it. That
                    # must not hold back the platforms the lock already pins.
                    verified.left_out[platform] = str(error)
                    archive.unlink()
                    continue
                raise Refusal(f"{name} cannot be staged to compute its manifest: {error}") from error
            verified.sdk[platform] = {"url": vellum_release.download_url(tag, name),
                                      "digest": digest, "manifest_digest": manifest}
            verified.sdk_archives[platform] = archive
        if need_gpu:
            name = vellum_release.gpu_asset_name(tag, platform)
            verified.gpu_archives[platform] = release.fetch(fetcher, name, workdir / name)
            verified.gpu_runtime[platform] = {"digest": release.digests[name]}
    return verified


def lock_v2(lock: dict[str, Any], *, repair_anchor: bool = False) -> dict[str, Any]:
    """Convert the single-platform v1 layout, preserving every pin."""
    if lock.get("schema") != "pulp.lock.v1":
        return lock
    vellum = lock.get("vellum")
    required = {"tag", "sha", "sdk_url", "sdk_digest", "gpu_runtime_digest"}
    allowed = required | {"sdk_manifest_digest"}
    if (not isinstance(vellum, dict) or not required <= vellum.keys() <= allowed
            or (not repair_anchor and vellum.keys() != allowed)):
        raise Refusal("current pulp.lock has invalid v1 Vellum fields")
    return {
        **lock, "schema": "pulp.lock.v2",
        "vellum": {
            "tag": vellum["tag"], "sha": vellum["sha"],
            "sdk": {"darwin-arm64": {"url": vellum["sdk_url"], "digest": vellum["sdk_digest"],
                                     "manifest_digest": vellum.get("sdk_manifest_digest")}},
            "gpu_runtime": {"darwin-arm64": {"digest": vellum["gpu_runtime_digest"]}},
        },
    }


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
    new = lock_v2(json.loads(lock_text))
    new["vellum"].update(tag=v.tag, sha=v.sha, sdk=v.sdk, gpu_runtime=v.gpu_runtime)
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
    problems = []
    for platform in v.sdk_archives.keys() | v.gpu_archives.keys():
        problems += pulp_lock.validate(new_lock, tag_sha=v.sha, platform=platform,
                                       sdk_archive=v.sdk_archives.get(platform),
                                       gpu_archive=v.gpu_archives.get(platform))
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


def anchor_only(root: Path, fetcher: Fetcher, *, dry_run: bool = False, check: bool = False,
                log: Callable[[str], None] = print) -> str:
    """Recompute the pinned SDK manifest anchors; writes only pulp.lock.

    With <check> it writes nothing and refuses anchors that are not current.
    """
    lock_path = root / "pulp.lock"
    # Bytes, because text mode would hide a CRLF from the formatting check below.
    lock_text = lock_path.read_bytes().decode("utf-8")
    original = pulp_lock.load(lock_path)
    old = lock_v2(original, repair_anchor=True)
    # Every field but the anchors must already be valid.
    probe = json.loads(json.dumps(old))
    vellum = probe.get("vellum")
    sdk_map = vellum.get("sdk") if isinstance(vellum, dict) else None
    if isinstance(sdk_map, dict):
        for entry in sdk_map.values():
            if isinstance(entry, dict):
                entry["manifest_digest"] = "0" * 64
    errors = pulp_lock.validate(probe)
    if errors:
        raise Refusal("current pulp.lock is invalid apart from its manifest anchor: " + "; ".join(errors))
    if json.dumps(original, indent=2) + "\n" != lock_text:
        raise Refusal("pulp.lock is not in canonical formatting (2-space JSON, trailing newline); "
                      "refusing to reformat it")
    tag = vellum["tag"]
    with tempfile.TemporaryDirectory(prefix="vellum-release-") as scratch:
        verified = verify_release(fetcher, tag, Path(scratch), vellum)
    verified_sdk = {platform: {**entry, "manifest_digest": "0" * 64}
                    for platform, entry in verified.sdk.items()}
    if (verified.sha, verified_sdk, verified.gpu_runtime) != (
            vellum["sha"], vellum["sdk"], vellum["gpu_runtime"]):
        raise Refusal(f"{tag} is pinned but the published release no longer matches the lock")
    renderer = hashlib.sha256(verified.renderer_lock).hexdigest()
    if renderer != old["render_toolchain"]["lock_digest"]:
        raise Refusal(f"{tag}'s renderer lock hashes to {renderer}, not pulp.lock's "
                      f"render_toolchain.lock_digest {old['render_toolchain']['lock_digest']}")
    new = {**old, "vellum": {**vellum, "sdk": verified.sdk}}
    if check:
        wrong = sorted(platform for platform, entry in verified.sdk.items()
                       if old["vellum"]["sdk"][platform].get("manifest_digest") != entry["manifest_digest"])
        if wrong:
            raise Refusal(f"{tag}'s staging manifest does not match pulp.lock for {', '.join(wrong)}")
        log(f"pulp.lock matches the immutable release {tag} at {verified.sha}: renderer lock {renderer}")
        for platform, entry in sorted(verified.sdk.items()):
            log(f"  sdk {platform}: archive {entry['digest']}, staging manifest {entry['manifest_digest']}")
        for platform, entry in sorted(verified.gpu_runtime.items()):
            log(f"  gpu-runtime {platform}: archive {entry['digest']}")
        return tag
    if new == original:
        log(f"pulp.lock's manifest anchor for {tag} is current")
        return tag
    if problems := pulp_lock.validate(new):
        raise Refusal("the re-anchored lock fails validation: " + "; ".join(problems))
    if dry_run:
        log(f"dry run: recompute {tag} manifest anchors; nothing written")
        return tag
    write_all({lock_path: json.dumps(new, indent=2) + "\n"})
    log(f"anchored {tag}'s staging manifests")
    return tag


def update(root: Path, fetcher: Fetcher, *, tag: str | None, latest: bool,
           allow_downgrade: bool = False, dry_run: bool = False,
           log: Callable[[str], None] = print) -> str:
    """Move the pin; returns the tag now pinned. Raises Refusal and writes nothing on any failure."""
    lock_path = root / "pulp.lock"
    lock_text = lock_path.read_text(encoding="utf-8")
    original = pulp_lock.load(lock_path)
    old = lock_v2(original)
    errors = pulp_lock.validate(old)
    if errors:
        raise Refusal("current pulp.lock is invalid: " + "; ".join(errors))
    current = old["vellum"]["tag"]
    if latest == (tag is not None):
        raise Refusal("name exactly one of a tag or --latest")
    vellum = old["vellum"]
    target = latest_tag(fetcher, sdk_platforms=tuple(vellum["sdk"]),
                        gpu_platforms=tuple(vellum["gpu_runtime"])) if latest else tag
    assert target is not None
    if semver(target) < semver(current) and not allow_downgrade:
        raise Refusal(f"{target} is older than the pinned {current}; refusing to downgrade")
    if latest and target == current and original == old:
        log(f"pulp.lock already pins the newest Vellum release, {current}")
        return current

    with tempfile.TemporaryDirectory(prefix="vellum-release-") as scratch:
        verified = verify_release(fetcher, target, Path(scratch), old["vellum"], add_published=True)
        for platform, reason in sorted(verified.left_out.items()):
            log(f"WARNING: {target} publishes a {platform} SDK that cannot be staged, "
                f"so pulp.lock gets no entry for it: {reason}")
        added = sorted((verified.sdk.keys() - vellum["sdk"].keys())
                       | (verified.gpu_runtime.keys() - vellum["gpu_runtime"].keys()))
        if target == current:
            renderer_digest = hashlib.sha256(verified.renderer_lock).hexdigest()
            same = (verified.sha, renderer_digest) == (
                vellum["sha"], old["render_toolchain"]["lock_digest"]) and all(
                published.get(platform) == entry
                for published, locked in ((verified.sdk, vellum["sdk"]),
                                          (verified.gpu_runtime, vellum["gpu_runtime"]))
                for platform, entry in locked.items())
            if not same:
                raise Refusal(f"{current} is pinned but the published release no longer matches the lock")
            if original != old or added:
                rewritten = rewrite_lock(lock_text, original, verified, renderer_digest)
                if added:
                    manifest = root / "tools/deps/manifest.json"
                    check_staged(root, rewritten, manifest.read_text(encoding="utf-8"), verified)
                if not dry_run:
                    write_all({lock_path: rewritten})
            log(f"pulp.lock matches the published {current}")
            if added:
                log(f"{'dry run: would add' if dry_run else 'added'} {', '.join(added)}")
            return current
        renderer_digest = hashlib.sha256(verified.renderer_lock).hexdigest()
        new_lock = rewrite_lock(lock_text, original, verified, renderer_digest)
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
            log(f"dry run: {current} -> {target} verified for {', '.join(sorted(verified.sdk))}; "
                "nothing written")
            return target
        write_all({lock_path: new_lock, manifest_path: new_manifest,
                   deps_path: new_deps, notice_path: new_notice})
    log(f"pinned Vellum {target} ({verified.sha}) for {', '.join(sorted(verified.sdk))}")
    return target


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    which = parser.add_mutually_exclusive_group(required=True)
    which.add_argument("--tag", help="Vellum release tag, for example v0.2.4")
    which.add_argument("--latest", action="store_true", help="the highest published non-prerelease tag")
    which.add_argument("--anchor-only", action="store_true",
                       help="keep the pin and recompute the SDK manifest anchors")
    which.add_argument("--check", action="store_true",
                       help="write nothing; exit 1 unless every pin matches the published release")
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--ghread", action="store_true", help="read the API through the ghread wrapper")
    parser.add_argument("--allow-downgrade", action="store_true")
    parser.add_argument("--dry-run", action="store_true", help="verify everything, write nothing")
    parser.add_argument("--github-output", type=Path, help="append tag=<pinned tag> for a workflow step")
    args = parser.parse_args(argv)
    if args.check and args.github_output:
        parser.error("--check writes nothing, so it takes no --github-output")
    try:
        if args.anchor_only or args.check:
            pinned = anchor_only(args.root, Fetcher(args.ghread), dry_run=args.dry_run, check=args.check)
        else:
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
