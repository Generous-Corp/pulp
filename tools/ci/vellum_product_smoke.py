#!/usr/bin/env python3
"""Run the hosted PulpTone CLAP smoke and preserve its evidence."""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
PNG_JUDGE = ROOT / "test/fixtures/create_templates_in_tree/png_colors.py"
PLATFORMS = ("windows-x64", "windows-arm64", "linux-x64", "linux-arm64")
FRAMES = 24000
STFT_RECIPE = "gpu-audio.stft.v1"
GPU_TESTS = (
    "GpuConvolver matches direct convolution",
    "GpuStft analyze magnitude matches CPU windowed FFT",
    "GpuStft analyze/synthesize overlap-add reconstructs (COLA)",
)
SOFTWARE_NAMES = ("warp", "basic render", "llvmpipe", "lavapipe", "swiftshader")


def require_sdk(lock: dict, platform: str) -> None:
    sdk = lock["vellum"].get("sdk", {}).get(platform)
    if not sdk:
        raise ValueError(
            f"{platform}: configure blocked. The Vellum platform closure and "
            f"renderer lock must produce a Vellum SDK pinned for {platform} in pulp.lock."
        )


def check_audio(metrics: dict, *, with_note: bool) -> None:
    channels = metrics["channels"]
    if (metrics["schema"] != "pulp.audio.summarize.v1" or
            metrics["sample_rate"] != 48000 or metrics["frames"] != FRAMES or
            metrics["num_channels"] != 2 or len(channels) != 2):
        raise ValueError("PulpTone render metrics have the wrong format or extent")
    for index, channel in enumerate(channels):
        if channel["nan_samples"] != 0 or channel["inf_samples"] != 0:
            raise ValueError(f"channel {index} contains non-finite samples")
        peak = channel["peak"]
        if not math.isfinite(peak) or peak < 0:
            raise ValueError(f"channel {index} has an invalid peak")
        if with_note and peak <= 1e-4:
            raise ValueError(f"channel {index} is silent with a MIDI note")
        if not with_note and peak > 1e-7:
            raise ValueError(f"channel {index} produced audio without a MIDI note")


def check_gpu_probe(report: dict, returncode: int, *, disabled: bool = False) -> str:
    if (report["schema"] != "pulp.gpu-probe-result.v1" or
            report["recipe_id"] != STFT_RECIPE):
        raise ValueError("unexpected GPU audio probe report")
    adapter = report["adapter"]
    passes = report["passes"]
    if len(passes) != 4:
        raise ValueError("incomplete GPU audio probe report")
    name = adapter.get("name") or ""
    software = adapter["class"] == "software" or any(
        token in name.lower() for token in SOFTWARE_NAMES
    )
    hardware = (adapter["status"] == "authentic" and adapter["class"] == "hardware"
                and not software)
    if disabled:
        if (not hardware or returncode != 1 or report["verdict"] != "fail" or
                passes[0]["code"] != "stft_window_mismatch" or
                any(step["work_completed"] is not False for step in passes)):
            raise ValueError("provider-disabled probe did not refuse STFT work")
        return "Provider-disabled STFT rejected as expected (0/4 stages executed)"
    if returncode == 2 and all(step["work_completed"] is False for step in passes):
        if (software and report["verdict"] == "unverified" and
                all(step["verdict"] == "unverified" and step["code"] == "stft_adapter_unverified"
                    for step in passes)):
            return f"SKIP (UNMEASURED): software GPU adapter ({name or 'unnamed'})"
        if (adapter["status"] == "unavailable" and report["verdict"] == "unavailable" and
                all(step["verdict"] == "unavailable" and step["code"] == "gpu_stft_adapter_unavailable"
                    for step in passes)):
            return "SKIP (UNMEASURED): Dawn could not acquire an adapter"
    if (not hardware or returncode != 0 or report["verdict"] != "pass" or
            any(step["verdict"] != "pass" or step["work_completed"] is not True
                for step in passes)):
        raise ValueError("GPU audio STFT failed or did not prove hardware work")
    return f"Hardware STFT ({name or 'unnamed adapter'}): 4/4 stages executed, zero skips"


def check_gpu_tests(junit: Path) -> None:
    cases = ET.parse(junit).findall(".//testcase")
    if (sorted(case.attrib["name"] for case in cases) != sorted(GPU_TESTS) or
            any(case.get("status") != "run" or
                any(case.find(tag) is not None for tag in ("skipped", "failure", "error"))
                for case in cases)):
        raise ValueError("GPU audio CTest selection had missing, failed or skipped cases")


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
        if wav.stat().st_size == 0:
            raise ValueError(f"{name}: missing audio data")
        check_audio(load_json(metrics), with_note=name == "note")
    summary("Audio PASS: finite stereo MIDI render and silent no-note control")

    # The editor refuses CI mode. Override it only in the isolated test host.
    png = evidence / "editor.png"
    display = ["xvfb-run", "-a"] if sys.platform.startswith("linux") else []
    subprocess.run([*display, editor, clap, "--editor", png], check=True,
                   env={**os.environ, "CI": "0"})
    subprocess.run([sys.executable, PNG_JUDGE, png], check=True)
    summary("Editor PASS: the CLAP editor captured a non-blank frame")


def run_gpu_probe(cli: Path, destination: Path, *, disabled: bool = False) -> str:
    destination.mkdir()
    env = dict(os.environ)
    if disabled:
        env["PULP_GPU_AUDIO_FORCE"] = "unavailable"
    receipt = destination / "receipt.json"
    with receipt.open("wb") as output:
        run = subprocess.run(
            [cli, "gpu", "probe", "--recipe", STFT_RECIPE,
             "--artifacts", destination / "payload", "--json"],
            stdout=output, env=env,
        )
    return check_gpu_probe(load_json(receipt), run.returncode, disabled=disabled)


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
        check=True, env={**os.environ, "PULP_REQUIRE_GPU_ADAPTER": "1"},
    )
    check_gpu_tests(junit)
    summary(f"GPU audio PASS: {len(GPU_TESTS)}/{len(GPU_TESTS)} CTest cases ran, zero skips")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    sdk = commands.add_parser("sdk")
    sdk.add_argument("platform", choices=PLATFORMS)
    for command in ("product", "gpu"):
        step = commands.add_parser(command)
        step.add_argument("build", type=Path)
        step.add_argument("evidence", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "sdk":
            require_sdk(load_json(ROOT / "pulp.lock"), args.platform)
        else:
            check = check_product if args.command == "product" else check_gpu
            check(args.build, args.evidence.resolve())
    except (ValueError, TypeError, KeyError, OSError, subprocess.CalledProcessError, ET.ParseError) as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
