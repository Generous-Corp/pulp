#!/usr/bin/env python3
"""Download and verify the pinned self-contained Node runtime used by design import."""

from __future__ import annotations

import argparse
import hashlib
import platform
import shutil
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path
from pathlib import PurePosixPath


VERSION = "22.24.0"
ARTIFACTS = {
    "darwin-arm64": ("node-v22.24.0-darwin-arm64.tar.gz", "3c50870c74752340f1413be9b5005f1b1d71dbbe8e1a890a9425568614a75b5b"),
    "darwin-x64": ("node-v22.24.0-darwin-x64.tar.gz", "c31d8e8e0312aa534472f9bbc08745cc00df11ec32038a29a52c34a486478741"),
    "linux-arm64": ("node-v22.24.0-linux-arm64.tar.gz", "c43161714546e5d65752727747aa2cec49248b03429bc26d406a8c1b097cee85"),
    "linux-x64": ("node-v22.24.0-linux-x64.tar.gz", "041b90ba23e6cdf953295aa9eb437e4eba1e161eb492d52b63c1860ae428a463"),
    "windows-arm64": ("node-v22.24.0-win-arm64.zip", "05f458a6f16a9f035b1ee8e007416892b081fc3e3ce89f8f60feba99a8efae61"),
    "windows-x64": ("node-v22.24.0-win-x64.zip", "4263b6f719b291ceec663d4416100e745429f3981e76eb97d362409e635e3366"),
}


def host_platform() -> str:
    system = {"Darwin": "darwin", "Linux": "linux", "Windows": "windows"}[platform.system()]
    machine = platform.machine().lower()
    arch = "arm64" if machine in {"arm64", "aarch64"} else "x64"
    return f"{system}-{arch}"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _regular_tar_member(bundle: tarfile.TarFile, suffix: str) -> tarfile.TarInfo:
    expected_tail = PurePosixPath(suffix.lstrip("/")).parts
    matches = []
    for member in bundle.getmembers():
        parts = PurePosixPath(member.name).parts
        if len(parts) == len(expected_tail) + 1 and parts[1:] == expected_tail:
            matches.append(member)
    if len(matches) != 1:
        raise RuntimeError(f"Node archive must contain exactly one {suffix!r} member")
    member = matches[0]
    path = PurePosixPath(member.name)
    if path.is_absolute() or ".." in path.parts:
        raise RuntimeError(f"Node archive contains an unsafe {suffix!r} member path")
    if not member.isreg():
        raise RuntimeError(f"Node archive {suffix!r} member must be a regular file")
    return member


def _copy_tar_member(bundle: tarfile.TarFile, member: tarfile.TarInfo, output: Path) -> None:
    source = bundle.extractfile(member)
    if source is None:
        raise RuntimeError(f"Cannot read Node archive member {member.name!r}")
    with source, output.open("wb") as destination:
        shutil.copyfileobj(source, destination)


def prepare(target: str, output: Path, archive: Path | None = None) -> Path:
    name, expected = ARTIFACTS[target]
    with tempfile.TemporaryDirectory() as td:
        temp = Path(td)
        payload = temp / name
        if archive:
            shutil.copy2(archive, payload)
        else:
            urllib.request.urlretrieve(f"https://nodejs.org/dist/v{VERSION}/{name}", payload)
        actual = sha256(payload)
        if actual != expected:
            raise RuntimeError(f"Node archive checksum mismatch: expected {expected}, got {actual}")
        extracted = temp / "extracted"
        extracted.mkdir()
        if name.endswith(".zip"):
            with zipfile.ZipFile(payload) as bundle:
                bundle.extractall(extracted)
            candidate = next(extracted.glob("*/node.exe"))
            license_file = next(extracted.glob("*/LICENSE"))
            output.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(candidate, output)
            shutil.copy2(license_file, output.with_name("node.LICENSE"))
        else:
            with tarfile.open(payload) as bundle:
                node_member = _regular_tar_member(bundle, "/bin/node")
                license_member = _regular_tar_member(bundle, "/LICENSE")
                output.parent.mkdir(parents=True, exist_ok=True)
                _copy_tar_member(bundle, node_member, output)
                _copy_tar_member(bundle, license_member, output.with_name("node.LICENSE"))
        if target.startswith(("darwin-", "linux-")):
            output.chmod(0o755)
    return output


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", choices=sorted(ARTIFACTS), default=host_platform())
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--archive", type=Path, help="Use an already-downloaded archive (tests/offline builds).")
    args = parser.parse_args()
    print(prepare(args.platform, args.output, args.archive))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
