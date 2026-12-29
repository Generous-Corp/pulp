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
import textwrap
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


class VellumLockRecipe(unittest.TestCase):
    def read_archive_pin(self, lock, platform):
        workflow = RELEASE_CLI.read_text(encoding="utf-8")
        matches = re.findall(r"<<'PY'\n(.*?)\n          PY", workflow, re.DOTALL)
        script, = (body for body in matches if "pulp-vellum-sdk-url" in body)
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            (root / "pulp.lock").write_text(json.dumps(lock), encoding="utf-8")
            result = subprocess.run(
                ["python3", "-I", "-c", textwrap.dedent(script), platform], cwd=temp,
                env=dict(os.environ, RUNNER_TEMP=temp), capture_output=True, text=True, encoding="utf-8",
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            return [(root / f"pulp-vellum-sdk-{field}").read_text(encoding="utf-8").strip()
                    for field in ("url", "digest")]

    def test_archive_pin_tracks_the_platform_and_keeps_historical_darwin_releases(self):
        darwin = {"url": "https://example.invalid/darwin.tar.gz", "digest": "a" * 64}
        linux = {"url": "https://example.invalid/linux.tar.gz", "digest": "b" * 64}
        v2 = {"schema": "pulp.lock.v2", "vellum": {"sdk": {"darwin-arm64": darwin, "linux-x64": linux}}}
        self.assertEqual(self.read_archive_pin(v2, "darwin-arm64"), list(darwin.values()))
        self.assertEqual(self.read_archive_pin(v2, "linux-x64"), list(linux.values()))
        v1 = {"schema": "pulp.lock.v1", "vellum": {"sdk_url": darwin["url"], "sdk_digest": darwin["digest"]}}
        self.assertEqual(self.read_archive_pin(v1, "darwin-arm64"), list(darwin.values()))


class SourceCutoverRecipe(unittest.TestCase):
    """The release recipe follows the checked-out source's release contract."""

    def _run(self, platform, leg_policy, contract):
        script = _step_script("Read the source's release UI contract")
        with tempfile.TemporaryDirectory() as temp:
            scripts = pathlib.Path(temp) / "tools" / "scripts"
            scripts.mkdir(parents=True)
            data = {"platforms": [platform]}
            if contract is not None:
                data["ui_from_vellum_platforms"] = contract
            (scripts / "release_product_matrix.json").write_text(json.dumps(data), encoding="utf-8")
            github_env = pathlib.Path(temp) / "github-env"
            env = dict(os.environ, MATRIX_PLATFORM=platform, PULP_RELEASE_LEG_UI_POLICY=leg_policy,
                       GITHUB_ENV=str(github_env))
            result = subprocess.run(["bash", "-c", script], cwd=temp, env=env,
                                    capture_output=True, text=True, encoding="utf-8")
            exported = github_env.read_text(encoding="utf-8") if github_env.exists() else ""
        return result, exported

    def test_this_source_declares_both_mac_cutovers(self):
        data = json.loads((RELEASE_CLI.parents[2] / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8"))
        self.assertEqual(data.get("ui_from_vellum_platforms"), ["darwin-arm64", "darwin-x64"])

    def test_recipe_follows_the_source_contract(self):
        cases = [
            # (platform, leg policy, source contract, expected mode, expected pre-cutover)
            ("darwin-arm64", "ON", ["darwin-arm64"], "ON", "0"),   # a post-cutover source
            ("darwin-arm64", "ON", None, "OFF", "1"),              # an older tag: its own recipe
            ("darwin-x64", "OFF", ["darwin-arm64"], "OFF", "0"),   # another leg of a new source
            ("darwin-x64", "ON", ["darwin-arm64", "darwin-x64"], "ON", "0"),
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
        # What the source stamp would find: the files present when the build starts.
        build_line = 'PULP_BUILD_JOBS="$jobs" tools/ci'
        self.assertEqual(script.count(build_line), 1)
        script = script.replace(build_line, 'ls > "$CAPTURE.build"; ' + build_line)
        # Execute the actual recipe with command stubs: no build or configure.
        # This tests argument expansion/platform branching, not string presence.
        # The older sources: before any stamp, and with the earlier stamp, whose
        # option had another name and whose script needed an existing directory.
        no_stamp = {"core/gpu_audio/CMakeLists.txt": "# no stamp option\n"}
        earlier_stamp = {
            "core/gpu_audio/CMakeLists.txt":
                'option(PULP_GPU_AUDIO_STAMP_SOURCE "Record the source commit in pulp-gpu-audio" OFF)\n',
            "tools/cmake/PulpSourceStamp.cmake": 'file(WRITE "${OUTPUT}" "")\n',
        }
        for platform, ui, pre_cutover, older in (
                ("darwin-arm64", "ON", "0", {}), ("darwin-arm64", "ON", "0", no_stamp),
                ("darwin-arm64", "ON", "0", earlier_stamp), ("darwin-arm64", "OFF", "1", earlier_stamp),
                ("darwin-arm64", "OFF", "1", {}),
                # A source whose contract has no Intel entry keeps Pulp's own UI there.
                ("darwin-x64", "OFF", "0", {}), ("darwin-x64", "ON", "0", {})):
            with self.subTest(platform=platform, ui=ui, pre_cutover=pre_cutover, older=list(older.values())), tempfile.TemporaryDirectory() as temp:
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
                # The pinned Vellum SDK is not downloaded: curl leaves an empty
                # archive, and shasum records which digest the recipe asks for.
                fake_curl = pathlib.Path(temp) / "curl"
                fake_curl.write_text(
                    "#!/usr/bin/env bash\n"
                    "while [ \"$1\" != \"--output\" ]; do shift; done\n"
                    "tar -czf \"$2\" -T /dev/null\n",
                    encoding="utf-8",
                )
                fake_curl.chmod(0o755)
                fake_shasum = pathlib.Path(temp) / "shasum"
                fake_shasum.write_text("#!/usr/bin/env bash\ncat > \"$CAPTURE.digest\"\n", encoding="utf-8")
                fake_shasum.chmod(0o755)
                # The source tree by links, so the CLI archive that the package
                # step leaves there does not touch the real one.
                checkout = pathlib.Path(temp) / "checkout"
                checkout.mkdir()
                for entry in RELEASE_CLI.parents[2].iterdir():
                    (checkout / entry.name).symlink_to(entry)
                for name, text in older.items():
                    # Real directories down to the file, links beside it.
                    for parent in reversed(pathlib.PurePath(name).parents[:-1]):
                        (checkout / parent).unlink()
                        (checkout / parent).mkdir()
                        for entry in (RELEASE_CLI.parents[2] / parent).iterdir():
                            (checkout / parent / entry.name).symlink_to(entry)
                    (checkout / name).unlink()
                    (checkout / name).write_text(text, encoding="utf-8")
                archive = checkout / f"pulp-{platform}.tar.gz"
                archive.unlink(missing_ok=True)
                archive.write_bytes(b"cli")
                env = dict(os.environ, RELEASE_TAG="v9.8.7", CAPTURE=str(capture),
                           PULP_RELEASE_SOURCE_PRE_CUTOVER=pre_cutover,
                           PULP_RELEASE_UI_FROM_VELLUM=ui,
                           NUMBER_OF_PROCESSORS="2",
                           HOME=temp, XDG_STATE_HOME=temp, RUNNER_TEMP=temp,
                           GITHUB_ENV=str(pathlib.Path(temp) / "github-env"),
                           PATH=f"{temp}:{os.environ.get('PATH', '')}")
                result = subprocess.run(
                    ["bash", "-c", script.replace("${{ matrix.platform }}", platform)],
                    env=env, cwd=str(checkout), text=True, encoding="utf-8", capture_output=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                args = capture.read_text().splitlines()
                # A post-cutover arm64 source builds the Vellum-mode recipe:
                # exact provider proof OFF, shared convolver ON, and host GPU
                # convolution ON. A pre-cutover arm64 source keeps its own recipe: both
                # ON, host GPU convolution ON, the Vellum bridge from the
                # extracted archive, and no Vellum UI mode.
                arm64_pre = platform == "darwin-arm64" and pre_cutover == "1"
                expected = {
                    "EXACT_PROVIDER_PROOF": "ON" if arm64_pre else "OFF",
                    "ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER": "ON"
                    if platform == "darwin-arm64"
                    else "OFF",
                }
                for name, state in expected.items():
                    self.assertIn(f"-DPULP_GPU_AUDIO_{name}={state}", args)
                    self.assertEqual(sum(arg.startswith(f"-DPULP_GPU_AUDIO_{name}=") for arg in args), 1)
                # Only an arm64 SDK whose source has the option records its
                # commit. An older source gets no stamp argument of any name.
                stamps = platform == "darwin-arm64" and not arm64_pre and not older
                self.assertEqual(
                    [arg for arg in args if "STAMP" in arg],
                    ["-DPULP_GPU_AUDIO_RELEASE_SOURCE_STAMP=ON"] if stamps else [],
                )
                # Its build must not see the CLI archive, which counts as a
                # change; the later steps need the archive back.
                at_build = pathlib.Path(f"{capture}.build").read_text(encoding="utf-8").split()
                self.assertEqual(archive.name in at_build, not stamps)
                self.assertEqual(archive.read_bytes(), b"cli")
                if platform == "darwin-arm64":
                    self.assertIn("-DPULP_HOST_ENABLE_GPU_CONVOLUTION=ON", args)
                if arm64_pre or ui == "ON":
                    digest = pathlib.Path(f"{capture}.digest").read_text(encoding="utf-8").split()[0]
                    lock = json.loads((checkout / "pulp.lock").read_text(encoding="utf-8"))
                    self.assertIn(digest, json.dumps(lock["vellum"]["sdk"][platform]))
                    self.assertIn("-DPULP_ENABLE_PULP_VELLUM=ON", args)
                else:
                    self.assertFalse(pathlib.Path(f"{capture}.digest").exists())
                if ui == "ON":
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
