#!/usr/bin/env python3
"""Prove pre-push gates survive saturated nonblocking caller output."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
PREPUSH = ROOT / ".githooks/pre-push"
GATE_OUTPUT_HELPER = ROOT / ".githooks/lib/gate-output.sh"


def fill_nonblocking_pipe(write_fd: int) -> None:
    os.set_blocking(write_fd, False)
    payload = b"x" * 65_536
    while True:
        try:
            os.write(write_fd, payload)
        except BlockingIOError:
            return


def check_a_slow_reader_gets_the_whole_log() -> int:
    """A nonblocking pipe holds 64 KB; the lines after that, with the failure's name, must arrive too."""
    read_fd, write_fd = os.pipe()
    os.set_blocking(write_fd, False)
    script = """
set -u
PREPUSH_GATE_LOG_DIR="$(mktemp -d)"
trap 'rm -rf -- "$PREPUSH_GATE_LOG_DIR"' EXIT
source "$1"
fail=0
run_gate_captured "$2" "$3" || prepush_fail
prepush_print_failed_gates
"""
    with tempfile.TemporaryDirectory(prefix="pulp-prepush-slow-") as temp:
        gate = Path(temp) / "long_gate.py"
        gate.write_text(
            "for i in range(4000):\n    print(i, 'x' * 80)\n"
            "print('The following tests FAILED:')\nprint('gate: FAILED: the last test')\n"
            "raise SystemExit(1)\n", encoding="utf-8")
        with open(read_fd, "rb") as reader:
            process = subprocess.Popen(
                ("bash", "-c", script, "slow-reader-test", str(GATE_OUTPUT_HELPER), sys.executable, str(gate)),
                stdout=subprocess.DEVNULL, stderr=write_fd)
            os.close(write_fd)
            time.sleep(1)
            output = reader.read().decode("utf-8")
        process.wait(timeout=30)
    if "\n3999 x" not in output or "\ngate: FAILED: the last test\n" not in output:
        print(f"FAIL: a slow reader got only {len(output)} characters of the gate's log", file=sys.stderr)
        return 1
    if "long_gate.py (exit 1): gate: FAILED: the last test" not in output:
        print("FAIL: the summary quotes CTest's heading, not the failed test\n" + output[-300:], file=sys.stderr)
        return 1
    return 0


def check_deps_audit_failure_is_visible() -> int:
    """The hook must show the deps audit's output when it fails, not discard it."""
    source = PREPUSH.read_text(encoding="utf-8")
    start = source.index('DEPS_AUDIT="$ROOT/tools/deps/audit.py"')
    block = source[start:source.index("# Codecov config drift", start)]
    with tempfile.TemporaryDirectory(prefix="pulp-prepush-deps-") as temp:
        fake = Path(temp) / "audit.py"
        fake.write_text(
            "import sys\nprint('unreadable (network/TLS): CERTIFICATE_VERIFY_FAILED')\n"
            "sys.exit(1)\n", encoding="utf-8")
        script = (
            'prepush_fail() { echo "FAILED:$1" >&2; }\n'
            f'ROOT=/nonexistent; PYTHON="{sys.executable}"\n'
            + block.replace('DEPS_AUDIT="$ROOT/tools/deps/audit.py"', f'DEPS_AUDIT="{fake}"', 1)
        )
        result = subprocess.run(("bash", "-c", script), capture_output=True, text=True, encoding="utf-8",
                                check=False, timeout=10)
    if "CERTIFICATE_VERIFY_FAILED" not in result.stderr or "FAILED:deps audit" not in result.stderr:
        print("FAIL: deps-audit failure output is hidden from the pre-push user\n"
              + result.stderr, file=sys.stderr)
        return 1
    if "attribution drift" in result.stderr:
        print("FAIL: deps-audit failure is mislabelled as attribution drift", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    rc = check_deps_audit_failure_is_visible() or check_a_slow_reader_gets_the_whole_log()
    if rc:
        return rc
    prepush_source = PREPUSH.read_text(encoding="utf-8")
    helper_source = GATE_OUTPUT_HELPER.read_text(encoding="utf-8")
    if 'source "$ROOT/.githooks/lib/gate-output.sh"' not in prepush_source:
        print("FAIL: pre-push does not source the gate-output helper", file=sys.stderr)
        return 1
    if '"$@" >"$gate_log" 2>&1' not in helper_source:
        print("FAIL: gate output is not captured to a regular file", file=sys.stderr)
        return 1
    if '_prepush_replay "$gate_log" || true' not in helper_source:
        print("FAIL: diagnostic replay can override gate status", file=sys.stderr)
        return 1
    # The full diff-cover run must go through the capture helper, and its exit
    # status must be kept: 4 is a loud starved-host skip, anything else nonzero
    # is a failure.
    captured_diff_cover = any(
        line.strip().startswith(("if ! run_gate_captured ", "run_gate_captured "))
        and 'bash "$DIFF_COVER_SH"' in line
        and (line.strip().endswith("; then") or line.strip().endswith("|| _diff_cover_rc=$?"))
        for line in prepush_source.splitlines()
    )
    if not captured_diff_cover:
        print("FAIL: slow diff-cover output bypasses gate capture", file=sys.stderr)
        return 1
    if 'changed=$(git diff --name-only "$BASE...HEAD"' in prepush_source:
        print("FAIL: stale outer diff filter can bypass compare-ref refresh", file=sys.stderr)
        return 1

    # The hook validates checked-out HEAD. Git may ask it to push another local
    # ref, so prove the pushed-ref contract fails closed before any source gate
    # can accidentally authorize the wrong commit.
    with tempfile.TemporaryDirectory(prefix="pulp-prepush-refs-") as temp:
        repo = Path(temp)
        (repo / ".githooks" / "lib").mkdir(parents=True)
        shutil.copy2(GATE_OUTPUT_HELPER, repo / ".githooks" / "lib" / "gate-output.sh")

        def git(*args: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                ("git", *args),
                cwd=repo,
                text=True,
                capture_output=True,
                check=True,
            )

        git("init", "-q")
        git("config", "user.name", "Pulp Pre-push Test")
        git("config", "user.email", "prepush-test@example.invalid")
        (repo / "fixture.txt").write_text("first\n", encoding="utf-8")
        git("add", "fixture.txt")
        git("commit", "-qm", "first")
        prior = git("rev-parse", "HEAD").stdout.strip()
        (repo / "fixture.txt").write_text("second\n", encoding="utf-8")
        git("commit", "-qam", "second")
        head = git("rev-parse", "HEAD").stdout.strip()
        zeros = "0" * 40

        def run_hook(update_records: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                ("bash", str(PREPUSH)),
                cwd=repo,
                input=update_records,
                text=True,
                capture_output=True,
                check=False,
                timeout=10,
                env={**os.environ, "PULP_SKIP_PR_BATCH_ADVICE": "1"},
            )

        exact = run_hook(f"refs/heads/main {head} refs/heads/main {prior}\n")
        if exact.returncode != 0:
            print("FAIL: exact checked-out HEAD push was refused", file=sys.stderr)
            return 1

        mismatched = run_hook(
            f"refs/heads/prior {prior} refs/heads/prior {zeros}\n"
        )
        if mismatched.returncode == 0 or "check out that branch" not in mismatched.stderr:
            print("FAIL: non-HEAD branch push did not fail closed", file=sys.stderr)
            return 1

        multi_ref = run_hook(
            f"refs/heads/main {head} refs/heads/main {prior}\n"
            f"refs/heads/prior {prior} refs/heads/prior {zeros}\n"
        )
        if multi_ref.returncode == 0:
            print("FAIL: mixed-commit multi-ref push did not fail closed", file=sys.stderr)
            return 1

        tag_only = run_hook(
            f"refs/tags/v-test {prior} refs/tags/v-test {zeros}\n"
        )
        if tag_only.returncode != 0:
            print("FAIL: tag-only push was refused", file=sys.stderr)
            return 1

        notes_only = run_hook(
            f"refs/notes/commits {prior} refs/notes/commits {zeros}\n"
        )
        if notes_only.returncode != 0:
            print("FAIL: notes-only push was refused", file=sys.stderr)
            return 1

        deletion = run_hook(
            f"(delete) {zeros} refs/heads/old {prior}\n"
        )
        if deletion.returncode != 0:
            print("FAIL: branch deletion was refused", file=sys.stderr)
            return 1

        # A SHA-256 repository sends the deletion's zero ID at 64 hex.
        deletion_sha256 = run_hook(
            f"(delete) {'0' * 64} refs/heads/old {prior}\n"
        )
        if deletion_sha256.returncode != 0:
            print("FAIL: SHA-256 branch deletion was refused", file=sys.stderr)
            return 1

        custom_exact = run_hook(
            f"refs/heads/main {head} refs/review/topic {zeros}\n"
        )
        if custom_exact.returncode != 0:
            print("FAIL: exact-HEAD custom source ref was refused", file=sys.stderr)
            return 1

        custom_mismatched = run_hook(
            f"refs/heads/prior {prior} refs/review/topic {zeros}\n"
        )
        if custom_mismatched.returncode == 0 or "check out that branch" not in custom_mismatched.stderr:
            print("FAIL: non-HEAD custom source ref did not fail closed", file=sys.stderr)
            return 1

        truncated = run_hook(f"refs/heads/main {head}\n")
        if truncated.returncode == 0 or "malformed pushed-ref record" not in truncated.stderr:
            print("FAIL: truncated pushed-ref input did not fail closed", file=sys.stderr)
            return 1

        extra_field = run_hook(
            f"refs/heads/main {head} refs/heads/main {prior} unexpected\n"
        )
        if extra_field.returncode == 0 or "malformed pushed-ref record" not in extra_field.stderr:
            print("FAIL: pushed-ref input with extra fields did not fail closed", file=sys.stderr)
            return 1

    read_fd, write_fd = os.pipe()
    try:
        fill_nonblocking_pipe(write_fd)
        script = """
set -u
PREPUSH_GATE_LOG_DIR="$(mktemp -d)"
trap 'rm -rf -- "$PREPUSH_GATE_LOG_DIR"' EXIT
source "$1"
run_gate_captured "$2" -c \
  'import sys; print("healthy gate diagnostic", file=sys.stderr)'
"""
        result = subprocess.run(
            (
                "bash",
                "-c",
                script,
                "gate-output-test",
                str(GATE_OUTPUT_HELPER),
                sys.executable,
            ),
            stdout=subprocess.DEVNULL,
            stderr=write_fd,
            check=False,
            timeout=30,
        )
        if result.returncode != 0:
            print(
                "FAIL: captured healthy gate failed with a saturated "
                f"nonblocking stderr (exit {result.returncode})",
                file=sys.stderr,
            )
            return 1

        failing = subprocess.run(
            (
                "bash",
                "-c",
                script.replace(
                    "'import sys; print(\"healthy gate diagnostic\", file=sys.stderr)'",
                    "'import sys; print(\"failing gate diagnostic\", file=sys.stderr); sys.exit(7)'",
                ),
                "gate-output-test",
                str(GATE_OUTPUT_HELPER),
                sys.executable,
            ),
            stdout=subprocess.DEVNULL,
            stderr=write_fd,
            check=False,
            timeout=30,
        )
        if failing.returncode != 7:
            print(
                f"FAIL: captured failing gate returned {failing.returncode}, expected 7",
                file=sys.stderr,
            )
            return 1
    finally:
        os.close(write_fd)
        os.close(read_fd)

    with tempfile.TemporaryDirectory(prefix="pulp-prepush-output-test-") as temp:
        gate_dir = Path(temp) / "gates"
        normal_script = f"""
set -u
PREPUSH_GATE_LOG_DIR={str(gate_dir)!r}
mkdir -p "$PREPUSH_GATE_LOG_DIR"
trap 'rm -rf -- "$PREPUSH_GATE_LOG_DIR"' EXIT
source "$1"
run_gate_captured "$2" -c \
  'import sys; print("replayed diagnostic", file=sys.stderr)'
"""
        normal = subprocess.run(
            (
                "bash",
                "-c",
                normal_script,
                "gate-output-test",
                str(GATE_OUTPUT_HELPER),
                sys.executable,
            ),
            text=True,
            capture_output=True,
            check=False,
            timeout=10,
        )
        if normal.returncode != 0 or "replayed diagnostic" not in normal.stderr:
            print("FAIL: normal gate diagnostics were not replayed", file=sys.stderr)
            return 1
        if gate_dir.exists():
            print("FAIL: captured gate logs were not cleaned on exit", file=sys.stderr)
            return 1

    # A failing gate must be NAMED in the closing summary, not only buried in
    # the replayed output above it.
    with tempfile.TemporaryDirectory(prefix="pulp-prepush-summary-test-") as temp:
        gate_dir = Path(temp) / "gates"
        noisy = Path(temp) / "format_changed_stub.py"
        noisy.write_text(
            "import sys\n"
            "for i in range(300):\n"
            "    print(f'ok: gate {i} passed', file=sys.stderr)\n"
            "print('format_changed: touched lines are not clang-format clean', file=sys.stderr)\n"
            "print('  Fix: tools/scripts/format_changed.sh', file=sys.stderr)\n"
            "sys.exit(1)\n",
            encoding="utf-8",
        )
        quiet = Path(temp) / "skipped_lane_stub.py"
        quiet.write_text("import sys\nsys.exit(4)\n", encoding="utf-8")
        summary_script = f"""
set -u
PREPUSH_GATE_LOG_DIR={str(gate_dir)!r}
mkdir -p "$PREPUSH_GATE_LOG_DIR"
trap 'rm -rf -- "$PREPUSH_GATE_LOG_DIR"' EXIT
source "$1"
fail=0
run_gate_captured "$2" "$3"; rc=$?
[ "$rc" -eq 0 ] || prepush_fail
# A gate that exits non-zero but that the hook does not treat as a failure
# (a skipped lane) is not named: the hook never calls prepush_fail for it.
run_gate_captured "$2" "$4"; rc=$?
echo "fail=$fail"
prepush_print_failed_gates
"""
        summary = subprocess.run(
            ("bash", "-c", summary_script, "gate-output-test", str(GATE_OUTPUT_HELPER),
             sys.executable, str(noisy), str(quiet)),
            text=True, encoding="utf-8", capture_output=True, check=False, timeout=30,
        )
        tail = summary.stderr.splitlines()[-4:]
        if "fail=1" not in summary.stdout:
            print("FAIL: prepush_fail did not mark the push as failing", file=sys.stderr)
            return 1
        if not any("FAILED GATE(S)" in line for line in tail + summary.stderr.splitlines()[-6:]):
            print("FAIL: the closing summary does not list the failed gates", file=sys.stderr)
            return 1
        named = [line for line in summary.stderr.splitlines()
                 if line.startswith("[pre-push]   - ")]
        if len(named) != 1 or "format_changed_stub.py (exit 1)" not in named[0] \
                or "not clang-format clean" not in named[0] \
                or "Fix: tools/scripts/format_changed.sh" not in named[0]:
            print(f"FAIL: summary did not name the failing gate and why: {named!r}", file=sys.stderr)
            return 1
        if "skipped_lane_stub" in "".join(named):
            print("FAIL: a gate the hook did not fail was named as failed", file=sys.stderr)
            return 1
        # The summary is the LAST thing printed, so it is not 300 lines up.
        if summary.stderr.splitlines().index(named[0]) < len(summary.stderr.splitlines()) - 4:
            print("FAIL: the failed-gate summary is not at the end of the output", file=sys.stderr)
            return 1

    # No bare `fail=1` may remain in the hook: every failure site goes through
    # prepush_fail so it is named. A new one added the old way would bring the
    # unnamed "gate failure(s) above" verdict back.
    bare = [line for line in prepush_source.splitlines()
            if "fail=1" in line.replace("diff_cover_failed=1", "").replace("compat_flip_failed=1", "")
            and not line.lstrip().startswith("#")]
    if bare:
        print(f"FAIL: pre-push has failure sites that bypass prepush_fail: {bare[:3]!r}", file=sys.stderr)
        return 1

    print("prepush-gate-output: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
