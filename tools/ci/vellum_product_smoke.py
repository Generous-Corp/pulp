#!/usr/bin/env python3
"""Run the hosted PulpTone CLAP smoke and preserve its evidence."""

from __future__ import annotations

import argparse
import json
import math
import os
import re
from pathlib import Path
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
PNG_JUDGE = ROOT / "test/fixtures/create_templates_in_tree/png_colors.py"
NATIVE_RUNNERS = {
    "darwin-arm64": {"runner": "macos-14"},
    "windows-x64": {"runner": "windows-latest", "vs-arch": "x64"},
    "windows-arm64": {"runner": "windows-11-arm", "vs-arch": "ARM64"},
    "linux-x64": {"runner": "ubuntu-24.04"},
    "linux-arm64": {"runner": "ubuntu-24.04-arm"},
}
PLATFORMS = tuple(NATIVE_RUNNERS)
FRAMES = 24000
SAMPLE_RATE = 48000
STFT_RECIPE = "gpu-audio.stft.v1"
# The per-bin absolute and relative limits in the GPU probe recipe registry.
STFT_TOLERANCE = {"absolute": 1e-2, "relative": 1e-2}
STFT_SAMPLES = 1024
# gpu-audio.stft.v1 semantic order from the GPU probe recipe registry.
STFT_STAGES = ("prepare", "forward", "magnitude", "oracle")
STFT_COMPLETED_CODES = (
    "stft_forward_completed", "stft_magnitude_finite_nonzero", "cpu_fft_oracle_match",
)
# GPU audio does no work on a software renderer, and says so for every stage.
STFT_REFUSED_CODE = "stft_software_adapter_refused"
GPU_TESTS = (
    "GpuConvolver matches direct convolution",
    "GpuStft analyze magnitude matches CPU windowed FFT",
    "GpuStft analyze/synthesize overlap-add reconstructs (COLA)",
)
ARTIFACT_NAME_PREFIX = "vellum-ci-sdk-"
ARTIFACT_PROVENANCE = "vellum-artifact.json"
ARTIFACT_SCHEMA = "vellum.ci-sdk-artifact.v1"
SHA = re.compile(r"[0-9a-f]{40}")
RUN_ID = re.compile(r"[1-9][0-9]*", re.ASCII)
VELLUM_REPO = "Generous-Corp/vellum"
# The Vellum workflow that publishes each platform's vellum-ci-sdk-<platform>.
ARTIFACT_PRODUCERS = {
    "windows-x64": ".github/workflows/windows.yml",
    "windows-arm64": ".github/workflows/windows.yml",
    "linux-x64": ".github/workflows/linux.yml",
}
# Events that build Vellum's own main: a push, its nightly schedule, or a dispatch.
TRUSTED_EVENTS = frozenset({"push", "schedule", "workflow_dispatch"})
SOFTWARE_NAMES = ("warp", "basic render", "llvmpipe", "lavapipe", "swiftshader")


def select_platform() -> None:
    platform = os.environ.get("PLATFORM", "")
    if platform not in NATIVE_RUNNERS:
        raise ValueError("Unsupported or missing smoke platform")
    # The jobs read these values from this selector's outputs, so they are
    # checked exactly as given: no trimming, and ASCII digits only.
    run_id = os.environ.get("VELLUM_RUN_ID", "")
    artifact = os.environ.get("VELLUM_ARTIFACT", "")
    if run_id or artifact:
        # An unreleased Vellum build: the SDK comes from a Vellum CI run, so the
        # pulp.lock pin does not apply. Both inputs name it, or neither does.
        if not RUN_ID.fullmatch(run_id) or artifact != f"{ARTIFACT_NAME_PREFIX}{platform}":
            raise ValueError(
                "an artifact run needs a numeric VELLUM_RUN_ID and VELLUM_ARTIFACT "
                f"{ARTIFACT_NAME_PREFIX}{platform}")
        if platform not in ARTIFACT_PRODUCERS:
            raise ValueError(f"no Vellum workflow publishes a CI SDK artifact for {platform}")
        mode = "artifact"
    else:
        # Refuse an unpinned platform here, on the cheap selector, before a native runner starts.
        require_sdk(load_json(ROOT / "pulp.lock"), platform)
        mode = "pinned"
    matrix = {"include": [{"platform": platform, **NATIVE_RUNNERS[platform]}]}
    with Path(os.environ["GITHUB_OUTPUT"]).open("a", encoding="utf-8") as output:
        print(f"matrix={json.dumps(matrix)}", file=output)
        print(f"mode={mode}", file=output)
        print(f"vellum_run_id={run_id}", file=output)
        print(f"vellum_artifact={artifact}", file=output)


def producer_run(run: dict, artifacts: dict, platform: str, run_id: str) -> tuple[str, int]:
    """Return the head SHA and artifact ID of an eligible Vellum run, or refuse it.

    A head SHA alone does not make a run trustworthy: a fork's pull request, a
    failed run or another workflow at the same commit can carry an artifact of
    the same name. Only a successful run of the workflow that publishes this
    platform's SDK, in Generous-Corp/vellum, built from main by a trusted event,
    may stand in for the pinned SDK, and only its one artifact of that name."""
    if platform not in ARTIFACT_PRODUCERS:
        raise ValueError(f"no Vellum workflow publishes a CI SDK artifact for {platform}")
    expected = {
        "run id": (str(run.get("id")), run_id),
        "repository": ((run.get("repository") or {}).get("full_name"), VELLUM_REPO),
        "head repository": ((run.get("head_repository") or {}).get("full_name"), VELLUM_REPO),
        "workflow": (run.get("path"), ARTIFACT_PRODUCERS[platform]),
        "branch": (run.get("head_branch"), "main"),
        "status": (run.get("status"), "completed"),
        "conclusion": (run.get("conclusion"), "success"),
    }
    for field, (found, wanted) in expected.items():
        if found != wanted:
            raise ValueError(f"Vellum run {run_id}: {field} is {found!r}, not {wanted!r}")
    if run.get("event") not in TRUSTED_EVENTS:
        raise ValueError(f"Vellum run {run_id}: event {run.get('event')!r} does not build main")
    sha = run.get("head_sha")
    if not isinstance(sha, str) or not SHA.fullmatch(sha):
        raise ValueError(f"Vellum run {run_id}: head {sha!r} is not a full commit SHA")
    name = f"{ARTIFACT_NAME_PREFIX}{platform}"
    named = [entry for entry in artifacts.get("artifacts", [])
             if isinstance(entry, dict) and entry.get("name") == name]
    if len(named) != 1:
        raise ValueError(f"Vellum run {run_id} has {len(named)} artifacts named {name}, not one")
    artifact = named[0]
    origin = artifact.get("workflow_run") or {}
    if str(origin.get("id")) != run_id or origin.get("head_sha") != sha:
        raise ValueError(f"artifact {name} does not belong to Vellum run {run_id} at {sha}")
    if artifact.get("expired") is not False:
        raise ValueError(f"artifact {name} of Vellum run {run_id} has expired")
    artifact_id = artifact.get("id")
    if type(artifact_id) is not int or artifact_id <= 0:
        raise ValueError(f"artifact {name} of Vellum run {run_id} has no valid ID")
    return sha, artifact_id


def check_producer(run: Path, artifacts: Path, platform: str, run_id: str) -> None:
    sha, artifact_id = producer_run(load_json(run), load_json(artifacts), platform, run_id)
    with Path(os.environ["GITHUB_OUTPUT"]).open("a", encoding="utf-8") as output:
        print(f"sha={sha}", file=output)
        print(f"artifact_id={artifact_id}", file=output)


def artifact_sdk(root: Path, platform: str, run_sha: str, lock: dict) -> Path:
    """Return the Vellum_DIR of a Vellum CI SDK artifact, or refuse it.

    The artifact is an install tree with `vellum-artifact.json` at its root
    naming the platform and Vellum commit it was built from. Refused: a tree
    built for another platform, from another commit than the run asked for, with
    no package config, or at another major version than pulp.lock's pin."""
    if not SHA.fullmatch(run_sha):
        raise ValueError(f"the Vellum run head '{run_sha}' is not a full commit SHA")
    provenance = load_json(root / ARTIFACT_PROVENANCE)
    if provenance.get("schema") != ARTIFACT_SCHEMA:
        raise ValueError(f"{ARTIFACT_PROVENANCE} is not a {ARTIFACT_SCHEMA} record")
    if provenance.get("platform") != platform:
        raise ValueError(
            f"the Vellum artifact was built for {provenance.get('platform')}, not {platform}")
    if provenance.get("vellum_sha") != run_sha:
        raise ValueError(
            f"the Vellum artifact was built from {provenance.get('vellum_sha')}, "
            f"not the requested run's {run_sha}")
    vellum_dir = root / "lib/cmake/Vellum"
    if not (vellum_dir / "VellumConfig.cmake").is_file():
        raise ValueError("the Vellum artifact has no lib/cmake/Vellum/VellumConfig.cmake")
    found = re.search(r'set\(PACKAGE_VERSION\s+"([^"]+)"\)',
                      (vellum_dir / "VellumConfigVersion.cmake").read_text(encoding="utf-8"))
    pinned = str(lock["vellum"]["tag"]).removeprefix("v")
    if not found:
        raise ValueError("the Vellum artifact's VellumConfigVersion.cmake names no version")
    if found.group(1).split(".")[0] != pinned.split(".")[0]:
        raise ValueError(
            f"the Vellum artifact is version {found.group(1)}; pulp.lock pins {pinned}, "
            f"so this Pulp needs Vellum {pinned.split('.')[0]}.x")
    return vellum_dir.resolve()


def check_artifact(root: Path, platform: str, run_sha: str) -> None:
    vellum_dir = artifact_sdk(root, platform, run_sha, load_json(ROOT / "pulp.lock"))
    with Path(os.environ["GITHUB_OUTPUT"]).open("a", encoding="utf-8") as output:
        print(f"vellum_dir={vellum_dir.as_posix()}", file=output)


def check_preflight(platform: str) -> int:
    lock = ROOT / "pulp.lock"
    result = subprocess.run([sys.executable, ROOT / "tools/deps/pulp_lock.py", "--lock", lock])
    if result.returncode:
        return result.returncode
    require_sdk(load_json(lock), platform)
    return 0


def pinned_sdk_platforms(lock: dict) -> frozenset[str]:
    """Return the platforms that pulp.lock pins a Vellum SDK archive for.

    v2 locks carry a platform-keyed SDK map. Older v1 locks pin one archive,
    and its release asset name carries the platform."""
    vellum = lock["vellum"]
    sdk = vellum.get("sdk")
    if isinstance(sdk, dict):
        return frozenset(
            platform for platform, entry in sdk.items()
            if isinstance(platform, str) and isinstance(entry, dict) and entry.get("url")
        )
    name = str(vellum.get("sdk_url", "")).rsplit("/", 1)[-1]
    prefix = f"vellum-sdk-{str(vellum.get('tag', '')).removeprefix('v')}-"
    suffix = ".tar.gz"
    if name.startswith(prefix) and name.endswith(suffix) and len(name) > len(prefix) + len(suffix):
        return frozenset({name[len(prefix):-len(suffix)]})
    return frozenset()


def require_sdk(lock: dict, platform: str) -> None:
    if platform not in pinned_sdk_platforms(lock):
        raise ValueError(
            f"{platform}: configure blocked. The Vellum platform closure and "
            f"renderer lock must produce a Vellum SDK pinned for {platform} in pulp.lock."
        )


def check_audio(metrics: dict, *, with_note: bool) -> None:
    channels = metrics["channels"]
    if (metrics["schema"] != "pulp.audio.summarize.v1" or
            metrics["sample_rate"] != SAMPLE_RATE or metrics["frames"] != FRAMES or
            metrics["num_channels"] != 2 or len(channels) != 2):
        raise ValueError("PulpTone render metrics have the wrong format or extent")
    for index, channel in enumerate(channels):
        if channel["nan_samples"] != 0 or channel["inf_samples"] != 0:
            raise ValueError(f"channel {index} contains non-finite samples")
        check_peak(channel["peak"], index, with_note=with_note)


def check_peak(peak: float, index: int, *, with_note: bool) -> None:
    if not math.isfinite(peak) or peak < 0:
        raise ValueError(f"channel {index} has an invalid peak")
    if with_note and peak <= 1e-4:
        raise ValueError(f"channel {index} is silent with a MIDI note")
    if not with_note and peak > 1e-7:
        raise ValueError(f"channel {index} produced audio without a MIDI note")


def check_rendered_wav(path: Path, *, with_note: bool) -> None:
    # The CLAP probe's stereo Float32 output uses the canonical RIFF header.
    frame_bytes = struct.calcsize("<ff")
    data_bytes = FRAMES * frame_bytes
    riff = struct.pack("<4sI4s", b"RIFF", 36 + data_bytes, b"WAVE")
    fmt = struct.pack("<4sIHHIIHH", b"fmt ", 16, 3, 2, SAMPLE_RATE,
                      SAMPLE_RATE * frame_bytes, frame_bytes, 32)
    with path.open("rb") as file:
        if file.read(len(riff)) != riff:
            raise ValueError("invalid WAV RIFF header or extent")
        if file.read(len(fmt)) != fmt:
            raise ValueError("expected 48 kHz stereo IEEE Float32 WAV")
        if file.read(8) != struct.pack("<4sI", b"data", data_bytes):
            raise ValueError(f"expected {FRAMES} declared WAV frames")
        samples = file.read(data_bytes + 1)
    if len(samples) != data_bytes:
        raise ValueError(f"expected {FRAMES} complete WAV frames")

    peaks = [0.0, 0.0]
    for frame in struct.iter_unpack("<ff", samples):
        for index, sample in enumerate(frame):
            if not math.isfinite(sample):
                raise ValueError(f"channel {index} contains non-finite samples")
            peaks[index] = max(peaks[index], abs(sample))
    for index, peak in enumerate(peaks):
        check_peak(peak, index, with_note=with_note)


def check_gpu_probe(report: dict, returncode: int, *, disabled: bool = False) -> str:
    if (report["schema"] != "pulp.gpu-probe-result.v1" or
            report["recipe_id"] != STFT_RECIPE):
        raise ValueError("unexpected GPU audio probe report")
    adapter = report["adapter"]
    passes = report["passes"]
    if (not isinstance(passes, list) or len(passes) != len(STFT_STAGES) or
            any(not isinstance(step, dict) or type(step.get("sequence")) is not int or
                step["sequence"] != index or step.get("name") != name
                for index, (step, name) in enumerate(zip(passes, STFT_STAGES)))):
        raise ValueError("GPU audio STFT stages must appear once in recipe order")

    name = adapter.get("name")
    if name is not None and (not isinstance(name, str) or not name.strip()):
        raise ValueError("invalid GPU adapter name")
    authentic = adapter["status"] == "authentic"
    hardware = (authentic and adapter["class"] == "hardware" and
                not any(token in (name or "").lower() for token in SOFTWARE_NAMES))
    software = authentic and adapter["class"] == "software"
    verdict = report["verdict"]

    if verdict == "unavailable" and passes[0]["code"] == "gpu_stft_adapter_unavailable":
        # The producer also emits this receipt after device or pipeline setup fails.
        raise ValueError("GPU audio STFT initialization failed; adapter absence is unconfirmed")

    if (software and not disabled and returncode == 2 and verdict == "unverified" and
            all(step["code"] == STFT_REFUSED_CODE and step["verdict"] == "unverified" and
                step["work_completed"] is False for step in passes)):
        return f"SKIP (UNMEASURED): GPU audio refuses the software adapter ({name or 'unnamed'})"

    # The forced-off control returns before adapter selection or numeric work.
    # It must prove this specific refusal on every stage, even after a hardware pass.
    if disabled:
        if (returncode != 2 or verdict != "unavailable" or
                adapter["status"] != "unavailable" or adapter["class"] != "unknown" or
                type(report["numeric_sample_count"]) is not int or report["numeric_sample_count"] != 0 or
                report.get("artifacts") != [] or
                any(step["code"] != "stft_forced_unavailable" or step["verdict"] != "unavailable" or
                    step["work_completed"] is not False or
                    any(step.get(key) is not None for key in ("expected", "observed", "absolute_error"))
                    for step in passes)):
            raise ValueError("provider-disabled probe did not refuse STFT work")
        return "Provider-disabled STFT rejected as expected (0/4 stages executed)"

    sample_count = report["numeric_sample_count"]
    oracle = passes[-1]
    expected, observed, error = (oracle[key] for key in ("expected", "observed", "absolute_error"))
    if (type(sample_count) is not int or sample_count != STFT_SAMPLES or
            any(type(value) not in (int, float) for value in (expected, observed, error)) or
            expected != 0 or not 0 <= observed <= sys.float_info.max or observed != error):
        raise ValueError("GPU audio STFT has incomplete or inconsistent numeric evidence")

    prepare, *completed = passes
    failure = "GPU audio STFT failed or did not prove hardware work"
    if (prepare["work_completed"] is not True or
            any(step["verdict"] != "pass" or step["work_completed"] is not True or
                step["code"] != code for step, code in zip(completed, STFT_COMPLETED_CODES))):
        raise ValueError(failure)
    if (hardware and returncode == 0 and verdict == "pass" and
            prepare["verdict"] == "pass" and prepare["code"] == "stft_hardware_adapter_prepared"):
        return f"Hardware STFT ({name or 'unnamed adapter'}): 4/4 stages executed, zero skips"
    if (software and returncode == 2 and verdict == "unverified" and
            prepare["verdict"] == "unverified" and prepare["code"] == "stft_adapter_unverified"):
        return f"SKIP (UNMEASURED): software GPU adapter ({name or 'unnamed'}), STFT numerics passed"
    raise ValueError(failure)


def check_gpu_tests(junit: Path) -> None:
    cases = ET.parse(junit).findall(".//testcase")
    if (sorted(case.attrib["name"] for case in cases) != sorted(GPU_TESTS) or
            any(case.get("status") != "run" or
                any(case.find(tag) is not None for tag in ("skipped", "failure", "error"))
                for case in cases)):
        raise ValueError("GPU audio CTest selection had missing, failed or skipped cases")


def ledger_report(junit: Path) -> list[str]:
    """Summarize the ledger's CTest report and name every skipped case.

    A ledger pass means the selected tests passed, and a skipped test passes
    CTest, so the skips are listed where a reader of the run will see them."""
    cases = ET.parse(junit).findall(".//testcase")
    if not cases:
        raise ValueError(f"{junit} records no test cases")
    skipped = sorted(case.attrib["name"] for case in cases
                     if case.get("status") == "notrun" or case.find("skipped") is not None)
    failed = sum(1 for case in cases
                 if any(case.find(tag) is not None for tag in ("failure", "error")))
    summary(f"Vellum-mode ledger: {len(cases)} selected tests, {failed} failed, "
            f"{len(skipped)} skipped")
    for name in skipped:
        summary(f"- skipped: {name}")
    if skipped:
        print(f"::warning::{len(skipped)} ledger tests were skipped; see the job summary")
    return skipped


def target_paths(build: Path) -> tuple[Path, Path, Path, Path]:
    clap, editor, render, cli = (
        Path(line).resolve() for line in
        (build / "pulp-tone-smoke-Release.txt").read_text(encoding="utf-8").splitlines()
    )
    for path in (clap, editor, render, cli):
        if not path.is_file():
            raise ValueError(f"missing smoke target {path}")
    return clap, editor, render, cli


def load_json(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def summary(line: str) -> None:
    print(line, flush=True)
    if destination := os.environ.get("GITHUB_STEP_SUMMARY"):
        with Path(destination).open("a", encoding="utf-8") as output:
            output.write(line + "\n")


def check_product(build: Path, evidence: Path) -> None:
    clap, editor, render, _ = target_paths(build)
    for name in ("note", "no-note"):
        wav = evidence / f"{name}.wav"
        metrics = evidence / f"{name}.json"
        subprocess.run([render, clap, wav, metrics, name], check=True)
        with_note = name == "note"
        check_audio(load_json(metrics), with_note=with_note)
        try:
            check_rendered_wav(wav, with_note=with_note)
        except ValueError as exc:
            raise ValueError(f"{wav.name}: {exc}") from exc
    summary("Audio PASS: finite stereo MIDI render and silent no-note control")

    # The editor launch guard treats CI as headless, even with an Xvfb display.
    editor_env = dict(os.environ)
    editor_env.pop("CI", None)
    png = evidence / "editor.png"
    display = ["xvfb-run", "-a"] if sys.platform.startswith("linux") else []
    subprocess.run([*display, editor, clap, "--editor", png], check=True,
                   env=editor_env)
    subprocess.run([sys.executable, PNG_JUDGE, png], check=True)
    summary("Editor PASS: the CLAP editor captured a non-blank frame")


def round_float32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def float32_rounding_interval(value: float) -> tuple[float, float]:
    bits = struct.unpack("<I", struct.pack("<f", abs(value)))[0]
    predecessor = struct.unpack("<f", struct.pack("<I", max(0, bits - 1)))[0]
    successor = struct.unpack("<f", struct.pack("<I", bits + 1))[0]
    lower = (predecessor + value) * 0.5
    # At the finite limit, use the next value in an unbounded exponent range.
    upper = (value + min(successor, 2.0 ** 128)) * 0.5
    # Midpoint ties round to the even neighbor. Keep only doubles inside the bin.
    if bits & 1:
        lower = math.nextafter(lower, value)
        upper = math.nextafter(upper, value)
    return lower, upper


def check_stft_oracle(report: dict, payload: Path) -> None:
    if report.get("tolerance") != STFT_TOLERANCE:
        raise ValueError("GPU audio STFT receipt has the wrong recipe tolerance")

    def read_bins(name: str) -> tuple[float, ...]:
        with (payload / name).open("rb") as file:
            contents = file.read(STFT_SAMPLES * 4 + 1)
        if len(contents) != STFT_SAMPLES * 4:
            raise ValueError(f"GPU audio STFT has the wrong bin count in {name}")
        return struct.unpack(f"<{STFT_SAMPLES}f", contents)

    reference = read_bins("expected-magnitude.f32")
    observed_magnitudes = read_bins("observed-magnitude.f32")
    errors = read_bins("absolute-error.f32")
    stored_max = max(errors)
    aggregate = report["passes"][-1]["observed"]
    max_bin_minimum = 0.0
    tied_bin_admits_maximum = False
    for index, (expected, observed, error) in enumerate(zip(reference, observed_magnitudes, errors)):
        if not math.isfinite(expected) or expected < 0:
            raise ValueError(f"GPU audio STFT bin {index} has an invalid expected magnitude")
        if not math.isfinite(observed) or observed < 0:
            raise ValueError(f"GPU audio STFT bin {index} has an invalid observed magnitude")
        expected_lower, expected_upper = float32_rounding_interval(expected)
        # Round the product outward to cover both fused and separate recipe arithmetic.
        relative = math.nextafter(STFT_TOLERANCE["relative"] * expected_upper, math.inf)
        allowed = STFT_TOLERANCE["absolute"] + relative
        # Rounding is monotonic, so an in-tolerance error cannot round any higher.
        if not 0 <= error <= round_float32(allowed):
            raise ValueError(f"GPU audio STFT bin {index} exceeds the recipe tolerance")
        # The producer computes in double and rounds each of the three artifacts separately.
        observed_lower, observed_upper = float32_rounding_interval(observed)
        error_lower, error_upper = float32_rounding_interval(error)
        difference_lower = max(0.0, observed_lower - expected_upper, expected_lower - observed_upper)
        difference_upper = max(observed_upper - expected_lower, expected_upper - observed_lower)
        feasible_lower = max(difference_lower, error_lower)
        feasible_upper = min(difference_upper, error_upper)
        if feasible_upper < feasible_lower:
            raise ValueError(f"GPU audio STFT bin {index} error disagrees with its magnitudes")
        max_bin_minimum = max(max_bin_minimum, feasible_lower)
        if error == stored_max and feasible_lower <= aggregate <= min(feasible_upper, allowed):
            tied_bin_admits_maximum = True

    # The receipt's magnitude pass requires at least one exact magnitude above 1e-6.
    _, observed_upper = float32_rounding_interval(max(observed_magnitudes))
    if observed_upper <= 1e-6:
        raise ValueError("GPU audio STFT observed magnitudes contradict the finite, nonzero receipt")

    # The recipe takes the maximum of the same errors it serializes per bin.
    if (aggregate > float.fromhex("0x1.fffffep127") or
            round_float32(aggregate) != stored_max):
        raise ValueError("GPU audio STFT receipt disagrees with the per-bin errors")
    if aggregate < max_bin_minimum:
        raise ValueError("GPU audio STFT receipt maximum is below the minimum feasible per-bin error")
    if not tied_bin_admits_maximum:
        raise ValueError("GPU audio STFT receipt maximum contradicts every tied bin's magnitudes or recipe tolerance")


def run_gpu_probe(cli: Path, destination: Path, *, disabled: bool = False) -> str:
    destination.mkdir()
    env = dict(os.environ)
    if disabled:
        env["PULP_GPU_AUDIO_FORCE"] = "unavailable"
    receipt = destination / "receipt.json"
    payload = destination / "payload"
    with receipt.open("wb") as output:
        run = subprocess.run(
            [cli, "gpu", "probe", "--recipe", STFT_RECIPE,
             "--artifacts", payload, "--json"],
            stdout=output, env=env,
        )
    report = load_json(receipt)
    verdict = check_gpu_probe(report, run.returncode, disabled=disabled)
    # A refused adapter did no work, so there are no numbers to check.
    if not disabled and report["passes"][0]["code"] != STFT_REFUSED_CODE:
        check_stft_oracle(report, payload)
    return verdict


def check_gpu(build: Path, evidence: Path) -> None:
    _, _, _, cli = target_paths(build)
    verdict = run_gpu_probe(cli, evidence / "gpu-stft")
    summary(verdict)
    if verdict.startswith("SKIP"):
        return
    summary(run_gpu_probe(cli, evidence / "gpu-stft-disabled", disabled=True))
    subprocess.run(
        ["bash", "tools/ci/governed-build.sh", "cmake", "--build", build, "--config", "Release",
         "--target", "pulp-test-group-core-gpu-audio-private",
         "pulp-test-group-core-gpu-audio-signal"],
        check=True,
    )
    junit = evidence / "gpu-ctest.xml"
    # CTest uses an extended POSIX regex.
    pattern = "^(" + "|".join(case.replace("(", r"\(").replace(")", r"\)")
                             for case in GPU_TESTS) + ")$"
    subprocess.run(
        ["ctest", "--test-dir", build, "-C", "Release", "--output-on-failure",
         "--no-tests=error", "--output-junit", junit, "-R", pattern],
        check=True, env={**os.environ, "PULP_REQUIRE_GPU_ADAPTER": "1",
                         "PULP_SMOKE_REQUIRE_HARDWARE_CONVOLVER": "1"},
    )
    check_gpu_tests(junit)
    summary(f"GPU audio PASS: {len(GPU_TESTS)}/{len(GPU_TESTS)} CTest cases ran, zero skips")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("select-platform")
    preflight = commands.add_parser("preflight")
    preflight.add_argument("platform", choices=PLATFORMS)
    artifact = commands.add_parser("artifact-sdk")
    artifact.add_argument("root", type=Path)
    artifact.add_argument("platform", choices=PLATFORMS)
    artifact.add_argument("run_sha")
    producer = commands.add_parser("producer-run")
    producer.add_argument("run", type=Path)
    producer.add_argument("artifacts", type=Path)
    producer.add_argument("platform", choices=PLATFORMS)
    producer.add_argument("run_id")
    report = commands.add_parser("ledger-report")
    report.add_argument("junit", type=Path)
    for command in ("product", "gpu"):
        step = commands.add_parser(command)
        step.add_argument("build", type=Path)
        step.add_argument("evidence", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "select-platform":
            select_platform()
        elif args.command == "preflight":
            return check_preflight(args.platform)
        elif args.command == "artifact-sdk":
            check_artifact(args.root, args.platform, args.run_sha)
        elif args.command == "producer-run":
            check_producer(args.run, args.artifacts, args.platform, args.run_id)
        elif args.command == "ledger-report":
            ledger_report(args.junit)
        else:
            check = check_product if args.command == "product" else check_gpu
            check(args.build, args.evidence.resolve())
    except (ValueError, TypeError, KeyError, OSError, subprocess.CalledProcessError, ET.ParseError) as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
