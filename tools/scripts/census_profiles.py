#!/usr/bin/env python3
"""Regenerate or verify every consumption-census profile this host can configure, in one command.

docs/status/consumption-profiles.json carries one profile per feature set, and a
configured build tree measures exactly one of them. A CMake change therefore left
the profile the author happened to configure fresh and the others stale, and the
stale ones broke the local gates of every host that configures to them. This
walks the committed profiles instead of the one local tree:

    census_profiles.py --write            regenerate every profile this host can configure
    census_profiles.py --check            diff every such profile against its committed block
    census_profiles.py --check --cached   same, but skip a profile already verified for these inputs

Each profile is configured in its own configure-only tree (no compile, one
governed background core, removed afterwards) with exactly its features. The two
SDK switches are decided by what exists under external/, so a profile that
records no VST3 or AudioUnit SDK is configured from a symlink overlay of the
checkout that omits them; the checkout itself is never touched. A profile whose
tree configures to a different key than the one asked for is reported as not
configurable only when the host explains the mismatch (no Skia library, or a
different platform); a mismatch with the host's available features is a
configuration error and fails the check.

An uncommitted result cache (under the git common dir) remembers which profiles
were verified for a digest of every tracked CMake file, the header inventory,
this script, the census generator and the committed census. The digest is
computed in about 0.1 s; a profile whose digest matches is not configured again.
A --force-overlay run is a control through another source view and is never
remembered. A separate record (pulp-census-inputs.json) keeps the files each
profile's configure read; a --write does not clear it, and the local gate uses it
to decide which changed files can move the census.

Exit codes: 0 every configurable profile is current, 1 drift (check) or a failed
write, 2 internal error, 3 a profile could not be configured here (and none drifted), 4 a
profile was not measured because the host had no room for its configure (nothing else wrong).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import posixpath
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "ci"))
import configure_only  # noqa: E402
import consumption_census as census  # noqa: E402
import process_liveness  # noqa: E402
import source_selftests as sst  # noqa: E402

CACHE_NAME = "pulp-census-verified.json"
SDK_DIRS = {"PULP_HAS_VST3": "vst3sdk", "PULP_HAS_AUSDK": "AudioUnitSDK"}
# Feature switches that are CMake options; the rest of a profile's features are derived.
OPTION_FEATURES = {
    "PULP_HAS_SKIA": "PULP_ENABLE_GPU",
    "PULP_ENABLE_JS": "PULP_ENABLE_JS",
    "PULP_BUILD_WEBVIEW": "PULP_BUILD_WEBVIEW",
    "PULP_ENABLE_DESIGN_IMPORT": "PULP_ENABLE_DESIGN_IMPORT",
    "PULP_ENABLE_INSPECTOR": "PULP_ENABLE_INSPECTOR",
    "PULP_TRACING": "PULP_TRACING",
}
EXIT_DRIFT, EXIT_ERROR, EXIT_NOT_CONFIGURABLE, EXIT_HOST_BUSY = 1, 2, 3, 4


@dataclass(frozen=True)
class Spec:
    key: str
    features: dict[str, str]

    def sdks(self) -> set[str]:
        return {d for feature, d in SDK_DIRS.items() if self.features.get(feature) == "ON"}

    def cmake_args(self) -> list[str]:
        return [f"-D{option}={self.features[feature]}" for feature, option in OPTION_FEATURES.items()
                if feature in self.features]


def say(msg: str = "") -> None:
    print(msg, file=sys.stderr)


def host_prefix() -> str:
    return f"{platform.system().lower()}-{platform.machine().lower()}-"


def read_census(root: Path) -> dict:
    return json.loads((root / census.CENSUS_RELPATH).read_text(encoding="utf-8"))


def committed_specs(root: Path, document: dict | None = None) -> tuple[list[Spec], list[str]]:
    """(profiles this host could configure, keys recorded for other platforms)."""
    document = document or read_census(root)
    mine, other = [], []
    for key, profile in sorted(document["profiles"].items()):
        if key.startswith(host_prefix()):
            mine.append(Spec(key, profile["features"]))
        else:
            other.append(key)
    return mine, other


def present_sdks(root: Path) -> set[str]:
    return {d for d in SDK_DIRS.values() if (root / "external" / d).exists()}


def gitlink_paths(root: Path) -> set[str]:
    """Top-level submodule paths of the checkout."""
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-s", "-z"], capture_output=True, text=True,
                         encoding="utf-8", errors="replace", check=False).stdout
    return {rec.split("\t", 1)[1] for rec in out.split("\0") if rec.startswith("160000 ") and "/" not in rec.split("\t", 1)[1]}


def make_overlay(root: Path, dest: Path, keep_sdks: set[str]) -> Path:
    """A symlink view of ``root`` whose external/ holds only the SDKs in ``keep_sdks``."""
    # git refuses `status` over a submodule path that is a symlink, and the install provenance
    # check in the configure runs it, so a submodule is an empty directory (an uninitialized one).
    submodules = gitlink_paths(root)
    for entry in sorted(root.iterdir()):
        if entry.name.startswith("build") or entry.name == "external":
            continue
        if entry.name in submodules:
            (dest / entry.name).mkdir()
        else:
            (dest / entry.name).symlink_to(entry)
    external = dest / "external"
    external.mkdir()
    for entry in sorted((root / "external").iterdir()):
        if entry.name in SDK_DIRS.values() and entry.name not in keep_sdks:
            continue
        (external / entry.name).symlink_to(entry.resolve())
    return dest


OVERLAY_PREFIX = "build-census-src."
STALE_OVERLAY_S = 2 * 3600


def sweep_overlays(root: Path) -> list[str]:
    """Remove overlay directories a killed run left behind (they hold only symlinks)."""
    swept = []
    for old in sorted(root.glob(OVERLAY_PREFIX + "*")):
        try:
            if not old.is_dir() or time.time() - old.stat().st_mtime <= STALE_OVERLAY_S:
                continue
            owner = old / ".census-owner"
            if owner.is_file():
                try:
                    pid = int(owner.read_text(encoding="ascii").strip())
                    if process_liveness.pid_alive(pid) is not False:
                        continue
                except (OSError, ValueError):
                    pass
            shutil.rmtree(old, ignore_errors=True)
            swept.append(old.name)
        except OSError:
            continue
    return swept


def scratch_source_dir(root: Path) -> tempfile.TemporaryDirectory:
    """Where an overlay lives. CMake refuses a checkout under the system temp dir, so it sits in
    the worktree under a ``build`` name: git-ignored, skipped by the overlay itself and by the
    build-dir chooser (it holds no CMakeCache), and removed when the profile is done."""
    sweep_overlays(root)
    scratch = tempfile.TemporaryDirectory(prefix=OVERLAY_PREFIX, dir=root)
    (Path(scratch.name) / ".census-owner").write_text(str(os.getpid()), encoding="ascii")
    return scratch


def tool_version(*cmd: str) -> str:
    try:
        out = subprocess.run(list(cmd), capture_output=True, text=True, encoding="utf-8", errors="replace",
                             check=False, timeout=30).stdout
    except (OSError, subprocess.TimeoutExpired):
        return "unavailable"
    return out.splitlines()[0] if out.strip() else "unavailable"


def environment_signature(root: Path) -> str:
    """What a configure reads that is not tracked: the cmake and compiler versions, the SDKs present,
    and the Skia library set the profiles record (FindSkia globs it)."""
    parts = [tool_version(os.environ.get("CMAKE", "cmake"), "--version"),
             tool_version(os.environ.get("CXX", "c++"), "--version"), ",".join(sorted(present_sdks(root)))]
    skia_roots = [root / "external" / "skia-build"]
    for name in ("SKIA_DIR", "PULP_SKIA_CACHE", "PULP_SKIA_CACHE_ROOT"):
        if os.environ.get(name):
            skia_roots.append(Path(os.environ[name]))
    for skia in skia_roots:
        parts.append(f"skia-root:{skia}")
        if skia.exists():
            for lib in sorted(skia.rglob("*")):
                if not lib.is_file() or (lib.suffix != ".a" and lib.name != "skia.lib"):
                    continue
                try:
                    parts.append(f"{lib.relative_to(skia)}:{lib.stat().st_size}")
                except OSError:
                    parts.append(f"{lib.relative_to(skia)}:unreadable")
    return hashlib.sha256("\n".join(parts).encode()).hexdigest()


def skia_libraries_present(root: Path) -> bool:
    """Whether this host has a Skia archive CMake could use for a GPU profile."""
    roots = [root / "external" / "skia-build"]
    for name in ("SKIA_DIR", "PULP_SKIA_CACHE", "PULP_SKIA_CACHE_ROOT"):
        value = os.environ.get(name)
        if value:
            roots.append(Path(value))
    for candidate in roots:
        if not candidate.is_dir():
            continue
        if any(path.name in {"libskia.a", "skia.lib"} for path in candidate.rglob("*")):
            return True
    return False


def cache_option(build: Path, name: str) -> str | None:
    try:
        for line in (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith(name + ":") and "=" in line:
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return None


def explicit_cross_target(build: Path) -> bool:
    """Independent evidence that CMake was asked for a target other than this host.

    A toolchain file alone is not evidence: a native toolchain file is common and
    targets this host. What counts is a requested system name or architecture that
    differs from the host's."""
    name = cache_option(build, "CMAKE_SYSTEM_NAME")
    if name and name.lower() != platform.system().lower():
        return True
    processor = cache_option(build, "CMAKE_SYSTEM_PROCESSOR")
    if processor and processor.lower() != platform.machine().lower() \
            and cache_option(build, "CMAKE_CROSSCOMPILING") in {"ON", "TRUE", "1"}:
        return True
    archs = cache_option(build, "CMAKE_OSX_ARCHITECTURES")
    if archs:
        requested = {a.strip().lower() for a in archs.split(";") if a.strip()}
        if requested and platform.machine().lower() not in requested:
            return True
    return False


def mismatch_is_host_unavailable(root: Path, spec: Spec, facts: dict, build: Path) -> bool:
    """Return true only for a mismatch explained by this host's capabilities."""
    def on(value: object) -> bool:
        return str(value).upper() in {"ON", "TRUE", "1"}

    # Checked first, for every mismatch: a differing feature other than Skia is never a
    # capability boundary, whatever else differs.
    recorded = facts.get("features", {})
    if any(name != "PULP_HAS_SKIA" and on(recorded.get(name, "")) != on(want)
           for name, want in spec.features.items()):
        return False
    actual_platform = (f"{str(facts['system_name']).lower()}-"
                       f"{str(facts['system_processor']).lower()}-")
    if actual_platform != host_prefix():
        # CMake's own facts cannot vouch for themselves: a different platform is a host
        # boundary only when the configure was explicitly pointed at another target.
        return explicit_cross_target(build)
    expected_skia = str(spec.features.get("PULP_HAS_SKIA", "")).upper() in {"ON", "TRUE", "1"}
    actual_skia = str(facts.get("features", {}).get("PULP_HAS_SKIA", "")).upper() in {"ON", "TRUE", "1"}
    # A missing Skia archive is an established capability boundary only when
    # CMake recorded that the requested GPU option was enabled. Without that
    # evidence, a graph that ignored the requested feature is a broken configure.
    return (expected_skia and not actual_skia and not skia_libraries_present(root)
            and cache_option(build, "PULP_ENABLE_GPU") in {"ON", "TRUE", "1"})


# What a measurement reads from the checkout. gates_script_inputs.census_reasons
# watches the same sets (test_census_profiles checks they agree), so the gate runs
# on every change that moves this key. Header names count (the census lists
# them); CMake files, the scripts, the configure recipe and the schema the
# measurement validates against count by content.
HEADER_SUFFIXES = (".h", ".hh", ".hpp", ".inc")
CMAKE_SUFFIXES = ("CMakeLists.txt", ".cmake", ".cmake.in")
DIGEST_FILES = (Path("tools/scripts/consumption_census.py"), Path("tools/scripts/census_profiles.py"),
                Path("tools/scripts/configure_only.py"), census.SCHEMA_RELPATH)


def inputs_digest(root: Path) -> str:
    """A digest of everything a profile's measurement depends on that is checked in or ambient."""
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True).stdout
    digest = hashlib.sha256()
    for raw in sorted(out.split(b"\0")):
        name = raw.decode("utf-8", "replace")
        if name.endswith(HEADER_SUFFIXES):
            digest.update(raw + b"\n")
        elif name.endswith(CMAKE_SUFFIXES):
            try:
                digest.update(raw + b"\0" + (root / name).read_bytes())
            except OSError:
                continue
    for extra in DIGEST_FILES:
        path = root / extra
        digest.update(extra.as_posix().encode() + b"\0")
        digest.update(path.read_bytes() if path.is_file() else b"\0absent")
    digest.update(host_prefix().encode())
    digest.update(environment_signature(root).encode())
    return digest.hexdigest()


def configure_input_paths(build: Path, source: Path) -> list[str]:
    """The checkout files CMake itself says this configure read (Ninja's regeneration inputs),
    relative to the tree it was pointed at: manifests, .in templates, JSON read by file(READ)."""
    found = []
    for path in sst.cmake_inputs(build, source):
        try:
            rel = path.relative_to(source).as_posix()
        except ValueError:
            continue
        if not rel.startswith("build"):
            found.append(posixpath.normpath(rel))  # CMake keeps a `..`, a diff never has one
    return sorted(set(found))


def profile_digest(common: str, document: dict, key: str, root: Path | None = None,
                   inputs: list[str] | None = None) -> str:
    """One profile's cache key: the shared inputs, the committed header lists, its own block, and the
    content of every file its last configure read, so editing one profile's block (or regenerating
    it) invalidates only that profile's cached result."""
    digest = hashlib.sha256(common.encode())
    digest.update(json.dumps(document.get("public_headers_by_root", {}), sort_keys=True).encode())
    digest.update(json.dumps(document["profiles"][key], sort_keys=True).encode())
    for rel in inputs or []:
        digest.update(rel.encode() + b"\0")
        try:
            digest.update(hashlib.sha256((root / rel).read_bytes()).digest() if root else b"")
        except OSError:
            digest.update(b"-")
    return digest.hexdigest()


def cache_path(root: Path) -> Path:
    proc = subprocess.run(["git", "-C", str(root), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                          capture_output=True, text=True, encoding="utf-8", check=False)
    common = Path(proc.stdout.strip()) if proc.returncode == 0 and proc.stdout.strip() else root / ".git"
    return common / CACHE_NAME


def load_cache(root: Path) -> dict:
    try:
        return json.loads(cache_path(root).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def store_cache(root: Path, entries: dict) -> None:
    try:
        cache_path(root).write_text(json.dumps(entries, sort_keys=True), encoding="utf-8")
    except OSError:
        pass  # a cache that cannot be written only costs the next run a configure


# The configure dependencies each profile was last measured with, kept apart from the
# result cache: a --write clears the results but not what each configure reads, so
# gates_script_inputs.census_reasons can still tell which changed files a census
# measurement depends on.
COVERAGE_NAME = "pulp-census-inputs.json"


def coverage_path(root: Path) -> Path:
    return cache_path(root).with_name(COVERAGE_NAME)


def load_coverage(root: Path) -> dict:
    try:
        data = json.loads(coverage_path(root).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def store_coverage(root: Path, coverage: dict) -> None:
    try:
        coverage_path(root).write_text(json.dumps(coverage, sort_keys=True), encoding="utf-8")
    except OSError:
        pass


def dependency_coverage(root: Path) -> tuple[set[str], bool]:
    """(the files some host profile's configure reads, whether every host profile is covered).

    Coverage is incomplete on a fresh checkout, or for a profile whose configure has never
    been measured here; the caller must then assume any changed file may be an input."""
    coverage = load_coverage(root)
    try:
        specs, _ = committed_specs(root)
    except (OSError, ValueError, KeyError):
        return set(), False
    complete = bool(specs) and all(isinstance(coverage.get(s.key), list) for s in specs)
    paths = {p for entry in coverage.values() if isinstance(entry, list) for p in entry if isinstance(p, str)}
    return paths, complete


UNAVAILABLE, BROKEN, BUSY = "unavailable", "error", "host-busy"


def configure_profile(root: Path, spec: Spec, build: Path, scratch: Path,
                      force_overlay: bool = False) -> tuple[str, str, Path]:
    """Configure ``build`` for ``spec``: ("", "", source tree used) on success, else (kind, why, source).

    kind is UNAVAILABLE only when this host is established not to be able to build the profile: an SDK
    it records is not installed, or the tree configures to a different feature set (no Skia library,
    another platform). A configure that fails, compile evidence, and missing or malformed facts are
    BROKEN: they are what a change that breaks a sibling profile looks like, so they must fail the gate.
    BUSY is the governor's exit 75: no lease, so no configure ran. It says nothing about the change, but
    nothing was measured either, so it is no pass."""
    missing = spec.sdks() - present_sdks(root)
    if missing:
        return UNAVAILABLE, (f"needs {', '.join(sorted(missing))} under external/; run ./setup.sh --deps-only "
                             "--non-interactive"), root
    source = root if spec.sdks() == present_sdks(root) and not force_overlay else make_overlay(
        root, scratch, spec.sdks())
    cmd = configure_only.governor_prefix(root) + [
        os.environ.get("CMAKE", "cmake"), "-S", str(source), "-B", str(build),
        *configure_only.GATE_CONFIGURE_ARGS, *spec.cmake_args()]
    # The overlay's .git is the checkout's, so the configure's `git status` would refresh and lock the
    # checkout's own index; optional locks off means it never takes one.
    why = configure_only._run(cmd, root, {**os.environ, **configure_only.GOVERNED_ENV,  # noqa: SLF001
                                          "GIT_OPTIONAL_LOCKS": "0"})
    if why.endswith(" exited 75"):
        return BUSY, f"not measured: {why}", source
    if why:
        return BROKEN, f"configure failed: {why}", source
    compiled = configure_only.compile_evidence(build)
    if compiled:
        return BROKEN, f"the configure compiled {', '.join(compiled[:3])}", source
    try:
        facts = census.load_facts(build)
        configured = census.profile_key(facts)
    except (census.CensusError, KeyError, ValueError, OSError) as error:
        return BROKEN, f"the configure left no usable census facts: {error}", source
    if configured != spec.key:
        if mismatch_is_host_unavailable(root, spec, facts, build):
            return UNAVAILABLE, f"this host configures that feature set as {configured}", source
        return BROKEN, f"configure produced feature set {configured}, expected {spec.key}", source
    return "", "", source


def census_cmd(root: Path, build: Path, mode: str, source: Path,
               census_path: Path | None = None) -> list[str]:
    """The generator reads include roots relative to the tree CMake was pointed at."""
    return [sys.executable, str(root / "tools/scripts/consumption_census.py"), "--build-dir", str(build),
            "--source-root", str(source), "--census", str(census_path or (root / census.CENSUS_RELPATH)),
            "--schema", str(root / census.SCHEMA_RELPATH), mode]


def run_census(root: Path, build: Path, mode: str, source: Path,
               census_path: Path | None = None) -> tuple[int, str]:
    proc = subprocess.run(census_cmd(root, build, mode, source, census_path), capture_output=True, text=True,
                          encoding="utf-8", errors="replace", check=False,
                          env={**os.environ, "GIT_OPTIONAL_LOCKS": "0"})
    return proc.returncode, (proc.stdout + proc.stderr).strip()


def process(root: Path, spec: Spec, mode: str, force_overlay: bool = False,
            census_path: Path | None = None) -> tuple[str, str, list[str]]:
    """(status, detail, configure inputs): status is ok, drift, not-configurable, host-busy or error."""
    with configure_only.temporary_build(root) as build, scratch_source_dir(root) as scratch:
        kind, why, source = configure_profile(root, spec, build, Path(scratch), force_overlay)
        if kind == UNAVAILABLE:
            # A configure that ran and produced another feature set read files like any other:
            # the result is valid only for those inputs. A missing SDK ran no configure.
            ran = (build / "CMakeCache.txt").is_file()
            return "not-configurable", why, configure_input_paths(build, source) if ran else []
        if kind:
            return kind, why, []
        inputs = configure_input_paths(build, source)
        rc, text = run_census(root, build, mode, source, census_path)
        if rc == 0:
            return "ok", text.splitlines()[-1] if text else "", inputs
        # Drift is still a measurement: what it read is coverage for the gate.
        return ("drift" if mode == "--check" and rc == 1 else "error"), text, (
            inputs if mode == "--check" and rc == 1 else [])


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo-root", type=Path, default=HERE.parents[1])
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write", action="store_true")
    mode.add_argument("--check", action="store_true")
    ap.add_argument("--cached", action="store_true", help="skip a profile already verified for these inputs")
    ap.add_argument("--force-overlay", action="store_true",
                    help="configure every profile from the symlink view, even one the checkout can build "
                         "directly: a control that the view measures what the checkout does")
    ap.add_argument("--skip", action="append", default=[], metavar="KEY",
                    help="a profile another check already verified from a build of this tree")
    args = ap.parse_args(argv[1:])
    root = args.repo_root.resolve()
    flag = "--write" if args.write else "--check"

    try:
        document = read_census(root)
        specs, other = committed_specs(root, document)
        common = inputs_digest(root)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        say(f"census_profiles: cannot read the committed census: {error}")
        return EXIT_ERROR
    if not specs:
        # Nothing here to compare is not a pass: say so, and let the caller list it NOT CHECKED.
        say(f"census_profiles: NOT CHECKED here: the census records no profile for {host_prefix().rstrip('-')} "
            f"(recorded: {', '.join(other) or 'none'})")
        return EXIT_NOT_CONFIGURABLE
    cache = load_cache(root)
    coverage = load_coverage(root)
    # The staged census a --write publishes on success; removed on every other path, an
    # exception during a measurement included.
    staged_holder: list[Path | None] = [None]
    try:
        return run_profiles(root, args, flag, document, specs, other, common, cache, coverage,
                            staged_holder)
    finally:
        staged = staged_holder[0]
        if staged is not None:
            try:
                staged.unlink()
            except OSError:
                pass


def run_profiles(root: Path, args: argparse.Namespace, flag: str, document: dict, specs: list[Spec],
                 other: list[str], common: str, cache: dict, coverage: dict, staged_holder: list) -> int:
    """Measure every profile; ``staged_holder[0]`` is the staged census the caller removes."""
    staged_census: Path | None = None
    if args.write:
        try:
            fd, staged_name = tempfile.mkstemp(prefix=".census-write.", suffix=".json", dir=root)
            os.close(fd)
            staged_census = Path(staged_name)
            staged_holder[0] = staged_census
            staged_census.write_bytes((root / census.CENSUS_RELPATH).read_bytes())
        except OSError as error:
            say(f"census_profiles: cannot stage the census for atomic write: {error}")
            return EXIT_ERROR
    results: dict[str, tuple[str, str]] = {}
    fresh: dict[str, dict] = {}
    for spec in specs:
        entry = cache.get(spec.key) if isinstance(cache.get(spec.key), dict) else {}
        reusable = (args.check and args.cached and not args.force_overlay and entry
                    and entry.get("digest") == profile_digest(common, document, spec.key, root,
                                                              entry.get("inputs", [])))
        if spec.key in args.skip:
            results[spec.key] = ("skipped", "verified by the caller's build")
        elif reusable and entry.get("status") == "ok":
            results[spec.key] = ("ok", "verified for these inputs (cached)")
        elif reusable and entry.get("status") == "not-configurable":
            results[spec.key] = ("not-configurable", f"{entry.get('why', '')} (cached)")
        else:
            say(f"census_profiles: {flag[2:]} {spec.key}")
            status, detail, inputs = process(root, spec, flag, args.force_overlay, staged_census)
            results[spec.key] = (status, detail)
            if status in ("ok", "not-configurable", "drift"):
                coverage[spec.key] = inputs
            if status in ("ok", "not-configurable"):
                fresh[spec.key] = {"status": status, "why": detail if status != "ok" else "", "inputs": inputs,
                                   "digest": profile_digest(common, document, spec.key, root, inputs)}
    if args.write and not any(status in ("error", "drift", BUSY) for status, _ in results.values()):
        try:
            os.replace(staged_census, root / census.CENSUS_RELPATH)
            staged_holder[0] = None
        except OSError as error:
            say(f"census_profiles: cannot publish the regenerated census: {error}")
            return EXIT_ERROR
    store_coverage(root, coverage)
    if args.check and args.force_overlay:
        pass  # a control through another source view: its results never stand in for a default run
    elif args.check:
        # Only what this run measured (or reused a measurement of) is remembered: a profile that was
        # skipped because the caller's build covered it has not been measured here.
        for key in list(cache):
            if key not in results or results[key][0] not in ("ok", "not-configurable"):
                cache.pop(key, None)
        cache.update(fresh)
        store_cache(root, cache)
    else:
        # A write changes the committed census, so every remembered result is for dead inputs.
        store_cache(root, {})

    drift = [k for k, (s, _) in results.items() if s == "drift"]
    errors = [k for k, (s, _) in results.items() if s == "error"]
    skipped = [k for k, (s, _) in results.items() if s == "not-configurable"]
    busy = [k for k, (s, _) in results.items() if s == BUSY]
    for key, (status, detail) in results.items():
        say(f"  {status:16} {key}: {detail.splitlines()[-1] if detail else ''}")
        if status in ("drift", "error"):
            for line in detail.splitlines()[:14]:
                say(f"      {line}")
    for key in other:
        say(f"  {'other platform':16} {key}: carried through untouched")
    if drift or errors:
        if errors and not drift:
            say("census_profiles: a profile could not be measured (a failed configure, compile evidence or "
                "unusable facts is a failure, not an unavailable host): " + ", ".join(errors))
        if drift:
            say("census_profiles: these profiles no longer match the build graph. Regenerate every profile "
                "in one command and commit the file:")
            say("    python3 tools/scripts/census_profiles.py --write")
            say("    git add docs/status/consumption-profiles.json")
        return EXIT_DRIFT
    if busy:
        say("census_profiles: a profile was not measured, because the host is busy (exit 75: no lease for its "
            f"configure). Nothing is known about it; run the check again: {', '.join(busy)}")
        return EXIT_HOST_BUSY
    if skipped:
        say(f"census_profiles: NOT CHECKED here: {', '.join(skipped)}")
        return EXIT_NOT_CONFIGURABLE
    say(f"census_profiles: {len(results)} profile(s) {'written' if args.write else 'current'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
