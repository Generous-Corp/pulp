#!/usr/bin/env python3
"""Require completed GPU-audio work from the native WebGpuConvolver CTests."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from ctest_nonruns import CTestTree, catch2_skip, read_report

EXPECTED = {
    "WebGpuConvolver matches the blocking GpuConvolver": 16,
    "WebGpuConvolver delivers pipelined blocks in order": 3,
}
DISPATCH = re.compile(r"PULP_GPU_AUDIO_DISPATCHES ([0-9]{1,9}) of ([0-9]{1,9})")
DISABLED = "PULP_GPU_AUDIO_PROVIDER_DISABLED"


def evaluate(junit, returncode):
    suite = ET.fromstring(read_report(junit), parser=ET.XMLParser(target=CTestTree()))
    cases = suite.findall("testcase")
    if (suite.tag != "testsuite" or suite.get("tests") != str(len(EXPECTED))
            or sorted(case.get("name", "") for case in cases) != sorted(EXPECTED)):
        raise ValueError("CTest did not report the exact GPU-audio test roster")

    rows = {}
    for case in cases:
        name = case.attrib["name"]
        output = (case.findtext("system-out") or "").splitlines()
        dispatches = [match.groups() for line in output if (match := DISPATCH.fullmatch(line))]
        expected = EXPECTED[name]
        completed = 0
        reason = ""
        disabled = False
        status = case.get("status")
        if status == "notrun" and case.find("skipped") is not None and not dispatches:
            verdict = "UNMEASURED"
            reason, _ = catch2_skip(output)
            reason = reason or case.find("skipped").get("message", "skipped")
            disabled = output.count(DISABLED) == 1
        elif (status == "run" and dispatches == [(str(expected), str(expected))]
              and not any(case.find(tag) is not None for tag in ("failure", "error", "skipped"))
              and DISABLED not in output):
            verdict = "PASS"
            completed = expected
        else:
            verdict = "FAIL"
            reason = "CTest failure or missing, incomplete, or contradictory dispatch evidence"
        rows[name] = dict(verdict=verdict, completed=completed, expected=expected,
                          reason=reason, provider_disabled=disabled)

    passed = sum(row["verdict"] == "PASS" for row in rows.values())
    verdict = "PASS"
    if returncode != 0 or any(row["verdict"] == "FAIL" for row in rows.values()):
        verdict = "FAIL"
    elif passed != len(EXPECTED):
        verdict = "UNMEASURED"
    return dict(verdict=verdict, executed_tests=passed, expected_tests=len(EXPECTED),
                completed_dispatch_blocks=sum(row["completed"] for row in rows.values()),
                expected_dispatch_blocks=sum(EXPECTED.values()), ctest_exit=returncode, tests=rows)


def run_ctest(args, junit, *, disabled):
    env = os.environ.copy()
    env.pop("PULP_GPU_AUDIO_FORCE", None)
    if disabled:
        env["PULP_GPU_AUDIO_FORCE"] = "unavailable"
    regex = "^(" + "|".join(map(re.escape, EXPECTED)) + ")$"
    command = [args.ctest, "--test-dir", str(args.build_dir), "--no-tests=error",
               "--output-junit", str(junit), "--timeout", "120", "-R", regex]
    if args.config:
        command += ["-C", args.config]
    result = subprocess.run(command, env=env, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=300)
    try:
        return evaluate(junit, result.returncode)
    except (OSError, ValueError, ET.ParseError) as error:
        return dict(verdict="FAIL", reason=str(error), ctest_exit=result.returncode,
                    ctest_output=result.stdout + result.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--config", help="CTest configuration for multi-config builds")
    parser.add_argument("--ctest", default="ctest")
    parser.add_argument("--receipt", type=Path, required=True)
    args = parser.parse_args()

    receipt = dict(schema="pulp.gpu-audio-dispatch-gate.v1", verdict="FAIL")
    try:
        with tempfile.TemporaryDirectory() as tmp:
            hardware = run_ctest(args, Path(tmp) / "hardware.xml", disabled=False)
            receipt.update(hardware=hardware, verdict=hardware["verdict"])
            if hardware["verdict"] == "PASS":
                receipt["verdict"] = "FAIL"
                control = run_ctest(args, Path(tmp) / "disabled.xml", disabled=True)
                receipt["provider_disabled_control"] = control
                # Ordinary skips remain UNMEASURED. Only the deliberate refusal
                # from the real acquisition seam proves this control.
                if (control["verdict"] == "UNMEASURED"
                        and all(row["provider_disabled"] for row in control["tests"].values())):
                    receipt["verdict"] = "PASS"
    except (OSError, subprocess.TimeoutExpired) as error:
        receipt.update(verdict="FAIL", reason=str(error))

    args.receipt.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    hardware = receipt.get("hardware", {})
    print(f"{receipt['verdict']}: executed {hardware.get('executed_tests', 0)} of {len(EXPECTED)} tests; "
          f"completed {hardware.get('completed_dispatch_blocks', 0)} of {sum(EXPECTED.values())} dispatch blocks")
    return {"PASS": 0, "FAIL": 1, "UNMEASURED": 2}[receipt["verdict"]]


if __name__ == "__main__":
    raise SystemExit(main())
