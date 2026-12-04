#!/usr/bin/env python3
"""
Package a portable pulp CLI release tarball.

Bundles libwgpu_native.{dylib,so,dll} (and any other transitive
dynamic deps the build dir resolves to) alongside the pulp binary,
rewrites macOS/Linux rpath to @loader_path / $ORIGIN so the tarball
runs on user machines without the build runner's home directory in
the loader path.

Closes #391 — the v0.20.0 macOS tarball baked an LC_RPATH pointing
at /Users/runner/Library/Caches/Pulp/... and crashed on every user
machine. release-cli.yml now invokes this script so the artifact is
self-contained.

Dual-binary support (#783): when `--cpp-binary` is passed,
the tarball also ships `pulp-cpp[.exe]` so the post-swap layout
(Rust `pulp` + C++ `pulp-cpp` delegate) can land both binaries with
one upgrade. Without `--cpp-binary` the script keeps the legacy
single-binary contract, so pre-swap release lanes stay byte-identical.

MCP binary support (#2067): when `--mcp-binary` is passed, the tarball
also ships `pulp-mcp[.exe]` next to `pulp`. The Claude Code plugin's
`.mcp.json` resolves `PULP_MCP_BINARY`, which the installers persist as the
full executable path without depending on Claude Code's inherited `PATH`, so
the plugin need not ship the binary itself. Without `--mcp-binary` the script
omits it, keeping older release lanes byte-identical.

Control-broker support: Darwin archives may include the health-only
`pulp-control-broker` service binary. Other platforms reject this member so a
platform matrix mistake cannot silently publish an unusable service.

The design-import helper also ships the shared materialized binding contract
under `jsx-runtime/`. `browser_capture/capture.mjs` imports this sibling at
runtime, so an importer payload is incomplete unless the contract is staged
next to the browser-capture directory.

Usage (called from .github/workflows/release-cli.yml):
    python3 tools/scripts/package_cli.py \\
        --binary build/pulp \\
        --cpp-binary build/tools/cli/pulp-cpp \\
        --mcp-binary build/tools/mcp/pulp-mcp \\
        --import-design-binary build/tools/import-design/pulp-import-design \\
        --import-design-runtime-dir build/tools/import-design/browser_capture-v1 \\
        --import-design-illustrator-helper build/tools/import-design/illustrator_to_svg.py \\
        --import-design-contract build/tools/import-design/jsx-runtime/materialized_binding_contract.mjs \\
        --build-dir build \\
        --platform darwin-arm64 \\
        --out pulp-darwin-arm64.tar.gz

Layout produced inside the tarball:
    pulp                        (the binary, rpath rewritten)
    pulp-cpp                    (optional, post-swap; rpath rewritten)
    pulp-mcp                    (optional, plugin-MCP server; rpath rewritten)
    pulp-control-broker         (optional, Darwin health-only service)
    import-design/illustrator_to_svg.py (optional, importer Illustrator/PDF converter)
    jsx-runtime/materialized_binding_contract.mjs (optional, import-design sibling contract)
    libwgpu_native.dylib        (or libwgpu_native.so / wgpu_native.dll)

The smoke gate from PR #395 verifies the output runs on a runner
that did NOT build the binary. Dual-binary support extends the smoke check to
exercise pulp-cpp too when the dual-binary flag is set, and #2067
extends it again to exercise pulp-mcp.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path


def find_wgpu_lib(build_dir: Path, platform: str) -> Path | None:
    """Locate the wgpu-native dylib/so/dll the build linked against.

    Scans the build dir and the standard Pulp FetchContent cache roots for
    ``libwgpu_native.*``; when the job sets an isolated source/base dir, only
    the build dir and that root are scanned. On macOS the cache can hold BOTH arch slices at once
    (e.g. an arm64 prefetch plus an x86_64 cross-build), so darwin candidates
    are arch-filtered via ``lipo -archs`` to the target arch — otherwise the
    packager can bundle the wrong-arch dylib into the tarball, which only
    surfaces as a load-time crash on the user's machine. ``lipo`` is macOS-only,
    so the filter is a best-effort no-op elsewhere.
    """
    suffix = {
        "darwin-arm64":  "*.dylib",
        "darwin-x64":    "*.dylib",
        "linux-x64":     "*.so",
        "linux-arm64":   "*.so",
        "windows-x64":   "*.dll",
        "windows-arm64": "*.dll",
    }.get(platform, "*")

    # Source cache roots must match what setup.sh /
    # tools/cmake/PulpFetchContent.cmake actually use across platforms,
    # otherwise the packager silently misses the runtime library and
    # ships a tarball that crashes on clean machines.
    roots: list[Path] = [build_dir]
    # An explicit source/base dir (release-cli.yml's job-local isolated root)
    # is where setup.sh and PulpFetchContent.cmake put the runtime. When one is
    # set, the shared caches are not searched at all: they may hold a runtime
    # an earlier job wrote, and a signed release must not bundle it.
    isolated = [
        Path(value)
        for value in (
            os.environ.get("PULP_SHARED_FETCHCONTENT_SOURCE_DIR"),
            os.environ.get("PULP_FETCHCONTENT_BASE_DIR"),
        )
        if value
    ]
    if isolated:
        return _pick_wgpu_lib([build_dir, *isolated], suffix, platform)
    home = Path.home()
    # macOS Pulp cache (Title-Case matches setup.sh)
    roots.append(home / "Library" / "Caches" / "Pulp")
    # Linux XDG cache — pulp uses lowercase 'pulp' dir per
    # tools/cmake/PulpFetchContent.cmake + setup.sh
    xdg_cache = os.environ.get("XDG_CACHE_HOME")
    if xdg_cache:
        roots.append(Path(xdg_cache) / "pulp")
        roots.append(Path(xdg_cache) / "Pulp")
    roots.append(home / ".cache" / "pulp")
    roots.append(home / ".cache" / "Pulp")
    # Windows: %LOCALAPPDATA%\Pulp\fetchcontent-src (PulpFetchContent.cmake)
    local_appdata = os.environ.get("LOCALAPPDATA")
    if local_appdata:
        roots.append(Path(local_appdata) / "Pulp")
    # GitHub-hosted runner historical default (kept for backwards
    # compatibility with tarballs built on runners that still hardcode
    # the runner's home directory).
    roots.append(Path("/Users/runner/Library/Caches/Pulp"))
    return _pick_wgpu_lib(roots, suffix, platform)


def _pick_wgpu_lib(roots: list[Path], suffix: str, platform: str) -> Path | None:
    """Return the first wgpu-native runtime under ``roots``, arch-filtered on macOS."""
    # De-dupe while preserving order.
    seen: set[Path] = set()
    unique_roots = []
    for root in roots:
        if root not in seen:
            seen.add(root)
            unique_roots.append(root)

    candidates: list[Path] = []
    for root in unique_roots:
        if not root.exists():
            continue
        for path in root.rglob(f"libwgpu_native{suffix.lstrip('*')}"):
            if path.is_file():
                candidates.append(path)
        for path in root.rglob(f"wgpu_native{suffix.lstrip('*')}"):
            if path.is_file():
                candidates.append(path)
    if not candidates:
        return None

    # macOS: a warm cache can hold both arm64 and x86_64 wgpu slices, so blindly
    # taking candidates[0] can bundle the wrong arch (an arm64 dylib into an
    # x86_64 cross-build tarball crashes at load). Prefer a candidate whose
    # Mach-O arch matches the target. `lipo` is macOS-only → no-op elsewhere;
    # fat/universal dylibs match any arch. If none match (lipo-less env), fall
    # through to candidates[0] rather than dropping the dylib entirely — the
    # release-cli smoke gate's arch assert is the backstop.
    if platform.startswith("darwin-"):
        want = "arm64" if platform == "darwin-arm64" else "x86_64"
        for cand in candidates:
            try:
                archs = subprocess.run(
                    ["lipo", "-archs", str(cand)],
                    capture_output=True, text=True, check=True,
                ).stdout.split()
            except (OSError, subprocess.CalledProcessError):
                archs = []
            if want in archs:
                return cand
    return candidates[0]


def resign_macos(binary: Path) -> None:
    """Ad-hoc sign one staged Mach-O product, failing closed when available."""
    codesign = os.environ.get("CODESIGN", "codesign")
    # shutil.which() resolves both a bare command on PATH AND an absolute path
    # (returning None if that absolute path doesn't exist or isn't executable),
    # so it is the complete guard. A prior `or os.path.isabs(codesign)` made a
    # NON-EXISTENT absolute CODESIGN look usable, then `subprocess.run(...,
    # check=False)` raised an uncaught FileNotFoundError (check=False suppresses
    # only non-zero exits, not a missing executable) — crashing the packager
    # instead of taking the intended skip-with-note path.
    if shutil.which(codesign):
        print("  ad-hoc signing staged Mach-O product", flush=True)
        result = subprocess.run(
            [codesign, "--force", "--sign", "-", str(binary)])
        if result.returncode != 0:
            # FATAL, not swallowed. The release validator requires every
            # executable and bundled dylib in a Darwin archive to carry a valid
            # native signature.
            raise SystemExit(
                f"FAIL: codesign of {binary} failed "
                f"(exit {result.returncode}); refusing to package an unsigned "
                "Mach-O product.")
    else:
        print(f"  note: '{codesign}' not found — skipping ad-hoc re-sign; "
              "the Darwin archive will fail native-signature verification",
              flush=True)


def fix_rpath_macos(binary: Path) -> None:
    """Drop every absolute LC_RPATH, add @loader_path, and re-sign.

    Honors `OTOOL` and `INSTALL_NAME_TOOL` environment overrides so
    Linux-hosted darwin cross builds can run this packager with the
    osxcross/LLVM equivalents (e.g. ``x86_64-apple-darwin24-otool`` and
    ``x86_64-apple-darwin24-install_name_tool``) instead of the native
    macOS tools that don't exist on Linux. Native builds leave both env
    vars unset and inherit the historical hard-coded ``otool`` /
    ``install_name_tool`` from PATH.
    See planning/2026-05-24-linux-hosted-macos-arm64-cross-lane.md.
    """
    otool = os.environ.get("OTOOL", "otool")
    install_name_tool = os.environ.get("INSTALL_NAME_TOOL", "install_name_tool")
    out = subprocess.check_output(
        [otool, "-l", str(binary)], text=True)
    bad_rpaths: list[str] = []
    in_rpath = False
    for line in out.splitlines():
        s = line.strip()
        if s == "cmd LC_RPATH":
            in_rpath = True
            continue
        if in_rpath and s.startswith("path "):
            m = re.match(r"path (.+) \(offset \d+\)", s)
            if m:
                rp = m.group(1).strip()
                # Anything starting with / (absolute) that isn't already
                # @loader_path / @executable_path / @rpath is bad.
                if rp.startswith("/") or rp.startswith("@"):
                    if rp.startswith("/"):
                        bad_rpaths.append(rp)
            in_rpath = False

    for rp in bad_rpaths:
        print(f"  removing rpath: {rp}", flush=True)
        subprocess.check_call(
            [install_name_tool, "-delete_rpath", rp, str(binary)])

    print("  adding rpath: @loader_path", flush=True)
    # Idempotent: if @loader_path is already present, install_name_tool
    # exits with an error; suppress and continue.
    subprocess.run(
        [install_name_tool, "-add_rpath", "@loader_path", str(binary)],
        check=False,
    )

    # Every install_name_tool write above invalidates the build-time signature.
    resign_macos(binary)

    # Also rewrite the install_name on the bundled wgpu dylib to use
    # @rpath/<basename> if it's currently absolute; pulp's load command
    # references @rpath/libwgpu_native.dylib, so the dylib's own
    # install name doesn't actually matter here, but keeping it sane
    # avoids surprises if someone re-codesigns or moves the bundle.


def fix_rpath_linux(binary: Path) -> None:
    """Use patchelf if available; ensure the binary's RUNPATH is $ORIGIN."""
    if not shutil.which("patchelf"):
        print("  patchelf not on PATH — skipping Linux rpath rewrite. "
              "(Install via apt: `sudo apt install -y patchelf`.)",
              flush=True)
        return
    print("  patchelf --set-rpath '$ORIGIN'", flush=True)
    subprocess.check_call(
        ["patchelf", "--set-rpath", "$ORIGIN", str(binary)])


def write_tarball(out: Path, files: list[Path], inner_names: list[str]) -> None:
    out.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(out, "w:gz") as tar:
        for src, name in zip(files, inner_names):
            tar.add(src, arcname=name)


def write_zip(out: Path, files: list[Path], inner_names: list[str]) -> None:
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for src, name in zip(files, inner_names):
            z.write(src, arcname=name)


CLI_UI_MODE_NAME = "pulp-cli-ui-mode.json"


def cli_ui_mode_record(build_dir: Path) -> str:
    """The CLI build's UI mode, read from its CMake cache.

    A cache without PULP_UI_FROM_VELLUM_IN_TREE comes from a tree that predates
    the option, so its UI is Pulp's own. Any other value is refused.
    """
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
    matches = re.findall(r"(?m)^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=(.*)$", cache)
    if len(matches) > 1:
        raise ValueError(
            "PULP_UI_FROM_VELLUM_IN_TREE must have exactly one cache entry"
        )
    value = matches[0].strip().upper() if matches else "OFF"
    if value not in {"ON", "OFF", "TRUE", "FALSE", "1", "0", "YES", "NO"}:
        raise ValueError(f"PULP_UI_FROM_VELLUM_IN_TREE has non-boolean value {value!r}")
    record = {
        "schema": "pulp.cli-ui-mode.v1",
        "ui_from_vellum": value in {"ON", "TRUE", "1", "YES"},
    }
    return json.dumps(record, sort_keys=True) + "\n"


def stage_binary(src: Path, stage: Path, out_name: str, is_windows: bool) -> Path:
    """Copy `src` into `stage/<out_name>`, restore exec bit on Unix."""
    staged = stage / out_name
    shutil.copy2(src, staged)
    if not is_windows:
        staged.chmod(0o755)
    return staged


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--binary", required=True, type=Path,
                   help="Primary user-facing pulp binary (Rust post-swap, C++ pre-swap).")
    p.add_argument("--cpp-binary", required=False, type=Path, default=None,
                   help="Optional pulp-cpp delegate binary (dual-binary tarball).")
    p.add_argument("--mcp-binary", required=False, type=Path, default=None,
                   help="Optional pulp-mcp server binary (#2067 — Claude plugin MCP).")
    p.add_argument("--control-broker-binary", required=False, type=Path, default=None,
                   help="Optional Darwin pulp-control-broker service binary.")
    p.add_argument("--control-standalone-host-binary", required=False, type=Path,
                   default=None, help="Broker-owned Darwin Standalone host binary.")
    p.add_argument("--control-standalone-manifest", required=False, type=Path,
                   default=None, help="Capability sidecar for the Standalone host.")
    p.add_argument("--import-design-binary", required=False, type=Path, default=None,
                   help="Optional pulp-import-design delegate binary.")
    p.add_argument("--import-design-runtime-dir", required=False, type=Path, default=None,
                   help="Browser-capture .mjs runtime directory bundled with import-design.")
    p.add_argument("--import-design-illustrator-helper", required=False, type=Path, default=None,
                   help="PDF-compatible Illustrator-to-SVG helper bundled with import-design.")
    p.add_argument("--import-design-contract", required=False, type=Path, default=None,
                   help="Shared materialized binding contract bundled beside the browser-capture runtime.")
    p.add_argument("--import-design-source-emitter", required=False, type=Path, default=None,
                   help="Materialized JSX source emitter bundled beside the import-design helper.")
    p.add_argument("--import-design-ids-map", required=False, type=Path, default=None,
                   help="Materialized JSX ids map bundled beside the import-design helper.")
    p.add_argument(
        "--allow-missing-import-design-contract",
        action="store_true",
        help="Allow pre-contract historical import-design payloads to omit the sibling contract.",
    )
    p.add_argument("--node-runtime", required=False, type=Path, default=None,
                   help="Self-contained Node runtime bundled with import-design.")
    p.add_argument("--node-license", required=False, type=Path, default=None,
                   help="License file accompanying the bundled Node runtime.")
    p.add_argument("--build-dir", required=True, type=Path)
    p.add_argument("--platform", required=True)
    p.add_argument("--out", required=True, type=Path)
    args = p.parse_args()

    if not args.binary.exists():
        print(f"FAIL: binary not at {args.binary}", file=sys.stderr)
        return 2
    if args.cpp_binary is not None and not args.cpp_binary.exists():
        print(f"FAIL: --cpp-binary not at {args.cpp_binary}", file=sys.stderr)
        return 2
    if args.mcp_binary is not None and not args.mcp_binary.exists():
        print(f"FAIL: --mcp-binary not at {args.mcp_binary}", file=sys.stderr)
        return 2
    if args.control_broker_binary is not None and not args.control_broker_binary.exists():
        print(f"FAIL: --control-broker-binary not at {args.control_broker_binary}",
              file=sys.stderr)
        return 2
    standalone_payload = (
        args.control_standalone_host_binary,
        args.control_standalone_manifest,
    )
    if any(path is not None for path in standalone_payload) and not all(
            path is not None for path in standalone_payload):
        print("FAIL: Standalone host and capability manifest must be supplied together",
              file=sys.stderr)
        return 2
    if (args.control_standalone_host_binary is not None
            and args.control_broker_binary is None):
        print("FAIL: Standalone host requires the control broker", file=sys.stderr)
        return 2
    for flag, path in (
        ("--control-standalone-host-binary", args.control_standalone_host_binary),
        ("--control-standalone-manifest", args.control_standalone_manifest),
    ):
        if path is not None and not path.is_file():
            print(f"FAIL: {flag} not at {path}", file=sys.stderr)
            return 2
    if args.import_design_binary is not None and not args.import_design_binary.exists():
        print(f"FAIL: --import-design-binary not at {args.import_design_binary}",
              file=sys.stderr)
        return 2
    if ((args.import_design_binary is None) !=
            (args.import_design_runtime_dir is None)):
        print("FAIL: import-design binary and runtime directory must be supplied together",
              file=sys.stderr)
        return 2
    if args.import_design_illustrator_helper is not None and args.import_design_binary is None:
        print("FAIL: --import-design-illustrator-helper requires --import-design-binary",
              file=sys.stderr)
        return 2
    if (args.import_design_illustrator_helper is not None
            and not args.import_design_illustrator_helper.is_file()):
        print("FAIL: --import-design-illustrator-helper not at "
              f"{args.import_design_illustrator_helper}", file=sys.stderr)
        return 2
    materialized_payload = (
        args.import_design_contract,
        args.import_design_source_emitter,
        args.import_design_ids_map,
    )
    if any(path is not None for path in materialized_payload) and args.import_design_binary is None:
        print("FAIL: materialized JSX runtime siblings require --import-design-binary",
              file=sys.stderr)
        return 2
    if args.allow_missing_import_design_contract and args.import_design_binary is None:
        print("FAIL: --allow-missing-import-design-contract requires --import-design-binary",
              file=sys.stderr)
        return 2
    for flag, path in (
        ("--import-design-contract", args.import_design_contract),
        ("--import-design-source-emitter", args.import_design_source_emitter),
        ("--import-design-ids-map", args.import_design_ids_map),
    ):
        if path is not None and not path.is_file():
            print(f"FAIL: {flag} not at {path}", file=sys.stderr)
            return 2
    if (
        args.import_design_binary is not None
        and any(path is None for path in materialized_payload)
        and not args.allow_missing_import_design_contract
    ):
        print("FAIL: import-design binary and all materialized JSX runtime siblings (including the materialized binding contract) must be supplied together",
              file=sys.stderr)
        return 2
    if (args.node_runtime is None) != (args.node_license is None):
        print("FAIL: --node-runtime and --node-license must be supplied together",
              file=sys.stderr)
        return 2
    if args.node_runtime is not None and args.import_design_binary is None:
        print("FAIL: bundled Node runtime requires --import-design-binary",
              file=sys.stderr)
        return 2
    if args.node_runtime is not None and not args.node_runtime.is_file():
        print(f"FAIL: --node-runtime not at {args.node_runtime}", file=sys.stderr)
        return 2
    if args.node_license is not None and not args.node_license.is_file():
        print(f"FAIL: --node-license not at {args.node_license}", file=sys.stderr)
        return 2
    if (args.import_design_runtime_dir is not None and
            not args.import_design_runtime_dir.is_dir()):
        print(f"FAIL: --import-design-runtime-dir not at {args.import_design_runtime_dir}",
              file=sys.stderr)
        return 2

    is_windows = args.platform.startswith("windows-")
    is_macos = args.platform.startswith("darwin-")
    is_linux = args.platform.startswith("linux-")
    if args.control_broker_binary is not None and not is_macos:
        print("FAIL: control broker payload is supported only for Darwin archives",
              file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory() as td:
        stage = Path(td)
        bin_name = "pulp.exe" if is_windows else "pulp"
        staged_bin = stage_binary(args.binary, stage, bin_name, is_windows)

        files = [staged_bin]
        names = [bin_name]

        # When caller passes --cpp-binary, bundle it as
        # pulp-cpp[.exe]. The Rust pulp's `upgrade --install` looks
        # for this name in the extracted archive and drops it into
        # the sibling slot.
        staged_cpp: Path | None = None
        if args.cpp_binary is not None:
            cpp_name = "pulp-cpp.exe" if is_windows else "pulp-cpp"
            staged_cpp = stage_binary(args.cpp_binary, stage, cpp_name, is_windows)
            files.append(staged_cpp)
            names.append(cpp_name)
            print(f"bundled: {args.cpp_binary} -> {cpp_name}", flush=True)

        # #2067: bundle pulp-mcp so `curl install.sh | sh` drops it into
        # ~/.pulp/bin/, where the Claude Code plugin's MCP launcher
        # picks it up off $PATH. Without this the plugin's MCP server
        # fails with "cannot locate pulp-mcp binary" on every fresh
        # macOS install.
        staged_mcp: Path | None = None
        if args.mcp_binary is not None:
            mcp_name = "pulp-mcp.exe" if is_windows else "pulp-mcp"
            staged_mcp = stage_binary(args.mcp_binary, stage, mcp_name, is_windows)
            files.append(staged_mcp)
            names.append(mcp_name)
            print(f"bundled: {args.mcp_binary} -> {mcp_name}", flush=True)

        staged_broker: Path | None = None
        staged_control_host: Path | None = None
        if args.control_broker_binary is not None:
            staged_broker = stage_binary(
                args.control_broker_binary, stage, "pulp-control-broker", is_windows)
            files.append(staged_broker)
            names.append("pulp-control-broker")
            print("bundled: "
                  f"{args.control_broker_binary} -> pulp-control-broker", flush=True)
        if args.control_standalone_host_binary is not None:
            staged_control_host = stage_binary(
                args.control_standalone_host_binary,
                stage,
                "pulp-control-standalone-host",
                is_windows,
            )
            staged_control_host.chmod(0o700)
            files.append(staged_control_host)
            names.append("pulp-control-standalone-host")
            staged_manifest = stage / (
                "pulp-control-standalone-host.inspector-capabilities.json")
            shutil.copy2(args.control_standalone_manifest, staged_manifest)
            staged_manifest.chmod(0o600)
            files.append(staged_manifest)
            names.append(staged_manifest.name)
            # The release verifier judges this host by the UI mode of the
            # build that made it, which can differ from the SDK's.
            staged_mode = stage / CLI_UI_MODE_NAME
            try:
                record = cli_ui_mode_record(args.build_dir)
            except (OSError, ValueError) as exc:
                print(f"FAIL: cannot record the CLI build's UI mode: {exc}", file=sys.stderr)
                return 2
            staged_mode.write_text(record, encoding="utf-8")
            staged_mode.chmod(0o644)
            files.append(staged_mode)
            names.append(CLI_UI_MODE_NAME)
            print(f"recorded: {CLI_UI_MODE_NAME}", flush=True)

        staged_import: Path | None = None
        if args.import_design_binary is not None:
            import_name = "pulp-import-design.exe" if is_windows else "pulp-import-design"
            staged_import = stage_binary(
                args.import_design_binary, stage, import_name, is_windows)
            files.append(staged_import)
            names.append(import_name)
            if args.import_design_illustrator_helper is not None:
                helper_dir = stage / "import-design"
                helper_dir.mkdir(parents=True, exist_ok=True)
                staged_helper = helper_dir / "illustrator_to_svg.py"
                shutil.copy2(args.import_design_illustrator_helper, staged_helper)
                staged_helper.chmod(0o755)
                files.append(staged_helper)
                names.append("import-design/illustrator_to_svg.py")
                print("bundled: "
                      f"{args.import_design_illustrator_helper} -> "
                      "import-design/illustrator_to_svg.py", flush=True)
            if args.import_design_contract is not None:
                for source, member in (
                    (args.import_design_contract, "materialized_binding_contract.mjs"),
                    (args.import_design_source_emitter, "materialized_source_emitter.mjs"),
                    (args.import_design_ids_map, "materialized_ids_map.mjs"),
                ):
                    staged = stage / "jsx-runtime" / member
                    staged.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(source, staged)
                    files.append(staged)
                    names.append(f"jsx-runtime/{member}")
                    print(f"bundled: {source} -> jsx-runtime/{member}", flush=True)
            else:
                print("note: packaging a pre-contract import-design payload without "
                      "jsx-runtime/materialized_binding_contract.mjs", flush=True)
            if args.node_runtime is not None:
                node_name = "node.exe" if is_windows else "node"
                node_dir = stage / "browser_capture"
                node_dir.mkdir(parents=True, exist_ok=True)
                staged_node = stage_binary(
                    args.node_runtime, node_dir, node_name, is_windows
                )
                files.append(staged_node)
                names.append(f"browser_capture/{node_name}")
                staged_node_license = node_dir / "node.LICENSE"
                shutil.copy2(args.node_license, staged_node_license)
                files.append(staged_node_license)
                names.append("browser_capture/node.LICENSE")
            runtime_manifest = (
                Path(__file__).resolve().parents[1]
                / "import-design" / "browser_capture" / "runtime_manifest.txt"
            )
            runtime_names = tuple(
                line.strip()
                for line in runtime_manifest.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.lstrip().startswith("#")
            )
            for runtime_name in runtime_names:
                runtime_file = args.import_design_runtime_dir / runtime_name
                if not runtime_file.is_file():
                    print(f"FAIL: browser-capture runtime missing {runtime_file}",
                          file=sys.stderr)
                    return 2
                files.append(runtime_file)
                names.append(f"browser_capture/{runtime_name}")
            print(f"bundled: {args.import_design_binary} -> {import_name} "
                  "with browser_capture runtime", flush=True)

        wgpu = find_wgpu_lib(args.build_dir, args.platform)
        if wgpu is not None and wgpu.exists():
            staged_wgpu = stage / wgpu.name
            shutil.copy2(wgpu, staged_wgpu)
            if is_macos:
                print("re-signing bundled macOS wgpu runtime", flush=True)
                resign_macos(staged_wgpu)
            files.append(staged_wgpu)
            names.append(wgpu.name)
            print(f"bundled: {wgpu} -> {wgpu.name}", flush=True)
        else:
            # Hard failure. Previously this was a warning-and-continue,
            # which lets release-cli.yml treat script success as a pass
            # and publish an artifact without its required runtime
            # library — crashing every user machine on startup.
            # The v0.15/0.16/0.17 release-pipeline history showed this
            # must fail before publication.
            print("ERROR: wgpu native library not found — refusing to "
                  "package an unportable tarball. Searched cache roots "
                  "(see find_wgpu_lib). Verify setup.sh ran and the "
                  "FetchContent cache is populated before running "
                  "package_cli.py.",
                  file=sys.stderr)
            return 1

        # Rewrite rpaths so the bundled dylib is found via @loader_path
        # (macOS) or $ORIGIN (Linux). Windows finds DLLs in the same
        # directory automatically. Apply to both staged binaries so
        # `pulp-cpp` can also load the bundled wgpu — without this the
        # delegate path crashes on a clean user machine.
        if is_macos:
            print("rewriting macOS rpath: pulp", flush=True)
            fix_rpath_macos(staged_bin)
            if staged_cpp is not None:
                print("rewriting macOS rpath: pulp-cpp", flush=True)
                fix_rpath_macos(staged_cpp)
            if staged_mcp is not None:
                print("rewriting macOS rpath: pulp-mcp", flush=True)
                fix_rpath_macos(staged_mcp)
            if staged_broker is not None:
                print("rewriting macOS rpath: pulp-control-broker", flush=True)
                fix_rpath_macos(staged_broker)
            if staged_control_host is not None:
                print("rewriting macOS rpath: pulp-control-standalone-host", flush=True)
                fix_rpath_macos(staged_control_host)
            if staged_import is not None:
                print("rewriting macOS rpath: pulp-import-design", flush=True)
                fix_rpath_macos(staged_import)
        elif is_linux:
            print("rewriting Linux rpath: pulp", flush=True)
            fix_rpath_linux(staged_bin)
            if staged_cpp is not None:
                print("rewriting Linux rpath: pulp-cpp", flush=True)
                fix_rpath_linux(staged_cpp)
            if staged_mcp is not None:
                print("rewriting Linux rpath: pulp-mcp", flush=True)
                fix_rpath_linux(staged_mcp)
            if staged_import is not None:
                print("rewriting Linux rpath: pulp-import-design", flush=True)
                fix_rpath_linux(staged_import)

        if is_windows:
            write_zip(args.out, files, names)
        else:
            write_tarball(args.out, files, names)

        print(f"wrote {args.out} ({args.out.stat().st_size} bytes)",
              flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
