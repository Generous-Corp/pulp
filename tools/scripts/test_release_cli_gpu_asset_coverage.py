#!/usr/bin/env python3
"""Guard: every release-cli platform that REQUIRES GPU must have a Skia asset.

Root-cause backstop for the chrome/m150 linux-arm64 incident. The failure was
a *contradiction* between two files that no existing test cross-checked:

  * ``.github/workflows/release-cli.yml`` set
    ``PULP_REQUIRE_GPU_FOR_SDK=ON`` for ``linux-arm64`` (in both the CLI
    configure and the Linux SDK-build configure ``case`` blocks), which makes
    a missing Skia a FATAL configure error.
  * ``tools/deps/manifest.json`` had no ``linux-arm64`` entry under
    ``Skia → determinism → release_assets``, so
    ``fetch_skia_for_release.py`` correctly *skipped* the fetch.

Result: the linux-arm64 release leg FATALed with "Skia not found", every SDK
release stayed a draft, and ``test_skia_linux_arm64_asset.py`` stayed green
because it deliberately *tolerates* the absent asset. Nothing tied "I require
GPU here" to "I provide a Skia asset here".

This guard encodes that invariant:

    For every platform that release-cli.yml marks PULP_REQUIRE_GPU_FOR_SDK=ON,
    MATRIX_TO_MANIFEST[platform] must resolve to a release_assets entry in
    manifest.json.

It fails loudly the moment a platform is flipped GPU-ON without its Skia asset
being published + pinned (or vice-versa — an asset removed while still
required).

Run with:

    python3 -m pytest tools/scripts/test_release_cli_gpu_asset_coverage.py -v

or without pytest:

    python3 tools/scripts/test_release_cli_gpu_asset_coverage.py
"""
from __future__ import annotations

import importlib.util
import json
import pathlib
import re
import os
import subprocess
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
RELEASE_CLI = REPO_ROOT / ".github" / "workflows" / "release-cli.yml"
MANIFEST = REPO_ROOT / "tools" / "deps" / "manifest.json"
FETCH_SCRIPT = REPO_ROOT / "tools" / "scripts" / "fetch_skia_for_release.py"

# A case label line such as "  darwin-arm64|linux-x64)" — capture the tokens
# before the closing paren.
_CASE_LABEL = re.compile(r"^\s*([A-Za-z0-9_.\-|]+)\)\s*$")
_REQUIRE_ON = re.compile(r"PULP_REQUIRE_GPU_FOR_SDK=ON")


def gpu_on_platforms() -> set[str]:
    """Platforms whose case label is followed by a REQUIRE_GPU=ON assignment."""
    lines = RELEASE_CLI.read_text(encoding="utf-8").splitlines()
    found: set[str] = set()
    for i, line in enumerate(lines):
        m = _CASE_LABEL.match(line)
        if not m:
            continue
        # The REQUIRE_GPU="...=ON" assignment is the next line or two.
        window = "\n".join(lines[i + 1 : i + 3])
        if _REQUIRE_ON.search(window):
            for token in m.group(1).split("|"):
                token = token.strip()
                if token:
                    found.add(token)
    return found


def _load_fetch_module():
    spec = importlib.util.spec_from_file_location("fetch_skia_for_release", FETCH_SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _skia_release_assets() -> dict:
    data = json.loads(MANIFEST.read_text(encoding="utf-8"))
    for dep in data.get("dependencies", []):
        if isinstance(dep, dict) and dep.get("name") == "Skia":
            return dep.get("determinism", {}).get("release_assets", {})
    raise AssertionError("Skia entry missing from tools/deps/manifest.json")


class GpuOnRequiresAsset(unittest.TestCase):
    def test_parser_finds_the_known_gpu_on_platforms(self) -> None:
        # Sanity: the regex must actually be matching the workflow. If this
        # set ever empties out, the parser silently stopped working and the
        # real assertion below would pass vacuously.
        platforms = gpu_on_platforms()
        self.assertIn(
            "linux-x64",
            platforms,
            "parser failed to find any GPU-ON platform in release-cli.yml; "
            "the case-block format likely changed — update _CASE_LABEL.",
        )

    def test_every_gpu_on_platform_has_a_skia_asset(self) -> None:
        fetch = _load_fetch_module()
        mapping = fetch.MATRIX_TO_MANIFEST
        assets = _skia_release_assets()

        missing = []
        for platform in sorted(gpu_on_platforms()):
            self.assertIn(
                platform,
                mapping,
                f"release-cli.yml requires GPU for {platform!r} but it has no "
                f"MATRIX_TO_MANIFEST mapping in fetch_skia_for_release.py",
            )
            manifest_key = mapping[platform]
            if manifest_key not in assets:
                missing.append((platform, manifest_key))

        self.assertEqual(
            missing,
            [],
            "release-cli.yml sets PULP_REQUIRE_GPU_FOR_SDK=ON for platform(s) "
            "with no Skia release asset in manifest.json — the configure step "
            "will FATAL with 'Skia not found' and the release will stay a "
            "draft. Either publish + pin the asset, or drop the platform from "
            "the REQUIRE_GPU=ON case block. Offenders (platform -> manifest "
            f"key): {missing}",
        )


def _step_script(step_name: str) -> str:
    """The run block of one release-cli.yml step, dedented."""
    text = RELEASE_CLI.read_text(encoding="utf-8")
    block = text.split(f"- name: {step_name}\n", 1)[1]
    block = block.split("\n      - name: ", 1)[0]
    body = []
    for line in block.split("run: |\n", 1)[1].splitlines():
        if line.strip() and not line.startswith(" " * 10):
            break  # the run block ends where its indentation does
        body.append(line[10:])
    return "\n".join(body)


def _between(script: str, first: str, last: str) -> str:
    """The lines of `script` from the one starting with `first` up to and
    including the next line equal to `last`."""
    lines = script.splitlines()
    begin = next(i for i, line in enumerate(lines) if line.startswith(first))
    end = next(i for i in range(begin, len(lines)) if lines[i] == last)
    return "\n".join(lines[begin:end + 1])


class SourceCutoverRecipe(unittest.TestCase):
    """The release recipe follows the checked-out source's release contract."""

    def _run(self, platform, leg_policy, contract, windows_floor=None):
        script = _step_script("Read the source's release UI contract")
        with tempfile.TemporaryDirectory() as temp:
            scripts = pathlib.Path(temp) / "tools" / "scripts"
            scripts.mkdir(parents=True)
            data = {"platforms": [platform]}
            if contract is not None:
                data["ui_from_vellum_platforms"] = contract
            if windows_floor is not None:
                data["windows_cli_ui_mode_floor"] = windows_floor
            (scripts / "release_product_matrix.json").write_text(json.dumps(data), encoding="utf-8")
            github_env = pathlib.Path(temp) / "github-env"
            env = dict(os.environ, MATRIX_PLATFORM=platform, PULP_RELEASE_LEG_UI_POLICY=leg_policy,
                       GITHUB_ENV=str(github_env))
            result = subprocess.run(["bash", "-c", script], cwd=temp, env=env,
                                    capture_output=True, text=True, encoding="utf-8")
            exported = github_env.read_text(encoding="utf-8") if github_env.exists() else ""
        return result, exported

    def test_release_matrix_and_source_agree_on_the_windows_cutover(self):
        from release_build_matrix import BUILD_LEGS

        data = json.loads((REPO_ROOT / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8"))
        contract = data["ui_from_vellum_platforms"]
        self.assertEqual(set(contract), {"darwin-arm64", "windows-arm64", "windows-x64"})
        for platform in ("windows-x64", "windows-arm64"):
            with self.subTest(platform=platform):
                policy = BUILD_LEGS[platform]["ui_from_vellum"]
                self.assertEqual(policy, "ON")
                floor = data["windows_cli_ui_mode_floor"]
                for source, source_floor, expected in (
                    (contract, floor, "ON"),
                    (["darwin-arm64"], None, "OFF"),
                ):
                    result, exported = self._run(platform, policy, source, source_floor)
                    self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
                    self.assertIn(f"PULP_RELEASE_UI_FROM_VELLUM={expected}\n", exported)
                result, exported = self._run(platform, policy, ["darwin-arm64"], floor)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(exported, "")

    def test_windows_release_configure_uses_the_selected_sources_ui_mode(self):
        script = _step_script("Configure (CLI, no WebView on Linux)")
        for platform, mode in (
            ("windows-x64", "ON"),
            ("windows-arm64", "ON"),
            ("windows-x64", "OFF"),
            ("linux-x64", "OFF"),
        ):
            with self.subTest(platform=platform, mode=mode):
                run = script.replace("${{ matrix.platform }}", platform).replace(
                    "${{ runner.os == 'Linux' && '-DPULP_BUILD_WEBVIEW=OFF' || '-DPULP_BUILD_WEBVIEW=ON' }}",
                    "-DPULP_BUILD_WEBVIEW=OFF" if platform == "linux-x64" else "-DPULP_BUILD_WEBVIEW=ON",
                )
                result = subprocess.run(
                    ["bash", "-eo", "pipefail", "-c",
                     'cmake() { printf "%s\n" "$@"; };\n' + run],
                    env=dict(os.environ, RELEASE_TAG="v1.288.4", PULP_RELEASE_UI_FROM_VELLUM=mode),
                    text=True, encoding="utf-8", capture_output=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                args = result.stdout.splitlines()
                self.assertIn("-DPULP_REQUIRE_GPU_FOR_SDK=ON", args)
                if mode == "ON":
                    self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", args)
                    self.assertIn("-DPULP_ENABLE_PULP_VELLUM_GRAPH=ON", args)
                    self.assertIn("-DPULP_ENABLE_DESIGN_IMPORT=OFF", args)
                    self.assertIn("-DPULP_ENABLE_SCENE3D=OFF", args)
                else:
                    self.assertNotIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", args)
                    self.assertIn("-DPULP_ENABLE_SCENE3D=ON", args)

    def test_recipe_follows_the_source_contract(self):
        cases = [
            # (platform, leg policy, source contract, expected mode, expected pre-cutover)
            ("darwin-arm64", "ON", ["darwin-arm64"], "ON", "0"),   # a post-cutover source
            ("darwin-arm64", "ON", None, "OFF", "1"),              # an older tag: its own recipe
            ("darwin-x64", "OFF", ["darwin-arm64"], "OFF", "0"),   # another leg of a new source
            ("linux-x64", "OFF", None, "OFF", "1"),
        ]
        for platform, policy, contract, mode, pre in cases:
            with self.subTest(platform=platform, contract=contract):
                result, exported = self._run(platform, policy, contract)
                self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
                self.assertIn(f"PULP_RELEASE_UI_FROM_VELLUM={mode}\n", exported)
                self.assertIn(f"PULP_RELEASE_SOURCE_PRE_CUTOVER={pre}\n", exported)

    def test_recipe_refuses_a_contract_it_cannot_honour(self):
        cases = {
            "source ON, policy OFF": ("darwin-arm64", "OFF", ["darwin-arm64"]),
            "source OFF, policy ON": ("darwin-arm64", "ON", ["darwin-x64"]),
            "malformed contract": ("darwin-arm64", "ON", "darwin-arm64"),
            "malformed policy": ("darwin-arm64", "", ["darwin-arm64"]),
        }
        for name, (platform, policy, contract) in cases.items():
            with self.subTest(case=name):
                result, exported = self._run(platform, policy, contract)
                self.assertNotEqual(result.returncode, 0, name)
                self.assertEqual(exported, "")


class TarballUiModeChecks(unittest.TestCase):
    """The Unix tarball step's UI-mode checks, run on fixture staging trees."""

    def _run(self, cache_lines, policy, pre_cutover, staged_view=None):
        script = _step_script("Build SDK tarball (Unix)")
        policy_block = _between(script, 'if [ "$PULP_RELEASE_SOURCE_PRE_CUTOVER" = 0 ]', "fi")
        view_block = _between(script, 'SDK_UI_FROM_VELLUM="$(sed', "fi")
        archive_block = _between(script, 'if [ "$SDK_UI_FROM_VELLUM" = "ON" ]; then', "fi")
        body = "set -euo pipefail\n" + policy_block + "\n" + view_block + "\n" + archive_block + "\necho CHECKS-PASSED\n"
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            (root / "build-sdk").mkdir()
            (root / "build-sdk" / "CMakeCache.txt").write_text("\n".join(cache_lines) + "\n", encoding="utf-8")
            lib = root / "sdk-staging" / "lib"
            lib.mkdir(parents=True)
            for name in ("libpulp-view.a", "libpulp-view-core.a"):
                if staged_view == "files":
                    (lib / name).write_bytes(b"!<arch>\n")
                elif staged_view == "dangling":
                    (lib / name).symlink_to(root / "missing" / name)
            stub = root / "tools" / "scripts"
            stub.mkdir(parents=True)
            (stub / "check_vellum_sdk_staging.py").write_text("raise SystemExit(0)\n", encoding="utf-8")
            env = dict(os.environ, PULP_RELEASE_UI_FROM_VELLUM=policy,
                       PULP_RELEASE_SOURCE_PRE_CUTOVER=pre_cutover)
            return subprocess.run(["bash", "-c", body], cwd=temp, env=env, capture_output=True, text=True, encoding="utf-8")

    def test_policy_and_cache_must_agree_on_a_post_cutover_source(self):
        on = ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON"]
        off = ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF"]
        self.assertEqual(self._run(on, "ON", "0").returncode, 0)               # control
        self.assertEqual(self._run(off, "OFF", "0", "files").returncode, 0)    # control
        for name, cache, policy, view in (
            ("ON cache on an OFF leg", on, "OFF", "files"),
            ("OFF cache on an ON leg", off, "ON", "files"),
            ("missing mode record", [], "ON", None),
            ("duplicate mode record", on + on, "ON", None),
        ):
            with self.subTest(case=name):
                self.assertNotEqual(self._run(cache, policy, "0", view).returncode, 0, name)

    def test_a_pre_cutover_source_keeps_its_own_checks(self):
        # An older source has no mode record at all; the new checks do not run.
        result = self._run([], "OFF", "1", "files")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_dangling_view_archive_link_is_refused_in_vellum_mode(self):
        on = ["PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON"]
        self.assertEqual(self._run(on, "ON", "0").returncode, 0)               # control: none staged
        result = self._run(on, "ON", "0", "dangling")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must not ship Pulp's own view archives", result.stdout)


class SharedAudioSdkRecipe(unittest.TestCase):
    def test_mac_sdk_arguments_enable_only_arm64_explicit_capability(self):
        workflow = RELEASE_CLI.read_text()
        block = workflow.split("- name: Prepare SDK build dir (macOS)", 1)[1].split(
            "- name: Build SDK tarball (Unix)", 1)[0]
        script = block.split("run: |\n", 1)[1].split("        shell: bash", 1)[0]
        script = "\n".join(line[10:] for line in script.splitlines())
        # Keep this recipe test side-effect free: exercise governed-build's
        # command construction in dry-run mode, while fake cmake below still
        # captures the real configure arguments.
        script = script.replace(
            "tools/ci/governed-build.sh cmake --build",
            "tools/ci/governed-build.sh --dry-run cmake --build",
        )
        # Execute the actual recipe with command stubs: no build or configure.
        # This tests argument expansion/platform branching, not string presence.
        for platform, pre_cutover in (("darwin-arm64", "0"), ("darwin-arm64", "1"), ("darwin-x64", "0")):
            with self.subTest(platform=platform, pre_cutover=pre_cutover), tempfile.TemporaryDirectory() as temp:
                capture = pathlib.Path(temp) / "configure.args"
                # The recipe now invokes governed-build.sh.  A shell function
                # named cmake is not inherited by that child, so provide a
                # real executable in PATH.  This
                # keeps the fixture focused on configure-argument expansion;
                # governed-build still runs its production admission path.
                fake_cmake = pathlib.Path(temp) / "cmake"
                fake_cmake.write_text(
                    "#!/usr/bin/env bash\n"
                    "if [ \"$1\" = \"-S\" ]; then\n"
                    "  printf '%s\\n' \"$@\" > \"$CAPTURE\"\n"
                    "fi\n",
                    encoding="utf-8",
                )
                fake_cmake.chmod(0o755)
                env = dict(os.environ, RELEASE_TAG="v9.8.7", CAPTURE=str(capture),
                           PULP_RELEASE_SOURCE_PRE_CUTOVER=pre_cutover,
                           NUMBER_OF_PROCESSORS="2",
                           HOME=temp, XDG_STATE_HOME=temp, RUNNER_TEMP=temp,
                           GITHUB_ENV=str(pathlib.Path(temp) / "github-env"),
                           PATH=f"{temp}:{os.environ.get('PATH', '')}")
                result = subprocess.run(
                    ["bash", "-c", script.replace("${{ matrix.platform }}", platform)],
                    env=env, cwd=str(RELEASE_CLI.parents[2]), text=True, encoding="utf-8", capture_output=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                args = capture.read_text().splitlines()
                # A post-cutover arm64 source builds the Vellum-mode recipe:
                # both GPU-audio proof capabilities OFF, host GPU convolution
                # ON. A pre-cutover arm64 source keeps its own recipe: both
                # ON, host GPU convolution ON, the Vellum bridge from the
                # extracted archive, and no Vellum UI mode.
                arm64_pre = platform == "darwin-arm64" and pre_cutover == "1"
                state = "ON" if arm64_pre else "OFF"
                for name in ("EXACT_PROVIDER_PROOF", "ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER"):
                    self.assertIn(f"-DPULP_GPU_AUDIO_{name}={state}", args)
                    self.assertEqual(sum(arg.startswith(f"-DPULP_GPU_AUDIO_{name}=") for arg in args), 1)
                if platform == "darwin-arm64":
                    self.assertIn("-DPULP_HOST_ENABLE_GPU_CONVOLUTION=ON", args)
                    self.assertIn("-DPULP_ENABLE_PULP_VELLUM=ON", args)
                if platform == "darwin-arm64" and not arm64_pre:
                    self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", args)
                else:
                    self.assertNotIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", args)
                if arm64_pre:
                    self.assertTrue(any(a.startswith("-DCMAKE_PREFIX_PATH=") and a.endswith("/vellum-sdk/sdk") for a in args), args)
                self.assertIn("-DPULP_PROFILE=release", args)
                self.assertNotIn("-DPULP_ENABLE_AUDIO_PROBES=OFF", args)
                self.assertNotIn("-DPULP_BUILD_TESTS=OFF", args)
                self.assertIn("-DPULP_REQUIRE_GPU_FOR_SDK=ON", args)


if __name__ == "__main__":
    unittest.main()
