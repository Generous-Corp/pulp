#!/usr/bin/env python3
"""Check the installed Pulp SDK surface required by ``--ui vellum``.

With ``--lock``, it is also the release gate for an SDK whose UI comes from
Vellum (PulpConfig records ``PULP_SDK_UI_FROM_VELLUM`` ON). The release build
states which mode it built with ``--expect-ui-from-vellum``; the artifact's own
PulpConfig must record exactly that, so missing, unrecognised or mismatched mode
metadata fails rather than skipping the checks below. Such an SDK carries
the Vellum it was built against, and its ``pulp-vellum-provenance.json`` must
say that Vellum is ``pulp.lock``'s pinned release, verified file by file when
it was installed. Anything else (a local Vellum, another release, a missing
or malformed record) is refused, so a developer's Vellum can never ship.

The record is the install's own claim, checked against a manifest staged
beside the Vellum it copied. The gate does not take that manifest's word: it
also needs ``--archive``, pulp.lock's pinned archive, re-hashes it against the
lock, extracts it the way staging does, and compares the bundled tree with it:
the same paths, directories, file contents, symlink targets and modes, nothing
added. The archive is read once into a private copy that is both hashed and
extracted, every directory on the way to the bundle is a real directory, and
the bundle namespace holds the pinned version and nothing else.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import stat
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle_vellum_sdk  # noqa: E402


# Locations find_package(Vellum CONFIG PATHS <sdk>) searches under a prefix.
VELLUM_CONFIG_LAYOUTS = (
    ".",
    "cmake",
    "lib/cmake/Vellum",
    "lib/cmake",
    "share/Vellum",
    "share/Vellum/cmake",
    "share/cmake/Vellum",
)

TARGET_RE = re.compile(r"^\s*add_library\(\s*Pulp::vellum\s", re.MULTILINE)
UI_MODE_RE = re.compile(r'^set\(PULP_SDK_UI_FROM_VELLUM "([^"]*)"\)$')
CMAKE_TRUE = {"ON", "TRUE", "YES", "Y", "1"}
CMAKE_FALSE = {"OFF", "FALSE", "NO", "N", "0", ""}
BUNDLE_NAMESPACE = "share/pulp/vellum-sdk"
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def cmake_bool(value: str) -> bool | None:
    """A CMake boolean spelling as True or False, or None when it is not one."""
    upper = value.strip().upper()
    if upper in CMAKE_TRUE:
        return True
    if upper in CMAKE_FALSE or upper.endswith("-NOTFOUND"):
        return False
    return None


MODE_TOKEN = "UI_FROM_VELLUM"
# Lines that only read the mode: a condition, or a ${...} dereference.
MODE_READ_RE = re.compile(r"^\s*(?:else)?if\s*\(|^\s*endif\s*\(", re.IGNORECASE)
MODE_DEREF_RE = re.compile(r"\$\{PULP_SDK_UI_FROM_VELLUM\}")
# An assignment anywhere on a line (CMake allows several commands per line), or
# the variable name opening a line, as the argument of a command split over lines.
MODE_ASSIGN_RE = re.compile(
    r"\b(?:set|unset|option)\s*\(\s*\"?[\w${}]*UI_FROM_VELLUM|^\s*\"?[\w${}]*UI_FROM_VELLUM\b", re.IGNORECASE)


def _code_lines(text: str) -> list[tuple[int, str]]:
    """(line number, text before any # comment) for each line that mentions the mode."""
    lines = []
    for number, line in enumerate(text.splitlines(), 1):
        code = line.split("#", 1)[0]
        if MODE_TOKEN in code:
            lines.append((number, code.rstrip()))
    return lines


def recorded_ui_mode(prefix: Path) -> tuple[bool | None, str | None]:
    """The UI mode the artifact's PulpConfig records, or (None, why it cannot be read).

    The gate does not evaluate CMake, so it accepts the mode only in the one
    form the install writes: a single quoted ``set(PULP_SDK_UI_FROM_VELLUM
    "ON"|"OFF")`` line in PulpConfig.cmake. Any other line there that names
    the mode, other than a condition or a ``${...}`` read, could change what
    CMake evaluates and fails the gate, as does an assignment of it in any
    other installed CMake file.
    """
    cmake_dir = prefix / "lib/cmake/Pulp"
    config = cmake_dir / "PulpConfig.cmake"
    if not config.is_file():
        return None, "lib/cmake/Pulp/PulpConfig.cmake is missing, so the SDK's UI mode is unknown"
    found = []
    for number, code in _code_lines(config.read_text(encoding="utf-8")):
        match = UI_MODE_RE.match(code)
        if match:
            found.append(match.group(1))
        elif not MODE_ASSIGN_RE.search(code) and (
                MODE_READ_RE.match(code) or MODE_TOKEN not in MODE_DEREF_RE.sub("", code)):
            continue
        else:
            return None, (f"PulpConfig.cmake:{number} names PULP_SDK_UI_FROM_VELLUM in a form "
                          f"the gate cannot evaluate ({code.strip()!r}); only one "
                          "set(PULP_SDK_UI_FROM_VELLUM \"ON\"|\"OFF\") line may set it")
    if len(found) != 1:
        return None, (f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {len(found)} times; "
                      "exactly one set(PULP_SDK_UI_FROM_VELLUM \"ON\"|\"OFF\") is required")
    if found[0] not in ("ON", "OFF"):
        return None, f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {found[0]!r}, not ON or OFF"
    for other in sorted(prefix.glob("lib/cmake/**/*.cmake")):
        if other == config:
            continue
        for number, code in _code_lines(other.read_text(encoding="utf-8", errors="replace")):
            if MODE_ASSIGN_RE.search(code):
                return None, (f"{other.relative_to(prefix).as_posix()}:{number} assigns the UI "
                              f"mode ({code.strip()!r}); only PulpConfig.cmake may record it")
    return found[0] == "ON", None


def ui_from_vellum(prefix: Path) -> bool:
    return recorded_ui_mode(prefix)[0] is True


def mode_errors(prefix: Path, expected: bool | None) -> tuple[bool, list[str]]:
    """(whether to run the Vellum-mode gate, why the mode is wrong).

    The release build says which mode it configured; the artifact must agree.
    Anything unreadable fails closed and still runs the Vellum-mode checks.
    """
    if expected is None:
        return True, ["--expect-ui-from-vellum is required with --lock: the release build "
                      "states the UI mode it configured, and the artifact must record it"]
    recorded, why = recorded_ui_mode(prefix)
    if recorded is None:
        return True, [why]
    if recorded != expected:
        return True, [f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM "
                      f"{'ON' if recorded else 'OFF'}, but the release build configured "
                      f"{'ON' if expected else 'OFF'}"]
    return expected, []


def provenance_errors(prefix: Path, lock: Path, platform: str = "darwin-arm64") -> list[str]:
    """Why the bundled Vellum is not the verified pinned release, or nothing."""
    try:
        tag, sdk = bundle_vellum_sdk.locked_sdk(lock, platform)
        digest = sdk["digest"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        return [f"cannot read the pinned Vellum SDK: {error}"]
    version = tag.removeprefix("v")
    record_path = prefix / "share/pulp/vellum-sdk" / version / "pulp-vellum-provenance.json"
    if record_path.is_symlink():
        # The SDK ships the link, not what it points at, and the tree comparison
        # leaves this path out: the record must be a file inside the bundle.
        return [f"share/pulp/vellum-sdk/{version}/pulp-vellum-provenance.json is a symlink; "
                f"the record must be a regular file inside the SDK"]
    if not record_path.is_file():
        return [f"share/pulp/vellum-sdk/{version}/pulp-vellum-provenance.json is missing; "
                f"the SDK does not carry pulp.lock's Vellum {tag}"]
    try:
        record = json.loads(record_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"{record_path.name} is not JSON: {exc}"]
    errors = []
    if record.get("schema") != "pulp.vellum-sdk-provenance.v1":
        errors.append(f"{record_path.name} has schema {record.get('schema')!r}")
    if record.get("source") != "pinned-release" or record.get("verified") is not True:
        reason = f" ({record['reason']})" if record.get("reason") else ""
        errors.append(f"the bundled Vellum is {record.get('source')!r}, verified="
                      f"{record.get('verified')!r}{reason}; a release must carry the "
                      f"verified pinned release {tag}")
    if record.get("tag") != tag or record.get("version") != version:
        errors.append(f"the bundled Vellum is {record.get('tag')!r}, not pulp.lock's {tag}")
    archive = record.get("archive_sha256", "")
    if not HEX64_RE.match(str(archive)) or archive != digest:
        errors.append(f"the bundled Vellum's archive digest {archive!r} is not pulp.lock's {digest}")
    lock_manifest = sdk.get("manifest_digest")
    manifest = record.get("manifest_sha256", "")
    if not isinstance(lock_manifest, str) or not HEX64_RE.match(lock_manifest):
        errors.append("pulp.lock has no valid vellum.sdk_manifest_digest to anchor the record")
    elif manifest != lock_manifest:
        errors.append(f"the bundled Vellum was checked against a staging manifest {manifest!r}, "
                      f"not pulp.lock's vellum.sdk_manifest_digest {lock_manifest}")
    return errors


# One tree walker for the gate and the stager (bundle_vellum_sdk.tree_entries).
_tree = bundle_vellum_sdk.tree_entries


def bundled_tree_errors(prefix: Path, lock: Path, archive: Path | None,
                        platform: str = "darwin-arm64") -> list[str]:
    """How the bundled Vellum differs from pulp.lock's pinned archive, or nothing."""
    try:
        tag, sdk = bundle_vellum_sdk.locked_sdk(lock, platform)
        digest = sdk["digest"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        return [f"cannot read the pinned Vellum SDK: {error}"]
    if archive is None:
        return [f"--archive is required: the bundled Vellum is compared with pulp.lock's "
                f"pinned {tag} archive, not with the manifest staged beside it"]
    if not archive.is_file():
        return [f"--archive {archive} does not exist"]
    version = tag.removeprefix("v")
    root = prefix / BUNDLE_NAMESPACE / version
    layout = layout_errors(prefix, version)
    if layout:
        return layout
    record_path = root / "pulp-vellum-provenance.json"
    # The gate compares the WHOLE archive root. The install's own record is not
    # trusted to narrow that: a record naming a subtree (for example "sdk/")
    # would let a modified CLI or tool beside it ship unchecked.
    try:
        bundled = json.loads(record_path.read_text(encoding="utf-8")).get("bundled", ".")
    except (OSError, json.JSONDecodeError):
        bundled = "."
    if bundled != ".":
        return [f"{record_path.name} names the bundled tree {bundled!r}; every Vellum-mode "
                f"SDK bundles the whole archive (\".\"), which the gate compares in full"]
    installed = root
    if not installed.is_dir():
        return [f"the bundled Vellum tree {installed} is missing"]
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-gate-") as raw:
        # Hash and extract the same private bytes: the path is read once, so an
        # archive swapped after its check cannot be what gets compared.
        unpacked = Path(raw) / "unpacked"
        unpacked.mkdir()
        try:
            private = bundle_vellum_sdk._private_copy(archive, Path(raw) / "archive.tar.gz", digest)
        except ValueError:
            actual = hashlib.sha256(archive.read_bytes()).hexdigest()
            return [f"--archive {archive.name} has digest {actual}, not pulp.lock's {digest}"]
        bundle_vellum_sdk._safe_extract(private, unpacked)
        expected = bundle_vellum_sdk.installed_reference_entries(unpacked)
        # The lock's manifest anchor must be the manifest this archive stages
        # to, so a lock edited to match a forged manifest is caught here.
        manifest = hashlib.sha256(bundle_vellum_sdk.manifest_bytes(unpacked, digest)).hexdigest()
        if manifest != sdk.get("manifest_digest"):
            return [f"pulp.lock's vellum.sdk_manifest_digest {sdk.get('manifest_digest')!r} is not "
                    f"the staging manifest of its pinned {tag} archive ({manifest})"]
    try:
        present = _tree(installed)
    except OSError as exc:
        return [f"the bundled Vellum tree cannot be read completely: {exc}"]
    # Only a regular-file record is left out of the comparison; a symlink there
    # is compared like any other entry, so it shows up as added.
    if present.get("pulp-vellum-provenance.json", ("",))[0] == "file":
        present.pop("pulp-vellum-provenance.json")
    errors = []
    label = f"share/pulp/vellum-sdk/{root.name}"
    for relative in sorted(expected.keys() - present.keys()):
        errors.append(f"{label}/{relative} is missing from the bundled Vellum")
    for relative in sorted(present.keys() - expected.keys()):
        errors.append(f"{label}/{relative} is not part of pulp.lock's {tag} archive")
    for relative in sorted(expected.keys() & present.keys()):
        want, have = expected[relative], present[relative]
        if want[0] != have[0]:
            errors.append(f"{label}/{relative} is a {have[0]}, not the archive's {want[0]}")
        elif want[1] != have[1]:
            what = "links elsewhere than" if want[0] == "link" else "differs from"
            errors.append(f"{label}/{relative} {what} pulp.lock's {tag} archive")
        elif want[2] != have[2]:
            errors.append(f"{label}/{relative} has mode {have[2]:04o}, not the archive's "
                          f"{want[2]:04o}")
    return errors


def layout_errors(prefix: Path, version: str) -> list[str]:
    """Why the bundle's path is not real directories down to the one pinned version."""
    errors = []
    here = prefix
    for part in [*BUNDLE_NAMESPACE.split("/"), version]:
        here = here / part
        label = here.relative_to(prefix).as_posix()
        try:
            info = here.lstat()
        except FileNotFoundError:
            return [f"the bundled Vellum tree {label} is missing"]
        if not stat.S_ISDIR(info.st_mode):
            kind = "symlink" if stat.S_ISLNK(info.st_mode) else "non-directory"
            return [f"{label} is a {kind}; the bundled Vellum must be real directories, so "
                    "what is verified is what is packaged"]
    for entry in sorted(os.listdir(prefix / BUNDLE_NAMESPACE)):
        if entry != version:
            errors.append(f"{BUNDLE_NAMESPACE}/{entry} is not pulp.lock's Vellum {version}; "
                          "the bundle namespace holds only the pinned version")
    return errors


def check(prefix: Path, platform: str = "darwin-arm64") -> list[str]:
    errors: list[str] = []
    if not (prefix / "include/pulp/vellum/editor.hpp").is_file():
        errors.append("include/pulp/vellum/editor.hpp is missing")

    library = "lib/pulp-vellum.lib" if platform.startswith("windows-") else "lib/libpulp-vellum.a"
    if not (prefix / library).is_file():
        errors.append(f"{library} is missing")

    targets = prefix / "lib/cmake/Pulp/PulpTargets.cmake"
    if not targets.is_file() or not TARGET_RE.search(targets.read_text(encoding="utf-8")):
        errors.append("the installed CMake package has no Pulp::vellum target")

    # PulpConfig.cmake hints this staged package for find_package(Vellum), and
    # CMake only reads VellumConfig.cmake from its documented search layouts
    # under a prefix, so a misplaced file would still fail at configure time.
    staged = [p for p in (prefix / "share/pulp/vellum-sdk").glob("*/sdk") if p.is_dir()]
    if not any(
        (sdk / layout / "VellumConfig.cmake").is_file()
        for sdk in staged
        for layout in VELLUM_CONFIG_LAYOUTS
    ):
        errors.append(
            "share/pulp/vellum-sdk/<version>/sdk has no VellumConfig.cmake package"
        )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--lock", type=Path,
                        help="pulp.lock: also require a Vellum-mode SDK's bundled Vellum to be "
                             "its verified pinned release")
    parser.add_argument("--expect-ui-from-vellum", metavar="BOOL",
                        help="with --lock: the UI mode the release build configured "
                             "(its PULP_UI_FROM_VELLUM_IN_TREE); the SDK's PulpConfig must record it")
    parser.add_argument("--archive", type=Path,
                        help="pulp.lock's pinned Vellum archive; with --lock, required for a "
                             "Vellum-mode SDK, whose bundled Vellum must match it file by file")
    parser.add_argument("--mode-only", action="store_true",
                        help="check only the installed PulpConfig UI mode (for non-Vellum SDK legs)")
    parser.add_argument("--platform", default="darwin-arm64")
    args = parser.parse_args()
    errors = [] if args.mode_only else check(args.prefix, args.platform)
    if args.mode_only and args.lock is not None:
        errors.append("--mode-only cannot be combined with --lock")
    if args.mode_only and args.expect_ui_from_vellum is None:
        errors.append("--mode-only requires --expect-ui-from-vellum")
    if args.mode_only:
        expected = cmake_bool(args.expect_ui_from_vellum or "")
        if expected is None:
            errors.append(f"--expect-ui-from-vellum {args.expect_ui_from_vellum!r} is not a CMake boolean")
        else:
            _gate, problems = mode_errors(args.prefix, expected)
            errors += problems
    if args.lock is not None:
        expected = None
        if args.expect_ui_from_vellum is not None:
            expected = cmake_bool(args.expect_ui_from_vellum)
            if expected is None:
                errors.append(f"--expect-ui-from-vellum {args.expect_ui_from_vellum!r} is not "
                              "a CMake boolean")
        if expected is not None or args.expect_ui_from_vellum is None:
            gate, problems = mode_errors(args.prefix, expected)
            errors += problems
            if gate:
                errors += provenance_errors(args.prefix, args.lock, args.platform)
                errors += bundled_tree_errors(args.prefix, args.lock, args.archive, args.platform)
    if errors:
        for error in errors:
            print(f"vellum-sdk-staging: ERROR: {error}")
        return 1
    print("vellum-sdk-staging: required Pulp::vellum surface present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
