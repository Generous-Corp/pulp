#!/usr/bin/env python3
"""Self-test census_profiles.py: every profile is walked, a stale sibling is caught, a cache cannot hide one.

The controls matter more than the cases: the digest must NOT move for an edit the
census cannot see (a .cpp), or it would force a regeneration on every PR, and a
stale sibling profile must be reported by the one-command check while the single
local-tree check still passes, which is the gap this script closes.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import platform
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import census_profiles as cp  # noqa: E402
import gates_script_inputs as gsi  # noqa: E402

HOST = f"{platform.system().lower()}-{platform.machine().lower()}"
KEY_ALL, KEY_NONE = f"{HOST}-ausdk+js+vst3", f"{HOST}-js"


def sh(cwd: Path, *cmd: str) -> str:
    return subprocess.run(cmd, cwd=cwd, check=True, capture_output=True, text=True, encoding="utf-8").stdout


def features(sdk: str, gpu: str = "OFF") -> dict:
    return {"PULP_HAS_SKIA": gpu, "PULP_ENABLE_JS": "ON", "PULP_HAS_VST3": sdk, "PULP_HAS_AUSDK": sdk}


def census(extra: dict | None = None) -> str:
    profiles = {KEY_ALL: {"features": features("ON")}, KEY_NONE: {"features": features("OFF")},
                "plan9-mips-none": {"features": features("OFF")}, **(extra or {})}
    return json.dumps({"profiles": profiles})


def fake_cmake(path: Path, record: Path, features_json: dict, mode: str = "", cache_gpu: str | None = None) -> None:
    extra = {"fail": 'echo "CMake Error: boom" >&2; exit 1', "compile": 'touch "$build/stray.o"',
             "nofacts": 'rm -f "$build/consumption-census-facts.json"',
             "badfacts": 'echo "{" > "$build/consumption-census-facts.json"'}.get(mode, "")
    cache_gpu = cache_gpu or ("ON" if features_json.get("PULP_HAS_SKIA") == "ON" else "OFF")
    if mode == "wrong-feature":
        cache_gpu = "OFF"
    facts_system = ("Plan9" if mode in ("other-platform", "other-platform-toolchain", "other-platform-cross",
                                        "other-platform-cross-unrelated") else platform.system())
    if mode in ("unrelated-feature", "other-platform-cross-unrelated"):
        features_json = {**features_json, "PULP_ENABLE_JS": "OFF"}
    toolchain = {
        # A native toolchain file: present, but it targets this host.
        "other-platform-toolchain": 'echo "CMAKE_TOOLCHAIN_FILE:FILEPATH=/x/toolchain.cmake" >> "$build/CMakeCache.txt"',
        # A genuine cross-target request: another system name.
        "other-platform-cross": 'echo "CMAKE_SYSTEM_NAME:STRING=Plan9" >> "$build/CMakeCache.txt"',
        "other-platform-cross-unrelated": 'echo "CMAKE_SYSTEM_NAME:STRING=Plan9" >> "$build/CMakeCache.txt"',
    }.get(mode, "")
    path.write_text(f"""#!/bin/sh
echo "$GIT_OPTIONAL_LOCKS" > "{record}.locks"
src=""; build=""
while [ $# -gt 0 ]; do
  case "$1" in -S) src="$2"; shift ;; -B) build="$2"; shift ;; esac
  shift
done
echo "$src" > "{record}"
mkdir -p "$build"
echo "PULP_ENABLE_GPU:BOOL={cache_gpu}" > "$build/CMakeCache.txt"
{toolchain}
cat > "$build/consumption-census-facts.json" <<'EOF'
{json.dumps({"facts_schema": 1, "system_name": facts_system, "system_processor": platform.machine(),
             "features": features_json})}
EOF
{extra}
""", encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class CensusProfilesTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name).resolve() / "repo"
        for rel, text in {
            "docs/status/consumption-profiles.json": census(),
            "CMakeLists.txt": "project(x)\n",
            "core/CMakeLists.txt": "add_library(a)\n",
            "core/include/a.hpp": "",
            "core/src/a.cpp": "int a;\n",
            "tools/scripts/consumption_census.py": "# census\n",
            "tools/scripts/census_profiles.py": "# script\n",
            "tools/scripts/configure_only.py": "# recipe\n",
        }.items():
            path = self.root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        for sdk in ("vst3sdk", "AudioUnitSDK"):
            (self.root / "external" / sdk).mkdir(parents=True)
        (self.root / "external" / "choc").mkdir()
        (self.root / "build-old").mkdir()
        sh(self.root, "git", "init", "-q")
        sh(self.root, "git", "add", "-A")

    def test_profiles_split_by_platform(self) -> None:
        specs, other = cp.committed_specs(self.root)
        self.assertEqual([s.key for s in specs], [KEY_ALL, KEY_NONE])
        self.assertEqual(other, ["plan9-mips-none"])

    def test_spec_maps_features_to_sdks_and_cmake_options(self) -> None:
        specs, _ = cp.committed_specs(self.root)
        self.assertEqual(specs[0].sdks(), {"vst3sdk", "AudioUnitSDK"})
        self.assertEqual(specs[1].sdks(), set())
        gpu = cp.Spec(KEY_NONE, features("OFF", gpu="ON"))
        self.assertIn("-DPULP_ENABLE_GPU=ON", gpu.cmake_args())
        self.assertIn("-DPULP_ENABLE_GPU=OFF", specs[1].cmake_args())

    def test_overlay_omits_only_the_sdks_a_profile_does_not_record(self) -> None:
        dest = Path(self._tmp.name) / "overlay"
        dest.mkdir()
        cp.make_overlay(self.root, dest, set())
        self.assertFalse((dest / "external" / "vst3sdk").exists())
        self.assertFalse((dest / "external" / "AudioUnitSDK").exists())
        self.assertTrue((dest / "external" / "choc").exists())
        self.assertTrue((dest / "core").is_symlink())
        self.assertFalse((dest / "build-old").exists(), "a build dir must never be part of the source view")
        self.assertTrue((self.root / "external" / "vst3sdk").is_dir(), "the checkout itself is untouched")

    def test_a_submodule_is_an_empty_directory_so_git_status_still_works(self) -> None:
        (self.root / "planning").mkdir()
        sh(self.root, "git", "update-index", "--add", "--cacheinfo", "160000,1234567890123456789012345678901234567890,planning")
        dest = Path(self._tmp.name) / "overlay"
        dest.mkdir()
        cp.make_overlay(self.root, dest, set())
        self.assertTrue((dest / "planning").is_dir() and not (dest / "planning").is_symlink())
        self.assertTrue((dest / "core").is_symlink(), "an ordinary directory is still a symlink")

    def test_the_overlay_lives_in_the_worktree_under_a_build_name(self) -> None:
        # CMake refuses a checkout under the system temp dir, which is where the first version put it.
        with cp.scratch_source_dir(self.root) as scratch:
            path = Path(scratch)
            self.assertEqual(path.parent, self.root)
            self.assertTrue(path.name.startswith("build"))
            overlay = cp.make_overlay(self.root, path, set())
            self.assertFalse((overlay / path.name).exists(), "the overlay must not contain itself")
        self.assertFalse(path.exists(), "removed when the profile is done")

    def test_control_overlay_keeps_the_sdks_it_is_told_to(self) -> None:
        dest = Path(self._tmp.name) / "overlay"
        dest.mkdir()
        cp.make_overlay(self.root, dest, {"vst3sdk"})
        self.assertTrue((dest / "external" / "vst3sdk").exists())
        self.assertFalse((dest / "external" / "AudioUnitSDK").exists())

    def test_digest_moves_for_cmake_and_header_edits(self) -> None:
        base = cp.inputs_digest(self.root)
        original = (self.root / "core/CMakeLists.txt").read_text(encoding="utf-8")
        (self.root / "core/CMakeLists.txt").write_text("add_library(b)\n", encoding="utf-8")
        self.assertNotEqual(cp.inputs_digest(self.root), base)
        (self.root / "core/CMakeLists.txt").write_text(original, encoding="utf-8")
        self.assertEqual(cp.inputs_digest(self.root), base)
        (self.root / "core/include/b.hpp").write_text("", encoding="utf-8")
        sh(self.root, "git", "add", "core/include/b.hpp")
        self.assertNotEqual(cp.inputs_digest(self.root), base)

    def test_a_profile_digest_moves_only_with_its_own_block_or_the_header_lists(self) -> None:
        document = json.loads(census())
        common = cp.inputs_digest(self.root)
        base = {k: cp.profile_digest(common, document, k) for k in (KEY_ALL, KEY_NONE)}
        edited = json.loads(census())
        edited["profiles"][KEY_NONE]["features"]["PULP_ENABLE_JS"] = "OFF"
        self.assertNotEqual(cp.profile_digest(common, edited, KEY_NONE), base[KEY_NONE])
        self.assertEqual(cp.profile_digest(common, edited, KEY_ALL), base[KEY_ALL],
                         "a sibling's cached result must survive an edit it cannot see")
        edited["public_headers_by_root"] = {"core/include": ["a.hpp"]}
        self.assertNotEqual(cp.profile_digest(common, edited, KEY_ALL), base[KEY_ALL])

    def test_control_digest_ignores_an_edit_the_census_cannot_see(self) -> None:
        base = cp.inputs_digest(self.root)
        (self.root / "core/src/a.cpp").write_text("int a = 2;\n", encoding="utf-8")
        self.assertEqual(cp.inputs_digest(self.root), base)

    def configure(self, spec: cp.Spec, cmake_features: dict, mode: str = "") -> tuple[str, str]:
        record = Path(self._tmp.name) / "source-arg"
        script = Path(self._tmp.name) / "cmake"
        fake_cmake(script, record, cmake_features, mode,
                   "ON" if spec.features.get("PULP_HAS_SKIA") == "ON" else "OFF")
        build, scratch = Path(tempfile.mkdtemp(dir=self._tmp.name)), Path(tempfile.mkdtemp(dir=self._tmp.name))
        with mock.patch.dict(os.environ, {"CMAKE": str(script), "PULP_CONFIGURE_ONLY_GOVERNOR": "",
                                          "SKIA_DIR": "", "PULP_SKIA_CACHE": "",
                                          "PULP_SKIA_CACHE_ROOT": ""}), \
                contextlib.redirect_stderr(io.StringIO()):
            self.kind, why, _ = cp.configure_profile(self.root, spec, build, scratch)
        return why, record.read_text(encoding="utf-8").strip() if record.exists() else ""

    def test_sdk_less_profile_is_configured_from_the_overlay(self) -> None:
        none = cp.Spec(KEY_NONE, features("OFF"))
        why, source = self.configure(none, features("OFF"))
        self.assertEqual(why, "")
        self.assertNotEqual(Path(source), self.root)
        self.assertFalse((Path(source) / "external" / "vst3sdk").exists(), "the view omits the SDKs")

    def test_force_overlay_configures_even_a_buildable_profile_from_the_view(self) -> None:
        record = Path(self._tmp.name) / "source-arg"
        script = Path(self._tmp.name) / "cmake"
        fake_cmake(script, record, features("ON"))
        build, scratch = Path(self._tmp.name) / "b", Path(self._tmp.name) / "s"
        build.mkdir()
        scratch.mkdir()
        with mock.patch.dict(os.environ, {"CMAKE": str(script), "PULP_CONFIGURE_ONLY_GOVERNOR": ""}), \
                contextlib.redirect_stderr(io.StringIO()):
            _, why, source = cp.configure_profile(self.root, cp.Spec(KEY_ALL, features("ON")), build, scratch,
                                                  force_overlay=True)
        self.assertEqual(why, "")
        self.assertNotEqual(source, self.root)
        self.assertTrue((source / "external" / "vst3sdk").exists(), "the profile's SDKs are still present")

    def test_sdk_profile_is_configured_from_the_checkout(self) -> None:
        why, source = self.configure(cp.Spec(KEY_ALL, features("ON")), features("ON"))
        self.assertEqual(why, "")
        self.assertEqual(Path(source), self.root)

    def test_the_generator_is_given_the_tree_cmake_was_pointed_at_and_the_real_census(self) -> None:
        # An overlay profile records include roots under the overlay; read against the real
        # checkout they all look moved, which is the drift the first version reported.
        overlay = Path(self._tmp.name) / "overlay"
        cmd = cp.census_cmd(self.root, Path("/b"), "--check", overlay)
        self.assertEqual(cmd[cmd.index("--source-root") + 1], str(overlay))
        self.assertEqual(cmd[cmd.index("--census") + 1], str(self.root / "docs/status/consumption-profiles.json"))
        self.assertEqual(cmd[-1], "--check")

    def test_a_gpu_profile_without_skia_is_not_configurable(self) -> None:
        why, _ = self.configure(cp.Spec(f"{HOST}-js+skia", features("OFF", gpu="ON")), features("OFF"))
        self.assertIn("configures that feature set as", why)
        self.assertEqual(self.kind, cp.UNAVAILABLE)

    def test_a_feature_mismatch_with_available_skia_is_a_configuration_error(self) -> None:
        # A GPU profile configured without Skia while a Skia archive is present: only the
        # archive detection separates this from an unavailable host.
        spec = cp.Spec(f"{HOST}-js+skia", features("OFF", gpu="ON"))
        self.configure(spec, features("OFF"))
        self.assertEqual(self.kind, cp.UNAVAILABLE, "control: without the archive it is the host")
        skia = self.root / "external" / "skia-build" / "darwin-arm64-gpu" / "lib" / "Release" / "libskia.a"
        skia.parent.mkdir(parents=True)
        skia.write_bytes(b"skia")
        why, _ = self.configure(spec, features("OFF"))
        self.assertEqual(self.kind, cp.BROKEN)
        self.assertIn("expected", why)

    def test_a_feature_mismatch_without_capability_evidence_is_a_configuration_error(self) -> None:
        why, _ = self.configure(cp.Spec(f"{HOST}-js+skia", features("OFF", gpu="ON")),
                                features("OFF"), mode="wrong-feature")
        self.assertEqual(self.kind, cp.BROKEN)
        self.assertIn("expected", why)

    def test_a_platform_mismatch_needs_independent_evidence_of_another_target(self) -> None:
        spec = cp.Spec(KEY_NONE, features("OFF"))
        self.configure(spec, features("OFF"), mode="other-platform")
        self.assertEqual(self.kind, cp.BROKEN)
        # A toolchain file alone is not evidence: a native toolchain targets this host.
        self.configure(spec, features("OFF"), mode="other-platform-toolchain")
        self.assertEqual(self.kind, cp.BROKEN)
        # Control: a requested system name other than this host's is a genuine cross target.
        self.configure(spec, features("OFF"), mode="other-platform-cross")
        self.assertEqual(self.kind, cp.UNAVAILABLE)

    def test_a_cross_target_with_another_feature_difference_is_a_configuration_error(self) -> None:
        # The feature comparison runs before the platform one: a cross target does not
        # excuse a feature the configure did not honour.
        self.configure(cp.Spec(KEY_NONE, features("OFF")), features("OFF"), mode="other-platform-cross-unrelated")
        self.assertEqual(self.kind, cp.BROKEN)

    def test_missing_skia_plus_an_unrelated_feature_mismatch_is_a_configuration_error(self) -> None:
        spec = cp.Spec(f"{HOST}-js+skia", features("OFF", gpu="ON"))
        self.configure(spec, features("OFF"))
        self.assertEqual(self.kind, cp.UNAVAILABLE)  # control: missing Skia alone stays unavailable
        self.configure(spec, features("OFF"), mode="unrelated-feature")
        self.assertEqual(self.kind, cp.BROKEN)

    def test_a_broken_configure_is_an_error_never_an_unavailable_host(self) -> None:
        # What a change that breaks one sibling profile looks like must fail the gate, not exit 3.
        spec = cp.Spec(KEY_NONE, features("OFF"))
        for mode, expected in (("fail", "configure failed"), ("compile", "the configure compiled"),
                               ("nofacts", "no usable census facts"), ("badfacts", "no usable census facts")):
            with self.subTest(mode=mode):
                why, _ = self.configure(spec, features("OFF"), mode)
                self.assertEqual(self.kind, cp.BROKEN)
                self.assertIn(expected, why)

    def test_a_configure_that_got_no_lease_is_neither_broken_nor_a_pass(self) -> None:
        spec = cp.Spec(KEY_NONE, features("OFF"))
        with mock.patch.object(cp.configure_only, "_run", return_value="`bash governed-build.sh …` exited 75"):
            status, detail, inputs = cp.process(self.root, spec, "--check")
        self.assertEqual((status, inputs), (cp.BUSY, []))
        self.assertRegex(detail, "^not measured: .* exited 75$")
        with mock.patch.object(cp.configure_only, "_run", return_value="`bash governed-build.sh …` exited 1"):
            self.assertEqual(cp.process(self.root, spec, "--check")[0], "error")
        busy = {KEY_NONE: (cp.BUSY, detail)}
        rc, err, _ = self.run_main("--check", "--cached", results=busy)
        self.assertEqual(rc, cp.EXIT_HOST_BUSY, err)
        self.assertIn("because the host is busy", err)
        self.assertNotIn("--write", err)
        _, _, calls = self.run_main("--check", "--cached", results=busy)
        self.assertIn(KEY_NONE, calls, "it is measured again, never remembered")

    def test_drift_and_errors_outrank_a_busy_host(self) -> None:
        for other in ("drift", "error"):
            rc, _, _ = self.run_main("--check", results={KEY_ALL: (cp.BUSY, "x"), KEY_NONE: (other, "y")})
            self.assertEqual(rc, 1, other)
        rc, _, _ = self.run_main("--check", results={KEY_ALL: (cp.BUSY, "x"), KEY_NONE: ("not-configurable", "y")})
        self.assertEqual(rc, cp.EXIT_HOST_BUSY)

    def test_a_write_with_an_unmeasured_profile_publishes_nothing(self) -> None:
        path = self.root / cp.census.CENSUS_RELPATH
        before = path.stat().st_ino
        rc, _, _ = self.run_main("--write", results={KEY_NONE: (cp.BUSY, "x")})
        self.assertEqual((rc, path.stat().st_ino), (cp.EXIT_HOST_BUSY, before))

    def test_control_established_unavailability_stays_unavailable(self) -> None:
        self.configure(cp.Spec(f"{HOST}-js+skia", features("OFF", gpu="ON")), features("OFF"))
        self.assertEqual(self.kind, cp.UNAVAILABLE)
        import shutil
        shutil.rmtree(self.root / "external" / "vst3sdk")
        self.configure(cp.Spec(KEY_ALL, features("ON")), features("ON"))
        self.assertEqual(self.kind, cp.UNAVAILABLE)
        self.configure(cp.Spec(KEY_NONE, features("OFF")), features("OFF"))
        self.assertEqual(self.kind, "", "control: a good configure is neither")

    def test_process_reports_a_broken_configure_as_an_error_and_main_fails_and_never_caches_it(self) -> None:
        spec = cp.Spec(KEY_NONE, features("OFF"))
        with mock.patch.object(cp, "configure_profile", return_value=(cp.BROKEN, "configure failed: x", self.root)):
            status, detail, _ = cp.process(self.root, spec, "--check")
        self.assertEqual(status, "error")
        rc, err, _ = self.run_main("--check", "--cached", results={KEY_NONE: ("error", "configure failed: x")})
        self.assertEqual(rc, 1, err)
        self.assertIn("could not be measured", err)
        _, _, calls = self.run_main("--check", "--cached", results={KEY_NONE: ("error", "configure failed: x")})
        self.assertIn(KEY_NONE, calls, "an error is measured again, never remembered as unavailable")

    def test_the_configure_recipe_is_part_of_the_cache_key(self) -> None:
        base = cp.inputs_digest(self.root)
        (self.root / "tools/scripts/configure_only.py").write_text("# a different recipe\n", encoding="utf-8")
        self.assertNotEqual(cp.inputs_digest(self.root), base)

    def test_missing_sdk_names_the_bootstrap_command(self) -> None:
        import shutil
        shutil.rmtree(self.root / "external" / "vst3sdk")
        why, _ = self.configure(cp.Spec(KEY_ALL, features("ON")), features("ON"))
        self.assertIn("vst3sdk", why)
        self.assertIn("./setup.sh --deps-only --non-interactive", why)

    def run_main(self, *args: str, results: dict | None = None, inputs: dict | None = None) -> tuple[int, str, list[str]]:
        calls: list[str] = []

        def fake_process(root: Path, spec: cp.Spec, mode: str,
                         force_overlay: bool = False, census_path: Path | None = None) -> tuple[str, str, list[str]]:
            calls.append(spec.key)
            status, detail = (results or {}).get(spec.key, ("ok", "consumption_census_verified=true"))
            return status, detail, (inputs or {}).get(spec.key, [])

        err = io.StringIO()
        with mock.patch.object(cp, "process", fake_process), contextlib.redirect_stderr(err):
            rc = cp.main(["census_profiles.py", "--repo-root", str(self.root), *args])
        return rc, err.getvalue(), calls

    def test_check_walks_every_profile_and_a_stale_sibling_fails_with_the_one_command(self) -> None:
        rc, err, calls = self.run_main("--check", results={KEY_NONE: ("drift", "Pulp::host closure changed")})
        self.assertEqual(rc, 1, err)
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])
        self.assertIn("python3 tools/scripts/census_profiles.py --write", err)
        self.assertIn(f"drift            {KEY_NONE}", err)
        self.assertIn("plan9-mips-none: carried through untouched", err)

    def test_control_all_current_exits_zero(self) -> None:
        rc, err, calls = self.run_main("--check")
        self.assertEqual(rc, 0, err)
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_not_configurable_is_not_a_pass(self) -> None:
        rc, err, _ = self.run_main("--check", results={KEY_ALL: ("not-configurable", "no Skia library")})
        self.assertEqual(rc, 3, err)
        self.assertIn(f"NOT CHECKED here: {KEY_ALL}", err)

    def test_drift_outranks_not_configurable(self) -> None:
        rc, _, _ = self.run_main("--check", results={KEY_ALL: ("not-configurable", "x"), KEY_NONE: ("drift", "y")})
        self.assertEqual(rc, 1)

    def test_a_tampered_block_is_rechecked_while_its_verified_siblings_stay_cached(self) -> None:
        self.assertEqual(self.run_main("--check")[0], 0)
        document = json.loads((self.root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        document["profiles"][KEY_NONE]["features"]["PULP_ENABLE_JS"] = "OFF"
        (self.root / "docs/status/consumption-profiles.json").write_text(json.dumps(document), encoding="utf-8")
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_NONE])

    def test_cached_skips_a_verified_profile_and_a_later_edit_invalidates_it(self) -> None:
        self.assertEqual(self.run_main("--check")[0], 0)
        rc, _, calls = self.run_main("--check", "--cached")
        self.assertEqual((rc, calls), (0, []), "a profile verified for these inputs must not be configured again")
        (self.root / "core/CMakeLists.txt").write_text("add_library(changed)\n", encoding="utf-8")
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_force_overlay_never_reuses_a_non_overlay_cache_entry(self) -> None:
        self.assertEqual(self.run_main("--check")[0], 0)
        _, _, calls = self.run_main("--check", "--cached", "--force-overlay")
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_a_failed_profile_is_never_cached(self) -> None:
        self.run_main("--check", results={KEY_NONE: ("drift", "y")})
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_NONE])

    def test_a_forced_overlay_result_never_stands_in_for_a_default_run(self) -> None:
        self.assertEqual(self.run_main("--check", "--force-overlay")[0], 0)
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_an_unavailable_result_is_invalidated_by_a_file_its_configure_read(self) -> None:
        data = self.root / "tools" / "data.json"
        data.parent.mkdir(exist_ok=True)
        data.write_text("{}", encoding="utf-8")
        configures: list[str] = []

        def fake_configure(root: Path, spec: cp.Spec, build: Path, scratch: Path, force: bool = False):
            configures.append(spec.key)
            (build / "CMakeCache.txt").write_text("", encoding="utf-8")
            if spec.key == KEY_ALL:
                return cp.UNAVAILABLE, "this host configures that feature set as x", root
            return "", "", root

        def fake_inputs(build: Path, source: Path) -> list[str]:
            return ["tools/data.json"]

        def go() -> list[str]:
            configures.clear()
            err = io.StringIO()
            with mock.patch.object(cp, "configure_profile", fake_configure), \
                    mock.patch.object(cp, "configure_input_paths", fake_inputs), \
                    mock.patch.object(cp, "run_census", lambda *a, **k: (0, "consumption_census_verified=true")), \
                    contextlib.redirect_stderr(err):
                cp.main(["census_profiles.py", "--repo-root", str(self.root), "--check", "--cached"])
            return list(configures)

        self.assertEqual(go(), [KEY_ALL, KEY_NONE])
        self.assertEqual(go(), [], "control: nothing changed, both reused")
        data.write_text('{"changed": true}', encoding="utf-8")
        self.assertEqual(go(), [KEY_ALL, KEY_NONE])

    def test_dependency_coverage_survives_a_write_and_is_incomplete_until_measured(self) -> None:
        paths, complete = cp.dependency_coverage(self.root)
        self.assertEqual((paths, complete), (set(), False))
        inputs = {KEY_ALL: ["tools/data.json"], KEY_NONE: []}
        self.run_main("--check", inputs=inputs)
        self.assertEqual(cp.dependency_coverage(self.root), ({"tools/data.json"}, True))
        self.run_main("--write", inputs=inputs)
        self.assertEqual(cp.dependency_coverage(self.root), ({"tools/data.json"}, True))

    def test_the_staged_census_is_removed_when_a_measurement_raises(self) -> None:
        def boom(*a, **k):
            raise RuntimeError("measurement blew up")

        with mock.patch.object(cp, "process", boom), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(RuntimeError):
                cp.main(["census_profiles.py", "--repo-root", str(self.root), "--write"])
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.startswith(".census-write.")], [])

    def test_write_clears_the_cache(self) -> None:
        self.run_main("--check")
        self.run_main("--write")
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_write_publishes_the_census_only_after_every_profile_succeeds(self) -> None:
        census_path = self.root / "docs/status/consumption-profiles.json"
        original = census_path.read_bytes()
        calls: list[str] = []

        def fake_process(root: Path, spec: cp.Spec, mode: str, force_overlay: bool = False,
                         staged: Path | None = None) -> tuple[str, str, list[str]]:
            calls.append(spec.key)
            if staged is not None:
                staged.write_text("staged", encoding="utf-8")
            return ("error", "late profile failure", []) if spec.key == KEY_NONE else ("ok", "", [])

        with mock.patch.object(cp, "process", fake_process), contextlib.redirect_stderr(io.StringIO()):
            rc = cp.main(["census_profiles.py", "--repo-root", str(self.root), "--write"])
        self.assertEqual(rc, 1)
        self.assertEqual(census_path.read_bytes(), original)
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_skip_names_a_profile_the_caller_already_verified(self) -> None:
        _, _, calls = self.run_main("--check", "--skip", KEY_ALL)
        self.assertEqual(calls, [KEY_NONE])

    # -- the review's findings ------------------------------------------------------------

    def test_a_host_with_no_recorded_profile_is_not_checked_not_a_pass(self) -> None:
        # A prefix no fixture key can start with, whatever platform this runs on.
        with mock.patch.object(cp, "host_prefix", return_value="absent-cpu-"):
            rc, err, calls = self.run_main("--check", "--cached")
        self.assertEqual(rc, 3, err)
        self.assertEqual(calls, [])
        self.assertIn("NOT CHECKED here: the census records no profile for absent-cpu", err)
        self.assertNotIn("0 profile(s) current", err)

    def test_control_the_same_run_on_a_recorded_host_still_passes(self) -> None:
        rc, err, _ = self.run_main("--check", "--cached")
        self.assertEqual(rc, 0, err)
        self.assertIn("2 profile(s) current", err)

    def test_a_skipped_profile_is_never_cached_as_verified(self) -> None:
        self.run_main("--check", "--skip", KEY_ALL)
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_ALL], "the profile only the caller's build covered was never measured here")

    def test_an_unconfigurable_profile_is_cached_with_its_reason_and_retried_when_the_host_changes(self) -> None:
        results = {KEY_ALL: ("not-configurable", "no Skia library")}
        rc, _, calls = self.run_main("--check", "--cached", results=results)
        self.assertEqual((rc, calls), (3, [KEY_ALL, KEY_NONE]))
        rc, err, calls = self.run_main("--check", "--cached", results=results)
        self.assertEqual((rc, calls), (3, []), "a host that cannot configure it must not reconfigure every run")
        self.assertIn("no Skia library (cached)", err)
        # An SDK appearing or disappearing changes what the host can configure.
        import shutil
        shutil.rmtree(self.root / "external" / "vst3sdk")
        _, _, calls = self.run_main("--check", "--cached", results=results)
        self.assertEqual(calls, [KEY_ALL, KEY_NONE])

    def test_a_file_the_configure_read_invalidates_only_the_profile_that_read_it(self) -> None:
        data = self.root / "tools" / "data.json"
        data.parent.mkdir(exist_ok=True)
        data.write_text("{}", encoding="utf-8")
        inputs = {KEY_ALL: ["tools/data.json"], KEY_NONE: []}
        self.run_main("--check", inputs=inputs)
        _, _, calls = self.run_main("--check", "--cached", inputs=inputs)
        self.assertEqual(calls, [], "control: nothing changed")
        data.write_text('{"read": "by file(READ)"}', encoding="utf-8")
        _, _, calls = self.run_main("--check", "--cached", inputs=inputs)
        self.assertEqual(calls, [KEY_ALL])

    def test_the_cmake_and_compiler_versions_and_the_skia_libraries_are_part_of_the_key(self) -> None:
        base = cp.inputs_digest(self.root)
        with mock.patch.object(cp, "tool_version", side_effect=lambda *c: "9.9.9"):
            self.assertNotEqual(cp.inputs_digest(self.root), base)
        lib = self.root / "external" / "skia-build" / "out" / "libskia.a"
        lib.parent.mkdir(parents=True)
        lib.write_bytes(b"a")
        with_lib = cp.inputs_digest(self.root)
        self.assertNotEqual(with_lib, base)
        lib.write_bytes(b"ab")
        self.assertNotEqual(cp.inputs_digest(self.root), with_lib)

    def test_skia_cache_roots_and_windows_archives_are_part_of_the_key(self) -> None:
        cache = Path(self._tmp.name) / "skia-cache"
        with mock.patch.dict(os.environ, {"PULP_SKIA_CACHE": str(cache), "PULP_SKIA_CACHE_ROOT": ""}):
            base = cp.inputs_digest(self.root)
            lib = cache / "lib" / "skia.lib"
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"skia")
            self.assertNotEqual(cp.inputs_digest(self.root), base)
            lib.write_bytes(b"skia2")
            changed = cp.inputs_digest(self.root)
            self.assertNotEqual(changed, base)
            lib.unlink()
            self.assertNotEqual(cp.inputs_digest(self.root), changed)

    def test_cmake_input_paths_come_from_the_build_and_skip_the_build_tree(self) -> None:
        build = self.root / "build-x"
        build.mkdir(exist_ok=True)
        (self.root / "tools").mkdir(exist_ok=True)
        for name in ("a.json", "b.h.in"):
            (self.root / "tools" / name).write_text("", encoding="utf-8")
        listed = " ".join(f"{self.root}/{n}" for n in ("tools/x/../a.json", "tools/b.h.in", "build-x/gen.cmake"))
        (build / "build.ninja").write_text(f"build build.ninja: RERUN_CMAKE | {listed} || x\n", encoding="utf-8")
        self.assertEqual(cp.configure_input_paths(build, self.root), ["tools/a.json", "tools/b.h.in"])

    def gate(self, reasons: list[str], profile: str = KEY_ALL, rc: int = 0, listed: str = "CMakeLists.txt tools/a.json",
             extra: dict | None = None) -> tuple[list[str], str]:
        """The scripts `check_census` starts for these reasons, and what it prints."""
        build = self.root / "build-x"
        build.mkdir(exist_ok=True)
        (build / "build.ninja").write_text(
            f"build build.ninja: RERUN_CMAKE | {' '.join(f'{self.root}/{p}' for p in listed.split())} || x\n"
            if listed else "", encoding="utf-8")
        (self.root / cp.census.CENSUS_RELPATH).write_text(census(extra), encoding="utf-8")
        seen: list[str] = []

        def fake_run_tool(cmd: list[str], root: Path) -> tuple[int, str]:
            seen.append(Path(cmd[1]).name)
            return (rc if len(seen) == 1 else 0), f"consumption_census_verified=true targets=1 profile={profile}"

        out = io.StringIO()
        with mock.patch.object(gsi, "run_tool", fake_run_tool), clean_gate_env(), contextlib.redirect_stdout(out):
            self.assertEqual(gsi.check_census(self.root, build, "build-x", reasons), 0)
        return seen, out.getvalue()

    def test_a_change_no_configure_reads_measures_no_other_profile(self) -> None:
        seen, out = self.gate(["README.md", "tools/b.py"])
        self.assertEqual(seen, ["consumption_census.py"], "the local profile is still checked")
        self.assertIn("no other profile needs a configure", out)

    def test_control_a_change_that_can_move_a_profile_measures_them_all(self) -> None:
        both = ["consumption_census.py", "census_profiles.py"]
        for path in ("tools/a.json", "core/CMakeLists.txt", "cmake/x.cmake", "core/x.cmake.in", "core/include/b.hpp",
                     *gsi.CENSUS_INPUT_FILES):
            with self.subTest(path):
                self.assertEqual(self.gate(["README.md", path])[0], both)

    def test_a_file_cmake_names_measures_them_all_although_ninja_does_not_list_it(self) -> None:
        for name, text in {"core/read.cmake": 'file(READ "${DIR}/pins.json" p) # reads it\n',
                           "core/run.cmake": 'execute_process(\n  COMMAND py # notes.md (\n  "${DIR}/x)/run.py" -v)\n',
                           "core/two.cmake": 'set(F "a/same.txt")\n',
                           "core/escaped.cmake": 'add_test(NAME b COMMAND py \\" \\()\nfile(READ "${DIR}/after.json" p)\n',
                           "test/t.cmake": 'add_test(NAME a COMMAND py only_a_test.py)\n# notes.md\n'}.items():
            (self.root / name).parent.mkdir(exist_ok=True)
            (self.root / name).write_text(text, encoding="utf-8")
        for name in ("a/same.txt", "b/same.txt", "tools/only_a_test.py", "docs/notes.md", "tools/pins.json", "tools/run.py",
                     "tools/after.json"):
            (self.root / name).parent.mkdir(exist_ok=True)
            (self.root / name).write_text("", encoding="utf-8")
        sh(self.root, "git", "add", "-A")
        for path in ("tools/pins.json", "tools/run.py", "a/same.txt", "tools/after.json"):
            with self.subTest(path):
                self.assertEqual(self.gate([path])[0], ["consumption_census.py", "census_profiles.py"])
        for path in ("b/same.txt", "tools/only_a_test.py", "docs/notes.md"):
            with self.subTest(path):
                self.assertEqual(self.gate([path])[0], ["consumption_census.py"])

    def test_control_the_reads_ninja_leaves_out_of_this_checkout_are_named(self) -> None:
        # Traced on 2026-12-25; each read lacks CMAKE_CONFIGURE_DEPENDS.
        reads = ["pulp.lock", "tools/deps/shared-source-contract.txt", "tools/cmake/threejs-runtime-manifest.json",
                 "tools/scripts/release_product_matrix.json", "tools/ci/checkout_location_guard.py",
                 "tools/import-design/browser_capture/runtime_manifest.txt", "tools/scripts/fetch_skia_for_release.py",
                 "tools/toolchain/check_env.py", "tools/cmake/scripts/icu_data_subset.py"]
        self.assertEqual(gsi.named_by_cmake(HERE.parents[1], [*reads, "docs/guides/test-lanes.md"]), reads)

    def test_control_a_build_that_proves_nothing_measures_them_all(self) -> None:
        both = ["consumption_census.py", "census_profiles.py"]
        for name, args in {"a build with fewer features": {"profile": KEY_NONE},
                           "a profile that is not recorded": {"profile": f"{HOST}-other"},
                           "a skipped local check": {"rc": 77},
                           "no list of files": {"listed": ""},
                           "a list that is cut short": {"listed": "tools/a.json"},
                           "a profile with a feature this build lacks":
                               {"extra": {f"{HOST}-js+skia": {"features": features("OFF", gpu="ON")}}}}.items():
            with self.subTest(name):
                self.assertEqual(self.gate(["README.md"], **args)[0], both)

    def test_the_configure_never_takes_the_checkouts_index_lock(self) -> None:
        record = Path(self._tmp.name) / "source-arg"
        self.configure(cp.Spec(KEY_NONE, features("OFF")), features("OFF"))
        self.assertEqual((Path(str(record) + ".locks")).read_text(encoding="utf-8").strip(), "0")

    def test_overlays_a_killed_run_left_behind_are_swept_and_live_ones_are_not(self) -> None:
        old = self.root / "build-census-src.dead"
        live = self.root / "build-census-src.live"
        for d in (old, live):
            d.mkdir()
            (d / "core").symlink_to(self.root / "core")
        os.utime(old, (1_000_000_000, 1_000_000_000))  # 2001: older than any threshold
        self.assertEqual(cp.sweep_overlays(self.root), ["build-census-src.dead"])
        self.assertFalse(old.exists())
        self.assertTrue(live.exists())
        self.assertTrue((self.root / "core").is_dir(), "a symlink inside an overlay must never be followed")

    def test_overlay_owned_by_a_live_process_is_not_swept(self) -> None:
        live = self.root / "build-census-src.live-owner"
        live.mkdir()
        (live / ".census-owner").write_text(str(os.getpid()), encoding="ascii")
        os.utime(live, (1_000_000_000, 1_000_000_000))
        self.assertEqual(cp.sweep_overlays(self.root), [])
        self.assertTrue(live.exists())

    def test_the_census_profiles_script_itself_is_a_reason_to_run_the_check(self) -> None:
        reasons = gsi.census_reasons(self.root, "HEAD", {"tools/scripts/census_profiles.py"})
        self.assertIn("tools/scripts/census_profiles.py", reasons)

    def test_without_dependency_coverage_every_changed_file_is_a_reason(self) -> None:
        # A fresh checkout: no result cache and no coverage record.
        reasons = gsi.census_reasons(self.root, "HEAD", {"tools/data.json", "README.md", "core/src/a.cpp"})
        self.assertEqual(reasons, ["README.md", "tools/data.json"],
                         "every file but a compiled source, whose content no configure reads")

    def test_coverage_kept_across_a_write_still_dispatches_a_dependency(self) -> None:
        inputs = {KEY_ALL: ["tools/data.json"], KEY_NONE: []}
        self.run_main("--check", inputs=inputs)
        self.run_main("--write", inputs=inputs)  # clears the result cache
        self.assertFalse(json.loads((self.root / ".git" / cp.CACHE_NAME).read_text(encoding="utf-8")))
        reasons = gsi.census_reasons(self.root, "HEAD", {"tools/data.json", "README.md"})
        self.assertIn("tools/data.json", reasons)
        self.assertNotIn("README.md", reasons, "complete coverage keeps the set narrow after a write")

    def test_the_gate_entry_point_runs_the_census_for_an_uncovered_dependency(self) -> None:
        git = ("git", "-c", "user.email=t@t", "-c", "user.name=t")
        sh(self.root, *git, "commit", "-qm", "base")
        base = sh(self.root, "git", "rev-parse", "HEAD").strip()
        data = self.root / "tools" / "data.json"
        data.parent.mkdir(exist_ok=True)
        data.write_text("{}", encoding="utf-8")
        sh(self.root, "git", "add", "tools/data.json")
        sh(self.root, *git, "commit", "-qm", "data")
        out = io.StringIO()
        with mock.patch.object(gsi.sti, "touch_reasons", lambda root, base: []), \
                mock.patch.object(gsi, "families_surface", lambda paths: []), \
                mock.patch.object(gsi.sst, "choose_build_dir", lambda root, env: (None, "none")), \
                mock.patch.dict(os.environ, {"PULP_GATES_NO_CONFIGURE": "1"}), \
                contextlib.redirect_stdout(out):
            gsi.main(["gates_script_inputs.py", "--base", base, "--repo-root", str(self.root)])
        self.assertIn("consumption census: the diff can drift", out.getvalue())
        self.assertIn("tools/data.json", out.getvalue())

    def test_a_cached_configure_dependency_is_a_reason_to_run_the_check(self) -> None:
        cache = self.root / ".git" / cp.CACHE_NAME
        cache.write_text(json.dumps({"profile": {"inputs": ["tools/data.json"]}}), encoding="utf-8")
        self.assertIn("tools/data.json", gsi.census_reasons(self.root, "HEAD", {"tools/data.json"}))

    def test_a_schema_change_moves_the_key_and_invalidates_cached_profiles(self) -> None:
        schema = self.root / "docs/status/consumption-profiles.schema.json"
        absent = cp.inputs_digest(self.root)
        schema.write_text('{"type": "object"}\n', encoding="utf-8")
        present = cp.inputs_digest(self.root)
        self.assertNotEqual(present, absent, "adding the schema moves the key")
        self.assertEqual(self.run_main("--check")[0], 0)
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [], "control: an unchanged schema keeps the cache")
        schema.write_text('{"type": "object", "required": ["profiles"]}\n', encoding="utf-8")
        self.assertNotEqual(cp.inputs_digest(self.root), present)
        _, _, calls = self.run_main("--check", "--cached")
        self.assertEqual(calls, [KEY_ALL, KEY_NONE], "a schema edit must remeasure every profile")

    def test_every_public_header_suffix_moves_the_key_when_added_or_deleted(self) -> None:
        for suffix in (".h", ".hh", ".hpp", ".inc"):
            with self.subTest(suffix=suffix):
                base = cp.inputs_digest(self.root)
                header = self.root / f"core/include/added{suffix}"
                header.write_text("", encoding="utf-8")
                sh(self.root, "git", "add", header.relative_to(self.root).as_posix())
                self.assertNotEqual(cp.inputs_digest(self.root), base, f"adding a {suffix} header")
                sh(self.root, "git", "rm", "-q", "-f", header.relative_to(self.root).as_posix())
                self.assertEqual(cp.inputs_digest(self.root), base, f"deleting the {suffix} header again")
        # Control: a tracked file that is not a header leaves the key alone.
        base = cp.inputs_digest(self.root)
        (self.root / "core/include/notes.txt").write_text("", encoding="utf-8")
        sh(self.root, "git", "add", "core/include/notes.txt")
        self.assertEqual(cp.inputs_digest(self.root), base)


class CensusInputAgreementTests(unittest.TestCase):
    """Every input the cache key reads is a reason for the gate to run the census.

    The two lists are kept in two scripts; if they part, a change can move a
    cached profile's key (or the measurement) while the gate never runs it.
    """

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name).resolve()
        (self.root / "core/include").mkdir(parents=True)
        (self.root / "core/include/existing.hpp").write_text("", encoding="utf-8")
        (self.root / "README.md").write_text("x\n", encoding="utf-8")
        sh(self.root, "git", "init", "-q", "-b", "main")
        sh(self.root, "git", "-c", "user.email=t@example.com", "-c", "user.name=t", "add", "-A")
        sh(self.root, "git", "-c", "user.email=t@example.com", "-c", "user.name=t", "commit", "-q", "-m", "base")

    def test_the_suffix_sets_agree(self) -> None:
        self.assertEqual(cp.HEADER_SUFFIXES, gsi.HEADER_SUFFIXES)
        self.assertEqual(cp.CMAKE_SUFFIXES, gsi.CENSUS_CMAKE_SUFFIXES)

    def test_each_file_the_key_reads_is_a_reason(self) -> None:
        for rel in [p.as_posix() for p in cp.DIGEST_FILES] + [gsi.CENSUS_FILE]:
            with self.subTest(path=rel):
                self.assertEqual(gsi.census_reasons(self.root, "main", {rel}), [rel])

    def test_a_schema_only_change_is_a_reason(self) -> None:
        schema = "docs/status/consumption-profiles.schema.json"
        self.assertEqual(gsi.census_reasons(self.root, "main", {schema}), [schema])

    def test_each_cmake_suffix_is_a_reason(self) -> None:
        for rel in ("core/CMakeLists.txt", "tools/cmake/X.cmake", "tools/cmake/PulpConfig.cmake.in"):
            with self.subTest(path=rel):
                self.assertEqual(gsi.census_reasons(self.root, "main", {rel}), [rel])

    def test_each_header_suffix_added_under_an_include_root_is_a_reason(self) -> None:
        for suffix in cp.HEADER_SUFFIXES:
            with self.subTest(suffix=suffix):
                rel = f"core/include/added{suffix}"
                (self.root / rel).write_text("", encoding="utf-8")
                sh(self.root, "git", "add", rel)
                self.assertIn(rel, gsi.census_reasons(self.root, "main", set()))
                sh(self.root, "git", "rm", "-q", "-f", rel)

    def test_control_a_source_file_is_not_a_reason(self) -> None:
        # With every profile's configure dependencies known, a file none of them reads is
        # not a reason. (Without that record every non-source file is; see above.)
        with mock.patch.object(gsi, "census_dependency_coverage", lambda root: (set(), True)):
            self.assertEqual(gsi.census_reasons(self.root, "main", {"core/src/a.cpp", "README.md"}), [])


@contextlib.contextmanager
def clean_gate_env(env: dict | None = None):
    """The gate's opt-out variables cleared, then only ``env`` set: a test must not
    inherit an opt-out from the shell that runs it."""
    with mock.patch.dict(os.environ):
        for name in ("PULP_GATES_NO_CONFIGURE", "PULP_GATES_CENSUS_LOCAL_ONLY"):
            os.environ.pop(name, None)
        os.environ.update(env or {})
        yield


class GatesIntegrationTests(unittest.TestCase):
    def check(self, rc: int, out: str = "", key: str | None = "k", env: dict | None = None,
              missing_script: bool = False) -> tuple[int, str, list]:
        seen: list = []

        def fake_run_tool(cmd: list[str], root: Path) -> tuple[int, str]:
            seen.append(cmd)
            return rc, out

        err = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools/scripts").mkdir(parents=True)
            if not missing_script:
                (root / "tools/scripts/census_profiles.py").write_text("", encoding="utf-8")
            with mock.patch.object(gsi, "run_tool", fake_run_tool), clean_gate_env(env), \
                    contextlib.redirect_stdout(err):
                result = gsi.check_other_profiles(root, key)
        return result, err.getvalue(), seen

    def test_a_busy_host_stays_red_and_asks_for_no_regeneration(self) -> None:
        self.assertEqual(gsi.CENSUS_PROFILES_BUSY, cp.EXIT_HOST_BUSY)
        result, err, _ = self.check(cp.EXIT_HOST_BUSY)
        self.assertEqual(result, 1)
        self.assertIn("NOT MEASURED", err)
        for wrong in ("DRIFT", "--write", "failure of the check itself"):
            self.assertNotIn(wrong, err)

    def test_a_missing_checker_fails_the_gate(self) -> None:
        result, err, seen = self.check(0, missing_script=True)
        self.assertEqual((result, seen), (1, []))
        self.assertIn("census_profiles.py is missing", err)

    def test_control_a_missing_checker_is_fine_when_the_siblings_were_opted_out(self) -> None:
        for env in ({"PULP_GATES_CENSUS_LOCAL_ONLY": "1"}, {"PULP_GATES_NO_CONFIGURE": "1"}):
            with self.subTest(env=env):
                result, err, _ = self.check(0, env=env, missing_script=True)
                self.assertEqual(result, 0)
                self.assertIn("NOT CHECKED locally", err)

    def test_a_skipped_local_check_never_passes_its_marker_as_a_skip(self) -> None:
        seen: list = []
        replies = iter([(77, "consumption_census_verified=true targets=1 profile=k"), (0, "current")])

        def fake_run_tool(cmd: list[str], root: Path) -> tuple[int, str]:
            seen.append(cmd)
            return next(replies)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools/scripts").mkdir(parents=True)
            for name in ("consumption_census.py", "census_profiles.py"):
                (root / "tools/scripts" / name).write_text("", encoding="utf-8")
            with mock.patch.object(gsi, "run_tool", fake_run_tool), clean_gate_env(), \
                    contextlib.redirect_stdout(io.StringIO()):
                gsi.check_census(root, root / "build", "build")
        self.assertEqual(len(seen), 2)
        self.assertNotIn("--skip", seen[1])

    def test_control_a_passing_local_check_passes_its_profile_as_a_skip(self) -> None:
        seen: list = []
        replies = iter([(0, "consumption_census_verified=true targets=1 profile=k"), (0, "current")])

        def fake_run_tool(cmd: list[str], root: Path) -> tuple[int, str]:
            seen.append(cmd)
            return next(replies)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools/scripts").mkdir(parents=True)
            for name in ("consumption_census.py", "census_profiles.py"):
                (root / "tools/scripts" / name).write_text("", encoding="utf-8")
            with mock.patch.object(gsi, "run_tool", fake_run_tool), clean_gate_env(), \
                    contextlib.redirect_stdout(io.StringIO()):
                gsi.check_census(root, root / "build", "build")
        self.assertEqual(seen[1][-2:], ["--skip", "k"])

    def test_stale_sibling_fails_the_gate_with_the_write_command(self) -> None:
        result, err, seen = self.check(1, "drift darwin-x")
        self.assertEqual(result, 1)
        self.assertIn("census_profiles.py --write", err)
        self.assertIn("--skip", seen[0])
        self.assertIn("k", seen[0])

    def test_control_current_siblings_pass_silently(self) -> None:
        result, err, _ = self.check(0, "census_profiles: 2 profile(s) current")
        self.assertEqual(result, 0)
        self.assertNotIn("DRIFT", err)

    def test_unconfigurable_sibling_is_listed_not_checked(self) -> None:
        result, err, _ = self.check(3, "NOT CHECKED here: x")
        self.assertEqual(result, 0)
        self.assertIn("NOT CHECKED locally: consumption-census-drift (other profiles", err)

    def run_check_census(self, local_rc: int, local_out: str, other_rc: int, other_out: str = "") -> tuple[int, str]:
        replies = iter([(local_rc, local_out), (other_rc, other_out)])
        err = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools/scripts").mkdir(parents=True)
            for name in ("consumption_census.py", "census_profiles.py"):
                (root / "tools/scripts" / name).write_text("", encoding="utf-8")
            with mock.patch.object(gsi, "run_tool", lambda cmd, r: next(replies)), clean_gate_env(), \
                    contextlib.redirect_stdout(err):
                result = gsi.check_census(root, root / "build", "build")
        return result, err.getvalue()

    def test_a_host_the_census_does_not_record_prints_not_checked_on_the_77_path(self) -> None:
        result, out = self.run_check_census(77, "consumption_census_skipped reason=profile-not-recorded host=linux-x",
                                            3, "census_profiles: NOT CHECKED here: the census records no profile")
        self.assertEqual(result, 0)
        self.assertIn("NOT CHECKED locally: consumption-census-drift", out)

    def test_a_local_77_stays_visible_when_siblings_are_current(self) -> None:
        result, out = self.run_check_census(77, "consumption_census_skipped reason=profile-not-recorded",
                                            0, "census_profiles: 1 profile(s) current")
        self.assertEqual(result, 0)
        self.assertIn("NOT CHECKED locally: consumption-census-drift", out)

    def test_an_unexpected_local_status_fails_without_running_siblings(self) -> None:
        result, out = self.run_check_census(2, "internal error", 0, "current")
        self.assertEqual(result, 1)
        self.assertIn("ended with status 2", out)
        self.assertNotIn("current", out)

    def test_control_when_the_local_check_passes_and_the_siblings_pass_nothing_is_listed(self) -> None:
        result, out = self.run_check_census(0, "consumption_census_verified=true targets=1 profile=k", 0,
                                            "census_profiles: 1 profile(s) current")
        self.assertEqual(result, 0)
        self.assertNotIn("NOT CHECKED", out)

    def test_only_the_documented_statuses_are_verdicts_everything_else_fails_the_gate(self) -> None:
        # 2 is census_profiles' internal error; negative is a signal; 126/127 an interpreter that did not run.
        for rc in (2, -9, -15, 126, 127, 5, 77):
            with self.subTest(rc=rc):
                result, err, _ = self.check(rc, "boom")
                self.assertEqual(result, 1, f"status {rc} must fail the gate")
                self.assertIn(f"ended with status {rc}", err)
                self.assertNotIn("NOT CHECKED", err)

    def test_control_the_three_verdicts_keep_their_meaning(self) -> None:
        self.assertEqual(self.check(0, "current")[0], 0)
        self.assertEqual(self.check(1, "drift")[0], 1)
        result, err, _ = self.check(3, "NOT CHECKED here")
        self.assertEqual(result, 0)
        self.assertIn("NOT CHECKED locally", err)

    def test_no_configure_opt_out_never_measures_siblings(self) -> None:
        result, err, seen = self.check(0, env={"PULP_GATES_NO_CONFIGURE": "1"})
        self.assertEqual((result, seen), (0, []), "the sibling lane configures a tree per profile")
        self.assertIn("NOT CHECKED locally: consumption-census-drift (other profiles: PULP_GATES_NO_CONFIGURE=1", err)

    def test_no_configure_with_a_usable_build_runs_only_the_local_census(self) -> None:
        # A usable build lets the local check run under the opt-out; the siblings still may not.
        seen: list = []

        def fake_run_tool(cmd: list[str], root: Path) -> tuple[int, str]:
            seen.append(cmd)
            return 0, "consumption_census_verified=true targets=1 profile=k"

        err = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools/scripts").mkdir(parents=True)
            for name in ("consumption_census.py", "census_profiles.py"):
                (root / "tools/scripts" / name).write_text("", encoding="utf-8")
            with mock.patch.object(gsi, "run_tool", fake_run_tool), \
                    clean_gate_env({"PULP_GATES_NO_CONFIGURE": "1"}), contextlib.redirect_stdout(err):
                result = gsi.check_census(root, root / "build", "build")
        self.assertEqual(result, 0)
        self.assertEqual(len(seen), 1, "only the local census runs")
        self.assertIn("consumption_census.py", seen[0][1])
        self.assertIn("other profiles: PULP_GATES_NO_CONFIGURE=1", err.getvalue())

    def test_local_only_opt_out_is_listed_not_checked(self) -> None:
        result, err, seen = self.check(0, env={"PULP_GATES_CENSUS_LOCAL_ONLY": "1"})
        self.assertEqual((result, seen), (0, []))
        self.assertIn("NOT CHECKED locally", err)


if __name__ == "__main__":
    unittest.main()
