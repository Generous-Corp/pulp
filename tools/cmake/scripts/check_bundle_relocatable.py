#!/usr/bin/env python3
"""Fail when a macOS bundle is not self-contained / relocatable.

The recurring footgun: a GPU plugin or app links a runtime dylib (notably
`libwgpu_native.dylib`) that is *copied into* the bundle, but the binary's only
`LC_RPATH` points at the BUILD CACHE (e.g.
`~/Library/Caches/Pulp/fetchcontent-src/.../lib`). On the build machine that
path exists, so it builds, signs, notarizes, validates (auval/pluginval) and
loads — a FALSE PASS. Copied to any other Mac (or after the cache is cleared),
`@rpath/libwgpu_native.dylib` resolves nowhere and the bundle crashes at launch
(`Library not loaded`), or a DAW reports "could not load" / shows no editor.

The fix is `@loader_path` (the dylib sits next to the binary) baked into the
shipped binary. This scanner *catches* a bundle that lacks that, BEFORE it is
distributed, by reading Mach-O load commands (not just strings — the weaker
`check_portable_binary.py` cannot see an rpath the way this does):

  1. Every `LC_RPATH` must be bundle-relative (`@loader_path` / `@executable_path`
     / `@rpath`) or a system path (`/usr/lib`, `/System`). Any other absolute
     path (a build cache, fetchcontent dir, home, build tree) → NOT relocatable.
  2. Every distributable `@rpath/<lib>` dependency must resolve to a file INSIDE
     the bundle via a bundle-relative rpath. A dep only reachable through an
     external rpath → NOT relocatable. Compiler-injected `libclang_rt.*_dynamic`
     sanitizer runtimes are reported as test-only notes rather than shipping
     failures only when the caller explicitly supplies
     `--allow-toolchain-runtime`; sanitizer artifacts deliberately use the Xcode
     toolchain runtime.

Usage:
  check_bundle_relocatable.py <bundle-or-binary> [--strict]
      [--warn-absolute-paths] [--label NAME]

`--warn-absolute-paths` turns a dependency named by an absolute path outside the
bundle into a warning. Pulp's format helpers pass it for inner-loop builds; a
library that is missing from the bundle still fails.

Exit codes: 0 = relocatable (or warn-only), 1 = findings in --strict mode,
2 = bad usage / unreadable / otool missing.
"""
import argparse
import os
import subprocess
import sys

# rpaths that are fine in a shipped bundle: bundle-relative loader tokens, or
# OS-owned locations present on every Mac.
_SYSTEM_RPATH_PREFIXES = ("/usr/lib", "/System/")


def is_toolchain_runtime(dependency):
    """Compiler-injected sanitizer runtimes are test-only, not shipped dylibs."""
    name = os.path.basename(dependency)
    return name.startswith("libclang_rt.") and name.endswith("_dynamic.dylib")


def is_external_rpath(rpath):
    """True if this LC_RPATH would not resolve on another Mac (build-machine path)."""
    if rpath.startswith("@"):  # @loader_path / @executable_path / @rpath
        return False
    if rpath.startswith(_SYSTEM_RPATH_PREFIXES):
        return False
    return True  # any other absolute path is build-machine-specific


def _expand_loader_rpath(rpath, binary_dir, exe_dir):
    """Expand a bundle-relative rpath to a directory, or None if not loader-relative."""
    if rpath.startswith("@loader_path"):
        return os.path.normpath(rpath.replace("@loader_path", binary_dir, 1))
    if rpath.startswith("@executable_path"):
        return os.path.normpath(rpath.replace("@executable_path", exe_dir, 1))
    return None


def unresolved_rpath_deps(deps, rpaths, binary_dir, exe_dir, bundle_root, exists):
    """@rpath/<lib> deps that don't resolve to a file inside the bundle.

    `exists(path)` → bool (injected for testability). `bundle_root` bounds what
    counts as "inside the bundle"; pass None to skip the in-bundle bound.
    """
    loader_dirs = []
    for rp in rpaths:
        d = _expand_loader_rpath(rp, binary_dir, exe_dir)
        if d is not None:
            loader_dirs.append(d)
    unresolved = []
    for dep in deps:
        if not dep.startswith("@rpath/"):
            continue
        lib = dep[len("@rpath/"):]
        ok = False
        for d in loader_dirs:
            cand = os.path.normpath(os.path.join(d, lib))
            if bundle_root is not None and not (cand == bundle_root or cand.startswith(bundle_root + os.sep)):
                continue
            if exists(cand):
                ok = True
                break
        if not ok:
            unresolved.append(dep)
    return unresolved


def unsafe_dependency_paths(deps, rpaths, binary_dir, exe_dir, bundle_root, exists):
    """Dependencies that dyld could load from outside the shipped closure."""
    unsafe = unresolved_rpath_deps(
        deps, rpaths, binary_dir, exe_dir, bundle_root, exists
    )
    for dep in deps:
        if dep.startswith("@rpath/"):
            continue
        if dep.startswith("@loader_path/"):
            candidate = os.path.normpath(
                dep.replace("@loader_path", binary_dir, 1)
            )
        elif dep.startswith("@executable_path/"):
            candidate = os.path.normpath(
                dep.replace("@executable_path", exe_dir, 1)
            )
        elif dep.startswith("/usr/lib/") or dep.startswith("/System/"):
            continue
        else:
            unsafe.append(dep)
            continue
        if not (candidate == bundle_root or candidate.startswith(bundle_root + os.sep)):
            unsafe.append(dep)
        elif not exists(candidate):
            unsafe.append(dep)
    return sorted(set(unsafe))


# ── otool front-end (macOS) ──────────────────────────────────────────────────

_MACHO_MAGICS = {
    bytes.fromhex(magic) for magic in (
        "feedface", "feedfacf", "cefaedfe", "cffaedfe",
        "cafebabe", "cafebabf", "bebafeca", "bfbafeca",
    )
}


def _is_macho(binary):
    with open(binary, "rb") as handle:
        return handle.read(4) in _MACHO_MAGICS


def _otool(option, binary):
    # Apple otool treats a trailing "(...)" as an archive member by default.
    result = subprocess.run(
        ["otool", "-m", option, binary], capture_output=True, text=True
    )
    header = result.stdout.partition("\n")[0]
    if (result.returncode or result.stderr or
            not (header == f"{binary}:" or
                 header.startswith(f"{binary} (architecture "))):
        detail = result.stderr.strip() or result.stdout.strip() or "no output"
        raise OSError(f"otool {option} failed for {binary} (exit {result.returncode}): {detail}")
    return result.stdout


def _otool_rpaths(binary):
    out = _otool("-l", binary)
    rpaths, lines = [], out.splitlines()
    for i, ln in enumerate(lines):
        if "cmd LC_RPATH" in ln:
            for j in range(i, min(i + 4, len(lines))):
                s = lines[j].strip()
                if s.startswith("path "):
                    rpaths.append(s[len("path "):].split(" (offset")[0].strip())
                    break
    return rpaths


def _otool_deps(binary):
    out = _otool("-L", binary)
    deps = []
    for ln in out.splitlines()[1:]:  # first line is the binary path itself
        ln = ln.strip()
        if ln and "(compatibility" in ln:
            deps.append(ln.split(" (compatibility")[0].strip())
    return deps


def _macho_binaries(path):
    """Yield the Mach-O binaries to check for a bundle (or the path itself)."""
    if os.path.isfile(path):
        yield path
        return
    # A bundle: the main executable in Contents/MacOS plus any nested dylibs.
    macos = os.path.join(path, "Contents", "MacOS")
    if os.path.isdir(macos):
        for name in sorted(os.listdir(macos)):
            full = os.path.join(macos, name)
            if os.path.isfile(full):
                yield full
    else:  # fall back: scan for dylibs/executables
        for root, _dirs, files in os.walk(path):
            for name in files:
                if name.endswith(".dylib") or os.access(os.path.join(root, name), os.X_OK):
                    yield os.path.join(root, name)


def check_binary(binary, bundle_root, allow_toolchain_runtime=False):
    rpaths = _otool_rpaths(binary)
    # A dylib's own install-name (LC_ID, e.g. @rpath/libwgpu_native.dylib) shows
    # up as the first `otool -L` line — it's a self-reference, not a dependency.
    self_name = os.path.basename(binary)
    deps = [d for d in _otool_deps(binary) if os.path.basename(d) != self_name]
    binary_dir = os.path.dirname(os.path.abspath(binary))
    exe_dir = binary_dir  # for a single binary, loader == executable dir
    ext = [rp for rp in rpaths if is_external_rpath(rp)]
    unresolved = unsafe_dependency_paths(
        deps, rpaths, binary_dir, exe_dir, bundle_root, os.path.exists
    )
    toolchain = [
        dep for dep in unresolved
        if allow_toolchain_runtime and is_toolchain_runtime(dep)
    ]
    unres = [dep for dep in unresolved if dep not in toolchain]
    return ext, unres, toolchain


def bundle_file_names(bundle_root):
    """Names of every file under the bundle."""
    return {name for _root, _dirs, files in os.walk(bundle_root) for name in files}


def describe_unresolved(dep, bundled_names):
    """Say whether the library is absent or only unreachable."""
    name = os.path.basename(dep)
    if dep.startswith("@") and name not in bundled_names:
        return f"{name} is missing from the bundle (the binary loads {dep})"
    return (f"{dep} not resolvable inside the bundle "
            "(no @loader_path rpath to it)")


def bundle_context(target):
    """Return a normalized target and the directory boundary its deps may use."""
    target = os.path.abspath(os.path.normpath(target))
    bundle_root = target if os.path.isdir(target) else os.path.dirname(target)
    return target, bundle_root


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("target", help="a .app/.component/.vst3/.clap bundle or a Mach-O binary")
    ap.add_argument("--strict", action="store_true", help="exit 1 on findings (default: warn only)")
    ap.add_argument("--label", default="", help="name to show in messages")
    ap.add_argument(
        "--allow-toolchain-runtime",
        action="store_true",
        help="allow unresolved compiler sanitizer runtimes (test-only builds)",
    )
    ap.add_argument(
        "--warn-absolute-paths",
        action="store_true",
        help="warn, not fail, on a dependency at an absolute path outside the bundle",
    )
    args = ap.parse_args()

    target, bundle_root = bundle_context(args.target)
    if not os.path.exists(target):
        print(f"check_bundle_relocatable: not found: {args.target}", file=sys.stderr)
        return 2
    if subprocess.run(["which", "otool"], capture_output=True).returncode != 0:
        print("check_bundle_relocatable: otool not found (macOS only)", file=sys.stderr)
        return 2

    label = args.label or os.path.basename(target)
    # HARD failures: an @rpath dependency that resolves nowhere safe (the real
    # ship-breaker — e.g. libwgpu_native.dylib reachable only via a build cache).
    # SOFT warnings: a dangling external LC_RPATH that NO dependency relies on
    # (e.g. a leftover Xcode toolchain rpath on a pure-Swift app whose runtime
    # loads from the OS /usr/lib/swift) — harmless, surfaced for hygiene only.
    hard, soft = [], []
    bundled_names = bundle_file_names(bundle_root)
    for binary in _macho_binaries(target):
        try:
            if not _is_macho(binary):
                continue
            ext, unres, toolchain = check_binary(
                binary, bundle_root, args.allow_toolchain_runtime
            )
        except OSError as exc:
            print(f"check_bundle_relocatable: {exc}", file=sys.stderr)
            return 2
        rel = os.path.relpath(binary, target) if os.path.isdir(target) else binary
        for dep in toolchain:
            soft.append(
                f"{rel}: compiler sanitizer runtime remains external: {dep} "
                "(test-only instrumentation)"
            )
        if args.warn_absolute_paths:
            for dep in unres:
                if not dep.startswith("@"):
                    soft.append(f"{rel}: {dep} is outside the bundle; another Mac may not have it")
            unres = [dep for dep in unres if dep.startswith("@")]
        for dep in unres:
            hard.append(f"{rel}: {describe_unresolved(dep, bundled_names)}")
        # An external rpath only matters if a dependency would be unresolved
        # without it. If there are no unresolved deps, it's dead weight → warn.
        for rp in ext:
            (hard if unres else soft).append(
                f"{rel}: external LC_RPATH: {rp}"
                + ("" if unres else " (dangling — no dependency uses it)"))

    if soft:
        print(f"check_bundle_relocatable: {label} — note:", file=sys.stderr)
        for s in soft:
            print(f"  - {s}", file=sys.stderr)
    if not hard:
        print(f"check_bundle_relocatable: {label} is self-contained ✅")
        return 0

    tag = "ERROR" if args.strict else "WARNING"
    print(f"{tag}: {label} is NOT relocatable — would fail on another Mac:", file=sys.stderr)
    for f in hard:
        print(f"  - {f}", file=sys.stderr)
    print("  Fix: put the library beside the binary and give the binary an @loader_path "
          "rpath. Pulp does both for a library target registered with "
          "pulp_register_macho_linked_runtime_dependency_target() before the plug-in "
          "or app is created. See the skia-gpu-build skill.", file=sys.stderr)
    return 1 if args.strict else 0


if __name__ == "__main__":
    sys.exit(main())
