#!/usr/bin/env python3
"""Behaviour tests for tools/ci/vellum_product_smoke.py.

These import and execute the manual smoke driver, so they run as their own
process in workflow-lint.yml. The required structural suite
(test_workflow_lint.py) deliberately never imports this driver: a change that
only touches the driver must not be able to end the lint process before its
assertions run.

Run:
    python3 tools/scripts/test_vellum_product_smoke.py
"""

from __future__ import annotations

import contextlib
import copy
import io
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

import yaml

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools/ci"))
import vellum_product_smoke as product_smoke  # noqa: E402


class VellumProductSmokeTests(unittest.TestCase):
    NATIVE_RUNNERS = {
        "darwin-arm64": {"runner": "macos-14"},
        "windows-x64": {"runner": "windows-latest", "vs-arch": "x64"},
        "windows-arm64": {"runner": "windows-11-arm", "vs-arch": "ARM64"},
        "linux-x64": {"runner": "ubuntu-24.04"},
        "linux-arm64": {"runner": "ubuntu-24.04-arm"},
    }

    @staticmethod
    def select_platform(platform: str | None, lock: dict | None) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        """Run select-platform from a copy whose pulp.lock is `lock` (None: the real lock)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "tools/ci/vellum_product_smoke.py"
            script.parent.mkdir(parents=True)
            shutil.copyfile(REPO_ROOT / "tools/ci/vellum_product_smoke.py", script)
            if lock is None:
                shutil.copyfile(REPO_ROOT / "pulp.lock", root / "pulp.lock")
            else:
                (root / "pulp.lock").write_text(json.dumps(lock), encoding="utf-8")
            output = root / "output"
            output.touch()
            env = dict(os.environ, GITHUB_OUTPUT=str(output))
            env.pop("PLATFORM", None)
            if platform is not None:
                env["PLATFORM"] = platform
            result = subprocess.run([sys.executable, script, "select-platform"],
                                    env=env, capture_output=True, encoding="utf-8")
            return result, output.read_text(encoding="utf-8").splitlines()

    def test_pinned_sdk_platforms_reads_v1_and_v2_pins(self) -> None:
        current = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        if current["schema"] == "pulp.lock.v1":
            (platform,) = product_smoke.pinned_sdk_platforms(current)
            self.assertTrue(current["vellum"]["sdk_url"].endswith(f"-{platform}.tar.gz"))
        v1 = {"vellum": {"tag": "v1.2.3",
                         "sdk_url": "https://example.test/vellum-sdk-1.2.3-darwin-arm64.tar.gz"}}
        self.assertEqual(product_smoke.pinned_sdk_platforms(v1), {"darwin-arm64"})
        for url in ("https://example.test/vellum-sdk-9.9.9-linux-x64.tar.gz",
                    "https://example.test/vellum-sdk-1.2.3-.tar.gz",
                    "https://example.test/vellum-sdk-1.2.3-linux-x64.zip", ""):
            with self.subTest(url=url):
                lock = {"vellum": {"tag": "v1.2.3", "sdk_url": url}}
                self.assertEqual(product_smoke.pinned_sdk_platforms(lock), frozenset())
        per_platform = {
            "schema": "pulp.lock.v2",
            "vellum": {"sdk": {"linux-x64": {"url": "u"}}},
        }
        self.assertEqual(product_smoke.pinned_sdk_platforms(per_platform), {"linux-x64"})

    def test_dispatch_refuses_unpinned_platforms_before_a_native_runner(self) -> None:
        current = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        pinned = product_smoke.pinned_sdk_platforms(current)
        for platform in self.NATIVE_RUNNERS:
            with self.subTest(platform=platform):
                result, emitted = self.select_platform(platform, None)
                if platform in pinned:
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"{platform}: configure blocked.", result.stderr)
                    self.assertEqual(emitted, [])

    def test_workflow_choices_offer_every_native_platform_and_the_selector_gates_them(self) -> None:
        workflow = yaml.load(
            (REPO_ROOT / ".github/workflows/vellum-product-smoke.yml").read_text(encoding="utf-8"),
            Loader=yaml.BaseLoader,
        )
        choices = workflow["on"]["workflow_dispatch"]["inputs"]["platform"]["options"]
        # A platform without a pulp.lock pin is only reachable with a Vellum run
        # (test_dispatch_refuses_unpinned_platforms_before_a_native_runner).
        self.assertEqual(choices, list(product_smoke.NATIVE_RUNNERS))

    def test_windows_configures_take_the_visual_studio_the_image_has(self) -> None:
        # The hosted images moved to Visual Studio 2026 and a fixed 2022 generator found nothing there.
        workflow = yaml.load(
            (REPO_ROOT / ".github/workflows/vellum-product-smoke.yml").read_text(encoding="utf-8"),
            Loader=yaml.BaseLoader,
        )
        configures = [step["run"] for job in workflow["jobs"].values() for step in job["steps"]
                      if "VS_ARCH" in step.get("env", {})]
        self.assertEqual(len(configures), 2)
        for run in configures:
            self.assertIn('generator=(-A "$VS_ARCH")', run)
            self.assertNotIn("Visual Studio", run)

    def test_dispatch_resolves_one_native_hosted_leg(self) -> None:
        expected = self.NATIVE_RUNNERS
        def lock_for(platform: str | None) -> dict:
            pinned = platform if platform in expected else "linux-x64"
            return {"schema": "pulp.lock.v1", "vellum": {
                "tag": "v1.2.3",
                "sdk_url": f"https://example.test/vellum-sdk-1.2.3-{pinned}.tar.gz"}}
        for platform in (*expected, None, "", "all", "macos-arm64", "WINDOWS-X64",
                         "linux-x64 ", "linux-x64\nwindows-x64"):
            with self.subTest(platform=platform):
                result, emitted = self.select_platform(platform, lock_for(platform))
                if platform in expected:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(len(emitted), 4, emitted)
                    self.assertEqual(emitted[1], "mode=pinned")
                    self.assertEqual(emitted[2:], ["vellum_run_id=", "vellum_artifact="])
                    key, matrix = emitted[0].split("=", 1)
                    self.assertEqual(key, "matrix")
                    self.assertEqual(json.loads(matrix), {
                        "include": [{"platform": platform, **expected[platform]}],
                    })
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("Unsupported or missing smoke platform", result.stderr)
                    self.assertEqual(emitted, [])

    def test_sdk_preflight_validates_lock_before_dependency_setup(self) -> None:
        current = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for script in ("tools/deps/pulp_lock.py", "tools/ci/vellum_product_smoke.py"):
                destination = root / script
                destination.parent.mkdir(parents=True)
                shutil.copyfile(REPO_ROOT / script, destination)
            lock_file = root / "pulp.lock"

            def run_preflight(platform: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(
                    [sys.executable, root / "tools/ci/vellum_product_smoke.py", "preflight", platform],
                    cwd=root,
                    capture_output=True, encoding="utf-8",
                )

            for entry in (True, "placeholder", {"url": "https://example.test/linux.tar.gz"},
                          {"unrelated": "value"}):
                with self.subTest(entry=entry):
                    lock = copy.deepcopy(current)
                    lock["vellum"].setdefault("sdk", {})["linux-x64"] = entry
                    lock_file.write_text(json.dumps(lock), encoding="utf-8")
                    result = run_preflight("linux-x64")
                    self.assertEqual(result.returncode, 1, result)
                    self.assertIn("pulp.lock: ", result.stdout)
                    self.assertNotIn("pulp.lock: valid", result.stdout)
                    self.assertNotIn("configure blocked", result.stderr)

            for platform in product_smoke.PLATFORMS:
                with self.subTest(platform=platform):
                    lock = copy.deepcopy(current)
                    if platform not in product_smoke.pinned_sdk_platforms(current):
                        lock["vellum"].get("sdk", {}).pop(platform, None)
                    lock_file.write_text(json.dumps(lock), encoding="utf-8")
                    result = run_preflight(platform)
                    if platform in product_smoke.pinned_sdk_platforms(current):
                        self.assertEqual(result.returncode, 0, result)
                        self.assertIn("pulp.lock: valid", result.stdout)
                    else:
                        self.assertEqual(result.returncode, 1, result)
                        self.assertIn("pulp.lock: valid", result.stdout)
                        self.assertIn(f"{platform}: configure blocked.", result.stderr)

            platform = "linux-x64"
            if current["schema"] == "pulp.lock.v1":
                shutil.copyfile(REPO_ROOT / "pulp.lock", lock_file)
                # V1 cannot express a Linux SDK pin. Stub the SDK check after the real validator.
                with (mock.patch.object(product_smoke, "ROOT", root),
                      mock.patch.object(product_smoke, "require_sdk") as require_sdk,
                      mock.patch.object(sys, "argv", ["vellum_product_smoke.py", "preflight", platform])):
                    self.assertEqual(product_smoke.main(), 0)
                    require_sdk.assert_called_once_with(current, platform)
            else:
                self.assertEqual(current["schema"], "pulp.lock.v2")
                lock = copy.deepcopy(current)
                sdk = lock["vellum"]["sdk"]
                sdk[platform] = {**sdk["darwin-arm64"],
                                 "url": f"https://example.test/vellum-sdk-{platform}.tar.gz"}
                lock_file.write_text(json.dumps(lock), encoding="utf-8")

                result = run_preflight(platform)
                self.assertEqual(result.returncode, 0, result)
                self.assertIn("pulp.lock: valid", result.stdout)

    def setUp(self) -> None:
        self.metrics = {
            "schema": "pulp.audio.summarize.v1", "sample_rate": 48000,
            "frames": product_smoke.FRAMES, "num_channels": 2,
            "channels": [dict(peak=0.2, nan_samples=0, inf_samples=0) for _ in range(2)],
        }
        self.probe = {
            "schema": "pulp.gpu-probe-result.v1",
            "recipe_id": product_smoke.STFT_RECIPE,
            "verdict": "pass",
            "adapter": {"class": "hardware", "status": "authentic", "name": "A test GPU"},
            "numeric_sample_count": 1024,
            "passes": [
                dict(sequence=0, name="prepare", verdict="pass", work_completed=True,
                     code="stft_hardware_adapter_prepared"),
                dict(sequence=1, name="forward", verdict="pass", work_completed=True,
                     code="stft_forward_completed"),
                dict(sequence=2, name="magnitude", verdict="pass", work_completed=True,
                     code="stft_magnitude_finite_nonzero"),
                dict(sequence=3, name="oracle", verdict="pass", work_completed=True,
                     code="cpu_fft_oracle_match", expected=0.0, observed=0.001,
                     absolute_error=0.001),
            ],
        }

    def test_audio_requires_finite_nonsilent_stereo_and_a_silent_control(self) -> None:
        product_smoke.check_audio(self.metrics, with_note=True)
        for field, invalid in (("peak", 0), ("peak", float("nan")), ("peak", float("inf")),
                               ("nan_samples", 1), ("inf_samples", 1)):
            with self.subTest(field=field, invalid=invalid):
                metrics = copy.deepcopy(self.metrics)
                # Both output channels must satisfy the audio contract.
                metrics["channels"][1][field] = invalid
                with self.assertRaises(ValueError):
                    product_smoke.check_audio(metrics, with_note=True)
        with self.assertRaisesRegex(ValueError, "without a MIDI note"):
            product_smoke.check_audio(self.metrics, with_note=False)
        for channel in self.metrics["channels"]:
            channel["peak"] = 0
        product_smoke.check_audio(self.metrics, with_note=False)

    def test_editor_pixel_judge_rejects_a_blank_frame(self) -> None:
        def chunk(kind: bytes, data: bytes) -> bytes:
            return (struct.pack(">I", len(data)) + kind + data +
                    struct.pack(">I", zlib.crc32(kind + data)))

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "editor.png"
            for blank in (False, True):
                rows = b"".join(
                    b"\0" + b"".join(bytes((0 if blank else col * 16, 0, 0)) for col in range(16))
                    for _ in range(16)
                )
                path.write_bytes(
                    b"\x89PNG\r\n\x1a\n" +
                    chunk(b"IHDR", struct.pack(">IIBBBBB", 16, 16, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
                )
                result = subprocess.run(
                    [sys.executable, product_smoke.PNG_JUDGE, path], capture_output=True
                )
                self.assertEqual(result.returncode, int(blank), result.stderr.decode())

    @staticmethod
    def float_wav(left: float, right: float, *, frames: int = 24000,
                  channels: int = 2, format_tag: int = 3) -> bytes:
        # The CLAP probe writes Float32 with the canonical mono/stereo header.
        fmt = struct.pack("<HHIIHH", format_tag, channels, 48000, 48000 * channels * 4,
                          channels * 4, 32)
        samples = struct.pack("<" + "f" * channels, *(left, right)[:channels]) * frames
        body = b"WAVE" + b"".join(
            kind + struct.pack("<I", len(data)) + data
            for kind, data in ((b"fmt ", fmt), (b"data", samples))
        )
        return b"RIFF" + struct.pack("<I", len(body)) + body

    def test_product_checks_the_rendered_wav_independently_of_metrics(self) -> None:
        tone, silence = self.float_wav(0.2, -0.2), self.float_wav(0, 0)
        controls = (
            ("truncated data", tone[:-4], silence),
            ("trailing data", tone + bytes(1), silence),
            ("wrong RIFF extent", tone[:4] + struct.pack("<I", len(tone)) + tone[8:], silence),
            ("wrong data extent", tone[:40] + struct.pack("<I", 192008) + tone[44:], silence),
            ("integer format tag", self.float_wav(0.2, -0.2, format_tag=1), silence),
            ("invalid WAV", b"audio", silence),
            ("wrong frame count", self.float_wav(0.2, -0.2, frames=23999), silence),
            ("wrong channel count", self.float_wav(0.2, 0, channels=1), silence),
            ("nonfinite sample", self.float_wav(0.2, float("nan")), silence),
            ("silent note channel", self.float_wav(0.2, 0), silence),
            ("no-note signal", tone, self.float_wav(0, -0.2)),
        )
        quiet_metrics = copy.deepcopy(self.metrics)
        for channel in quiet_metrics["channels"]:
            channel["peak"] = 0
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            (evidence / "note.json").write_text(json.dumps(self.metrics), encoding="utf-8")
            (evidence / "no-note.json").write_text(json.dumps(quiet_metrics), encoding="utf-8")
            with (mock.patch.object(product_smoke, "target_paths", return_value=(evidence,) * 4),
                  mock.patch.object(product_smoke.subprocess, "run"),
                  mock.patch.object(product_smoke, "summary")):
                (evidence / "note.wav").write_bytes(tone)
                (evidence / "no-note.wav").write_bytes(silence)
                product_smoke.check_product(evidence, evidence)
                for label, note_wav, no_note_wav in controls:
                    with self.subTest(defect=label):
                        (evidence / "note.wav").write_bytes(note_wav)
                        (evidence / "no-note.wav").write_bytes(no_note_wav)
                        with self.assertRaisesRegex(ValueError, r"\.wav:"):
                            product_smoke.check_product(evidence, evidence)

    def test_editor_child_omits_ci_without_mutating_other_environments(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            clap, editor, render, cli = (evidence / name for name in
                                         ("PulpTone.clap", "editor", "render", "pulp-cli"))
            (evidence / "note.wav").write_bytes(self.float_wav(0.2, -0.2))
            (evidence / "no-note.wav").write_bytes(self.float_wav(0, 0))
            child_env = {"PATH": "fixture-path", "DISPLAY": ":42"}
            with (mock.patch.dict(product_smoke.os.environ, {**child_env, "CI": "true"},
                                  clear=True),
                  mock.patch.object(product_smoke, "target_paths",
                                    return_value=(clap, editor, render, cli)),
                  mock.patch.object(product_smoke, "load_json"),
                  mock.patch.object(product_smoke, "check_audio"),
                  mock.patch.object(product_smoke, "summary"),
                  mock.patch.object(product_smoke.subprocess, "run") as run):
                product_smoke.check_product(evidence, evidence)
                audio_note, audio_no_note, capture, judge = run.call_args_list
                self.assertIn(editor, capture.args[0])
                self.assertEqual(capture.kwargs["env"], child_env)
                self.assertEqual(product_smoke.os.environ["CI"], "true")
                for child in (audio_note, audio_no_note, judge):
                    self.assertNotIn("env", child.kwargs)

    def test_smoke_targets_are_guarded_by_a_default_off_option(self) -> None:
        cmake = (REPO_ROOT / "examples/pulp-tone/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cmake, r'option\(PULP_BUILD_VELLUM_PRODUCT_SMOKE\s+"[^"]+"\s+OFF\)')
        scope = cmake.split("if(PULP_BUILD_VELLUM_PRODUCT_SMOKE)\n", 1)[1]
        scope, validations = scope.split("# ── Validation Tests", 1)
        self.assertIn('APPLE', scope)
        for text in ("TARGET PulpTone_CLAP", "TARGET pulp-cli", "pulp-tone-smoke-",
                     "pulp-tone-clap-render-probe", "pulp-tone-editor-probe"):
            self.assertIn(text, scope)
            self.assertNotIn(text, validations)

    def software_probe(self, name: str) -> dict:
        probe = copy.deepcopy(self.probe)
        probe.update(verdict="unverified", adapter=dict(status="authentic", name=name,
                                                       **{"class": "software"}))
        probe["passes"][0].update(verdict="unverified", code="stft_adapter_unverified")
        return probe

    def test_hardware_probe_passes_and_software_numerics_are_unmeasured(self) -> None:
        self.assertIn("4/4", product_smoke.check_gpu_probe(self.probe, 0))
        for name in ("Microsoft WARP", "llvmpipe (LLVM 18)"):
            with self.subTest(name=name):
                result = product_smoke.check_gpu_probe(self.software_probe(name), 2)
                self.assertIn("SKIP (UNMEASURED)", result)

    def test_stft_receipts_enforce_the_recipe_oracle_tolerance(self) -> None:
        rounded_max = 0.030000001192092896
        receipt_max = 0.030000002
        maximum_failure = "STFT receipt maximum .*recipe tolerance"
        for receipt, returncode, verdict in (
            (self.probe, 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            for bins, aggregate, failure in (
                ([(2.0, 2.8e-6)], 2.8e-6, None),
                ([(2.0, 0.03)], 0.03, None),
                # The rounded bin can exceed the tolerance at the stored expected 2.0.
                ([(2.0, rounded_max)], 0.0300000011, None),
                ([(2.0, rounded_max)], receipt_max, maximum_failure),
                # Only the bin with expected 3.0 can admit the original maximum.
                ([(2.0, rounded_max), (3.0, rounded_max)], receipt_max, None),
                ([(3.0, rounded_max), (2.0, rounded_max)], receipt_max, None),
                ([(2.0, rounded_max), (3.0, 0.02)], receipt_max, maximum_failure),
                ([(2.0, 0.030000003054738045)], 0.030000003054738045, "STFT.*tolerance"),
                ([(2.0, 2.80000017482962e-6)], 2.8e-6, "STFT.*disagrees"),
                ([(2.0, 0.030001)], 0.030001, "STFT.*tolerance"),
                ([(2.0, 1.0)], 1.0, "STFT.*tolerance"),
            ):
                with self.subTest(returncode=returncode, bins=bins, aggregate=aggregate):
                    receipt["tolerance"] = {"absolute": 0.01, "relative": 0.01}
                    receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        expected, errors = zip(*bins)
                        padding = (0.0,) * (1024 - len(bins))
                        for name, values in (
                            ("expected-magnitude.f32", expected),
                            ("observed-magnitude.f32", tuple(value + error for value, error in bins)),
                            ("absolute-error.f32", errors),
                        ):
                            (payload / name).write_bytes(struct.pack("<1024f", *(values + padding)))
                        return subprocess.CompletedProcess(args, returncode)

                    with (tempfile.TemporaryDirectory() as tmp,
                          mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe)):
                        destination = Path(tmp) / "probe"
                        if failure:
                            with self.assertRaisesRegex(ValueError, failure):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_artifacts_agree_with_completed_magnitude_receipt(self) -> None:
        count = 1024
        # Mirror the magnitudes of a real-input spectrum and round the complex
        # components before computing the double magnitude and oracle error.
        half_spectrum = tuple(
            (1.25 + (index % 13) / 2, 0.0 if index in (0, 512) else (index % 23) / 4)
            for index in range(count // 2 + 1)
        )
        spectrum = half_spectrum + tuple((real, -imaginary)
                                         for real, imaginary in half_spectrum[-2:0:-1])
        reference = tuple(math.hypot(real, imaginary) for real, imaginary in spectrum)
        observed = tuple(math.hypot(struct.unpack("<f", struct.pack("<f", real + 1.7e-6))[0],
                                    imaginary) for real, imaginary in spectrum)
        errors = tuple(abs(a - b) for a, b in zip(observed, reference))
        zeros = (0.0,) * count

        for label, expected_bins, observed_bins, error_bins, rejection in (
            ("producer-shaped", reference, observed, errors, None),
            ("all zero", zeros, zeros, zeros, "contradict the finite, nonzero receipt"),
            ("inconsistent per-bin errors", reference, observed, zeros, "disagrees with its magnitudes"),
            ("nonfinite magnitude", reference, (math.inf, *observed[1:]), errors,
             "invalid observed magnitude"),
        ):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                receipt = copy.deepcopy(self.probe)
                receipt["tolerance"] = {"absolute": 0.01, "relative": 0.01}
                aggregate = max(error_bins)
                receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                def emit_probe(args, *, stdout, env):
                    stdout.write(json.dumps(receipt).encode())
                    payload = Path(args[args.index("--artifacts") + 1])
                    payload.mkdir()
                    for name, bins in (
                        ("expected-magnitude.f32", expected_bins),
                        ("observed-magnitude.f32", observed_bins),
                        ("absolute-error.f32", error_bins),
                    ):
                        (payload / name).write_bytes(struct.pack("<1024f", *bins))
                    return subprocess.CompletedProcess(args, 0)

                with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                    destination = Path(tmp) / "probe"
                    if rejection:
                        with self.assertRaisesRegex(ValueError, rejection):
                            product_smoke.run_gpu_probe(Path("pulp"), destination)
                    else:
                        self.assertIn("4/4", product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_error_uses_asymmetric_float32_rounding_intervals(self) -> None:
        midpoint = 1.0 + 2.0 ** -24
        expected_exact = 1.0 - 2.0 ** -26
        observed_exact = math.nextafter(1.0 + 2.0 ** -25, math.inf)
        cases = (
            ("independent rounding", expected_exact, observed_exact, observed_exact - expected_exact, None),
            ("largest difference", 1.0 - 2.0 ** -25, midpoint, 3.0 * 2.0 ** -25, None),
            ("impossible difference", 1.0, 1.0, 2.0 ** -23, "disagrees with its magnitudes"),
            ("adjacent bins", 1.0, 1.0 + 2.0 ** -23, 0.0, "disagrees with its magnitudes"),
        )
        for receipt, returncode, verdict in (
            (self.probe, 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            for label, expected, observed, error, rejection in cases:
                with self.subTest(verdict=verdict, case=label), tempfile.TemporaryDirectory() as tmp:
                    receipt["tolerance"] = product_smoke.STFT_TOLERANCE
                    receipt["passes"][-1].update(observed=error, absolute_error=error)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        for name, value in (
                            ("expected-magnitude.f32", expected),
                            ("observed-magnitude.f32", observed),
                            ("absolute-error.f32", error),
                        ):
                            (payload / name).write_bytes(struct.pack("<f", value) * 1024)
                        return subprocess.CompletedProcess(args, returncode)

                    with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                        destination = Path(tmp) / "probe"
                        if rejection:
                            with self.assertRaisesRegex(ValueError, rejection):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_receipt_maximum_agrees_with_bin_error_intervals(self) -> None:
        upper = 3.0 * 2.0 ** -25
        above_upper = upper + 2.0 ** -49
        lower = 2.0 ** -52
        below_lower = lower - 2.0 ** -78
        same = (1.0, 1.0, upper)
        adjacent = (1.0, 1.0 + 2.0 ** -23, lower)
        minimum_failure = "receipt maximum is below the minimum feasible per-bin error"
        cases = (
            ("exact upper bound", (same,), upper, None),
            ("exact lower bound", (adjacent,), lower, None),
            ("above upper bound", (same,), above_upper, "receipt maximum .*magnitudes"),
            ("below lower bound", (adjacent,), below_lower, minimum_failure),
            ("one tied bin admits maximum", (same, (2.0, 2.0, upper)), above_upper, None),
            ("another tied bin needs a larger error", ((2.0, 2.0, lower), adjacent),
             below_lower, minimum_failure),
        )
        for receipt, returncode, verdict in (
            (copy.deepcopy(self.probe), 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            receipt["tolerance"] = product_smoke.STFT_TOLERANCE
            for label, bins, aggregate, rejection in cases:
                with self.subTest(verdict=verdict, case=label), tempfile.TemporaryDirectory() as tmp:
                    receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        for name, values in zip(
                            ("expected-magnitude.f32", "observed-magnitude.f32", "absolute-error.f32"),
                            zip(*bins),
                        ):
                            values += (values[0],) * (1024 - len(values))
                            (payload / name).write_bytes(struct.pack("<1024f", *values))
                        return subprocess.CompletedProcess(args, returncode)

                    with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                        destination = Path(tmp) / "probe"
                        if rejection:
                            with self.assertRaisesRegex(ValueError, rejection):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_hardware_ctest_requires_gpu_convolver_delivery(self) -> None:
        with (mock.patch.object(product_smoke, "target_paths", return_value=(Path("pulp"),) * 4),
              mock.patch.object(product_smoke, "run_gpu_probe", return_value="Hardware STFT"),
              mock.patch.object(product_smoke, "check_gpu_tests"),
              mock.patch.object(product_smoke, "summary"),
              mock.patch.object(product_smoke.subprocess, "run") as run):
            product_smoke.check_gpu(Path("build"), Path("evidence"))
        ctest = run.call_args_list[-1]
        self.assertEqual(ctest.args[0][0], "ctest")
        self.assertIn("GpuConvolver matches direct convolution", ctest.args[0][-1])
        self.assertEqual(ctest.kwargs["env"].get("PULP_SMOKE_REQUIRE_HARDWARE_CONVOLVER"), "1")

    def test_gpu_rejects_malformed_or_contradictory_execution_receipts(self) -> None:
        controls = (
            ("duplicate", lambda r: r.update(passes=[r["passes"][0]] * 4)),
            ("reordered", lambda r: r["passes"].reverse()),
            ("wrong stage name", lambda r: r["passes"][2].update(name="oracle")),
            ("wrong stage ID", lambda r: r["passes"][0].update(sequence=False)),
            ("wrong code", lambda r: r["passes"][1].update(code="other")),
            ("partial work", lambda r: r["passes"][2].update(work_completed=False)),
            ("missing stage", lambda r: r["passes"].pop()),
            ("malformed stage", lambda r: r["passes"].__setitem__(0, None)),
            ("partial samples", lambda r: r.update(numeric_sample_count=512)),
            ("nonfinite oracle", lambda r: r["passes"][3].update(observed=float("nan"))),
            ("contradictory oracle", lambda r: r["passes"][3].update(absolute_error=0.1)),
            ("unknown identity", lambda r: r["adapter"].update(status="unverified")),
        )
        for receipt, exit_code in ((self.probe, 0), (self.software_probe("llvmpipe"), 2)):
            for label, plant in controls:
                with self.subTest(exit_code=exit_code, defect=label):
                    probe = copy.deepcopy(receipt)
                    plant(probe)
                    with self.assertRaises(ValueError):
                        product_smoke.check_gpu_probe(probe, exit_code)
            with self.subTest(exit_code=exit_code, defect="wrong exit"):
                with self.assertRaises(ValueError):
                    product_smoke.check_gpu_probe(receipt, 2 - exit_code)

        for receipt, exit_code in ((self.probe, 0), (self.software_probe("llvmpipe"), 2)):
            receipt["adapter"].update({"class": "hardware", "name": "llvmpipe"})
            with self.assertRaises(ValueError):
                product_smoke.check_gpu_probe(receipt, exit_code)

    def test_gpu_failure_is_rejected_with_software_or_hardware(self) -> None:
        for receipt in (self.probe, self.software_probe("Microsoft WARP")):
            for stage, code in ((2, "stft_magnitude_invalid"), (3, "cpu_fft_oracle_mismatch")):
                probe = copy.deepcopy(receipt)
                probe["verdict"] = "fail"
                probe["passes"][stage].update(verdict="fail", code=code)
                for returncode in (1, 2):
                    with self.subTest(stage=stage, returncode=returncode):
                        with self.assertRaisesRegex(ValueError, "GPU audio STFT failed"):
                            product_smoke.check_gpu_probe(probe, returncode)

    def test_synthetic_software_receipt_without_work_fails(self) -> None:
        probe = self.software_probe("llvmpipe")
        for step in probe["passes"]:
            step.update(verdict="unverified", work_completed=False, code="stft_adapter_unverified")
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(probe, 2)

    def test_refused_software_adapter_is_unmeasured(self) -> None:
        def refused(name: str = "Microsoft Basic Render Driver") -> dict:
            probe = self.software_probe(name)
            probe["numeric_sample_count"] = 0
            for step in probe["passes"]:
                step.update(verdict="unverified", work_completed=False, expected=None, observed=None,
                            absolute_error=None, code="stft_software_adapter_refused")
            return probe

        def run(command: list, stdout: io.BufferedWriter, env: dict) -> subprocess.CompletedProcess:
            stdout.write(json.dumps(refused()).encode())
            return subprocess.CompletedProcess(command, 2)

        with (tempfile.TemporaryDirectory() as tmp,
              mock.patch.object(product_smoke.subprocess, "run", side_effect=run)):
            self.assertIn("SKIP (UNMEASURED)",
                          product_smoke.run_gpu_probe(Path("pulp"), Path(tmp) / "stft"))
        hardware = refused("Apple M3")
        hardware["adapter"]["class"] = "hardware"
        failed = refused()
        failed["verdict"] = "fail"
        partial = refused()
        partial["passes"][1]["work_completed"] = True
        for name, probe, returncode in (("hardware", hardware, 2), ("failed", failed, 1),
                                        ("partial", partial, 2), ("exit code", refused(), 0)):
            with self.subTest(name=name), self.assertRaises(ValueError):
                product_smoke.check_gpu_probe(probe, returncode)

    def test_gpu_command_fails_when_probe_emits_no_receipt(self) -> None:
        stderr = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stderr(stderr):
            cli = Path(tmp) / "pulp-cli"
            with (mock.patch.object(sys, "argv", ["smoke", "gpu", tmp, tmp]),
                  mock.patch.object(product_smoke, "target_paths", return_value=(cli,) * 4),
                  mock.patch.object(product_smoke.subprocess, "run",
                                    return_value=subprocess.CompletedProcess([cli], 2))):
                self.assertEqual(product_smoke.main(), 1)
        self.assertIn("::error::Expecting value", stderr.getvalue())

    def test_ambiguous_initialization_failure_is_not_adapter_absence(self) -> None:
        # The producer emits this same receipt for failed adapter selection,
        # RequestDevice failure, and pipeline initialization failure.
        self.probe.update(adapter={"class": "unknown", "status": "unavailable"},
                          verdict="unavailable", numeric_sample_count=0)
        for step in self.probe["passes"]:
            step.update(verdict="unavailable", work_completed=False,
                        code="gpu_stft_adapter_unavailable",
                        expected=None, observed=None, absolute_error=None)
        with self.assertRaisesRegex(ValueError, "initialization.*absence"):
            product_smoke.check_gpu_probe(self.probe, 2)

    def test_gpu_provider_disabled_control_requires_typed_failure(self) -> None:
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 0, disabled=True)
        self.probe["verdict"] = "fail"
        for step, code in zip(self.probe["passes"], (
            "stft_window_mismatch", "stft_forward_failed",
            "stft_magnitude_invalid", "cpu_fft_oracle_mismatch",
        )):
            step.update(verdict="fail", work_completed=False, code=code)
        self.probe["passes"][3].update(observed=0.0, absolute_error=0.0)
        # A generic failed kernel run cannot establish that policy blocked acquisition.
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 1, disabled=True)

        self.probe.update(adapter={"class": "unknown", "status": "unavailable"},
                          verdict="unavailable", numeric_sample_count=0, artifacts=[])
        for step in self.probe["passes"]:
            step.update(verdict="unavailable", work_completed=False, code="stft_forced_unavailable",
                        expected=None, observed=None, absolute_error=None)
        self.assertIn("0/4", product_smoke.check_gpu_probe(self.probe, 2, disabled=True))
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 2)
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 1, disabled=True)
        for field, value in (("artifacts", [{}]), ("numeric_sample_count", 1),
                             ("numeric_sample_count", False), ("verdict", "fail"),
                             ("adapter", {"class": "software", "status": "authentic"})):
            with self.subTest(field=field), self.assertRaises(ValueError):
                product_smoke.check_gpu_probe({**self.probe, field: value}, 2, disabled=True)
        for field, value in (("work_completed", True), ("code", "stft_forced_software"),
                             ("verdict", "pass"), ("observed", 0.0)):
            bad = copy.deepcopy(self.probe)
            bad["passes"][2][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                product_smoke.check_gpu_probe(bad, 2, disabled=True)

    def test_ctest_receipt_rejects_a_skip_or_missing_test(self) -> None:
        cases = [f'<testcase name="{name}" status="run"/>' for name in product_smoke.GPU_TESTS]
        with tempfile.TemporaryDirectory() as tmp:
            junit = Path(tmp) / "ctest.xml"
            for entries, passes in (
                (cases, True), (cases[1:], False),
                ([cases[0][:-2] + "><skipped/></testcase>", *cases[1:]], False),
                ([cases[0][:-2] + "><failure/></testcase>", *cases[1:]], False),
            ):
                junit.write_text("<testsuite>" + "".join(entries) + "</testsuite>", encoding="utf-8")
                if passes:
                    product_smoke.check_gpu_tests(junit)
                else:
                    with self.assertRaises(ValueError):
                        product_smoke.check_gpu_tests(junit)


class VellumArtifactSdkTests(unittest.TestCase):
    """A Vellum CI artifact stands in for the pinned SDK, so a wrong one is refused."""

    SHA = "a" * 40
    LOCK = {"vellum": {"tag": "v0.2.6"}}

    @staticmethod
    def artifact(root: Path, *, platform: str = "windows-x64", sha: str = SHA, version: str = "0.3.1",
                 config: bool = True, schema: str = product_smoke.ARTIFACT_SCHEMA) -> Path:
        (root / "lib/cmake/Vellum").mkdir(parents=True)
        if config:
            (root / "lib/cmake/Vellum/VellumConfig.cmake").write_text("", encoding="utf-8")
        (root / "lib/cmake/Vellum/VellumConfigVersion.cmake").write_text(
            f'set(PACKAGE_VERSION "{version}")\n', encoding="utf-8")
        (root / product_smoke.ARTIFACT_PROVENANCE).write_text(json.dumps({
            "schema": schema, "platform": platform, "vellum_sha": sha}), encoding="utf-8")
        return root

    def resolve(self, platform: str = "windows-x64", sha: str = SHA, **build) -> Path:
        with tempfile.TemporaryDirectory() as tmp:
            root = self.artifact(Path(tmp), **build)
            found = product_smoke.artifact_sdk(root, platform, sha, self.LOCK)
            self.assertEqual(found, (root / "lib/cmake/Vellum").resolve())
            return found

    def test_resolves_the_package_directory_of_a_matching_artifact(self) -> None:
        self.resolve(version="0.9.0")

    def test_refuses_each_mismatch(self) -> None:
        cases = {
            "built for another platform": ({"platform": "windows-arm64"}, "windows-arm64, not windows-x64"),
            "built from another commit": ({"sha": "b" * 40}, "not the requested run's"),
            "no package config": ({"config": False}, "no lib/cmake/Vellum/VellumConfig.cmake"),
            "another major version": ({"version": "1.0.0"}, "needs Vellum 0.x"),
            "unknown record schema": ({"schema": "other.v1"}, "is not a vellum.ci-sdk-artifact.v1 record"),
        }
        for name, (build, message) in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                root = self.artifact(Path(tmp), **build)
                with self.assertRaisesRegex(ValueError, message):
                    product_smoke.artifact_sdk(root, "windows-x64", self.SHA, self.LOCK)

    def test_refuses_a_missing_record_and_a_short_run_sha(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self.artifact(Path(tmp))
            with self.assertRaisesRegex(ValueError, "full commit SHA"):
                product_smoke.artifact_sdk(root, "windows-x64", "abc123", self.LOCK)
            (root / product_smoke.ARTIFACT_PROVENANCE).unlink()
            with self.assertRaises(OSError):
                product_smoke.artifact_sdk(root, "windows-x64", self.SHA, self.LOCK)

    def run_cli(self, *args: str, env: dict[str, str]) -> tuple[subprocess.CompletedProcess[str], list[str]]:
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "output"
            output.touch()
            result = subprocess.run(
                [sys.executable, REPO_ROOT / "tools/ci/vellum_product_smoke.py", *args],
                env={**os.environ, "GITHUB_OUTPUT": str(output), **env},
                capture_output=True, encoding="utf-8")
            return result, output.read_text(encoding="utf-8").splitlines()

    def test_selector_takes_the_artifact_path_instead_of_the_pin(self) -> None:
        env = {"PLATFORM": "windows-x64", "VELLUM_RUN_ID": "49446121949", "VELLUM_ARTIFACT": "vellum-ci-sdk-windows-x64"}
        result, emitted = self.run_cli("select-platform", env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(emitted[1], "mode=artifact")
        # The same platform with no run uses the newly refreshed release pin.
        result, emitted = self.run_cli("select-platform", env={"PLATFORM": "windows-x64", "VELLUM_RUN_ID": "",
                                                               "VELLUM_ARTIFACT": ""})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(emitted[1:], ["mode=pinned", "vellum_run_id=", "vellum_artifact="])

    def test_selector_refuses_a_half_named_or_malformed_artifact(self) -> None:
        for run_id, name in (("49446121949", ""), ("", "vellum-ci-sdk-windows-x64"),
                             ("12x", "vellum-ci-sdk-windows-x64"), ("1", "../escape"), ("1", "a b"),
                             ("1", "vellum-ci-sdk-linux-x64"), ("1", "vellum-sdk")):
            with self.subTest(run_id=run_id, name=name):
                result, emitted = self.run_cli("select-platform", env={
                    "PLATFORM": "windows-x64", "VELLUM_RUN_ID": run_id, "VELLUM_ARTIFACT": name})
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("needs a numeric VELLUM_RUN_ID and VELLUM_ARTIFACT vellum-ci-sdk-windows-x64",
                              result.stderr)
                self.assertEqual(emitted, [])

    def test_selector_forwards_its_checked_values_and_refuses_padding_or_other_digits(self) -> None:
        env = {"PLATFORM": "windows-x64", "VELLUM_ARTIFACT": "vellum-ci-sdk-windows-x64"}
        result, emitted = self.run_cli("select-platform", env={**env, "VELLUM_RUN_ID": "49446121949"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(emitted[2:], ["vellum_run_id=49446121949",
                                       "vellum_artifact=vellum-ci-sdk-windows-x64"])
        for run_id, name in ((" 49446121949", env["VELLUM_ARTIFACT"]), ("49446121949\n", env["VELLUM_ARTIFACT"]),
                             ("١٢", env["VELLUM_ARTIFACT"]), ("0", env["VELLUM_ARTIFACT"]),
                             ("1", " vellum-ci-sdk-windows-x64")):
            with self.subTest(run_id=run_id, name=name):
                result, emitted = self.run_cli("select-platform", env={**env, "VELLUM_RUN_ID": run_id,
                                                                       "VELLUM_ARTIFACT": name})
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(emitted, [])
        # A platform no Vellum workflow publishes an SDK for cannot take the artifact path.
        result, emitted = self.run_cli("select-platform", env={
            "PLATFORM": "linux-arm64", "VELLUM_RUN_ID": "1", "VELLUM_ARTIFACT": "vellum-ci-sdk-linux-arm64"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no Vellum workflow publishes a CI SDK artifact for linux-arm64", result.stderr)

    RUN_ID = "49446121949"

    def producer(self, **changes) -> tuple[dict, dict]:
        run = {"id": int(self.RUN_ID), "repository": {"full_name": "Generous-Corp/vellum"},
               "head_repository": {"full_name": "Generous-Corp/vellum"},
               "path": ".github/workflows/windows.yml", "head_branch": "main", "event": "schedule",
               "status": "completed", "conclusion": "success", "head_sha": self.SHA}
        artifact = {"id": 7001, "name": "vellum-ci-sdk-windows-x64", "expired": False,
                    "workflow_run": {"id": int(self.RUN_ID), "head_sha": self.SHA}}
        run.update(changes.pop("run", {}))
        artifact.update(changes.pop("artifact", {}))
        artifacts = changes.pop("artifacts", [artifact])
        return run, {"artifacts": artifacts}

    def test_accepts_a_successful_main_run_of_the_publishing_workflow(self) -> None:
        run, artifacts = self.producer()
        self.assertEqual(product_smoke.producer_run(run, artifacts, "windows-x64", self.RUN_ID),
                         (self.SHA, 7001))
        run, artifacts = self.producer(run={"path": ".github/workflows/linux.yml", "event": "workflow_dispatch"},
                                       artifact={"name": "vellum-ci-sdk-linux-x64"})
        self.assertEqual(product_smoke.producer_run(run, artifacts, "linux-x64", self.RUN_ID),
                         (self.SHA, 7001))

    def test_refuses_an_ineligible_producer_even_when_its_head_matches(self) -> None:
        # Every case keeps head_sha == the artifact's recorded SHA, so only the producer check refuses it.
        cases = {
            "a fork's pull request": ({"run": {"event": "pull_request", "head_branch": "main",
                                               "head_repository": {"full_name": "someone/vellum"}}},
                                      "head repository"),
            "a pull_request event": ({"run": {"event": "pull_request"}}, "does not build main"),
            "a pull_request_target event": ({"run": {"event": "pull_request_target"}}, "does not build main"),
            "another repository": ({"run": {"repository": {"full_name": "Generous-Corp/pulp"}}}, "repository"),
            "another workflow": ({"run": {"path": ".github/workflows/ci.yml"}}, "workflow"),
            "the other platform's workflow": ({"run": {"path": ".github/workflows/linux.yml"}}, "workflow"),
            "a branch build": ({"run": {"head_branch": "feature/x"}}, "branch"),
            "a failed run": ({"run": {"conclusion": "failure"}}, "conclusion"),
            "a cancelled run": ({"run": {"conclusion": "cancelled"}}, "conclusion"),
            "a run still in progress": ({"run": {"status": "in_progress", "conclusion": None}}, "status"),
            "another run's ID": ({"run": {"id": 1}}, "run id"),
            "a short head": ({"run": {"head_sha": "abc123"}}, "not a full commit SHA"),
            "no artifact of that name": ({"artifacts": []}, "0 artifacts named"),
            "two artifacts of that name": ({"artifacts": [{"name": "vellum-ci-sdk-windows-x64"}] * 2},
                                           "2 artifacts named"),
            "an artifact from another run": ({"artifact": {"workflow_run": {"id": 2, "head_sha": self.SHA}}},
                                             "does not belong"),
            "an expired artifact": ({"artifact": {"expired": True}}, "has expired"),
            "an artifact with no ID": ({"artifact": {"id": None}}, "no valid ID"),
            "an artifact ID that is a bool": ({"artifact": {"id": True}}, "no valid ID"),
        }
        for name, (changes, message) in cases.items():
            with self.subTest(name):
                run, artifacts = self.producer(**copy.deepcopy(changes))
                with self.assertRaisesRegex(ValueError, message):
                    product_smoke.producer_run(run, artifacts, "windows-x64", self.RUN_ID)
        run, artifacts = self.producer()
        with self.assertRaisesRegex(ValueError, "no Vellum workflow publishes"):
            product_smoke.producer_run(run, artifacts, "darwin-arm64", self.RUN_ID)

    def test_cli_publishes_the_verified_sha_and_artifact_id(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            run, artifacts = self.producer()
            (Path(tmp) / "run.json").write_text(json.dumps(run), encoding="utf-8")
            (Path(tmp) / "artifacts.json").write_text(json.dumps(artifacts), encoding="utf-8")
            args = ("producer-run", f"{tmp}/run.json", f"{tmp}/artifacts.json", "windows-x64", self.RUN_ID)
            result, emitted = self.run_cli(*args, env={})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(emitted, [f"sha={self.SHA}", "artifact_id=7001"])
            run["conclusion"] = "failure"
            (Path(tmp) / "run.json").write_text(json.dumps(run), encoding="utf-8")
            result, emitted = self.run_cli(*args, env={})
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(emitted, [])

    def test_ledger_report_names_each_skipped_case(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            junit = Path(tmp) / "ctest.xml"
            junit.write_text(
                '<testsuite><testcase name="a" status="run"/>'
                '<testcase name="b" status="notrun"><skipped message="SKIP_REGULAR_EXPRESSION_MATCHED"/></testcase>'
                '<testcase name="c" status="fail"><failure message="Failed"/></testcase></testsuite>',
                encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(product_smoke.ledger_report(junit), ["b"])
            self.assertIn("3 selected tests, 1 failed, 1 skipped", out.getvalue())
            self.assertIn("- skipped: b", out.getvalue())
            junit.write_text("<testsuite/>", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "no test cases"):
                product_smoke.ledger_report(junit)

    def test_cli_publishes_vellum_dir_and_refuses_a_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self.artifact(Path(tmp) / "good", version="0.2.9")
            # Compared with the real pulp.lock, whose pin is major 0.
            result, emitted = self.run_cli("artifact-sdk", str(root), "windows-x64", self.SHA, env={})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(emitted, [f"vellum_dir={(root / 'lib/cmake/Vellum').resolve().as_posix()}"])
            result, emitted = self.run_cli("artifact-sdk", str(root), "windows-arm64", self.SHA, env={})
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("built for windows-x64, not windows-arm64", result.stderr)
            self.assertEqual(emitted, [])


if __name__ == "__main__":
    unittest.main()
