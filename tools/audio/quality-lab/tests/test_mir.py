"""MIR structural oracle (aubio, opt-in, license-fenced) — advisory cross-check."""
from __future__ import annotations

import os
import stat
import subprocess
import sys

import pytest

from quality_lab import mir


def test_aubio_skips_when_env_unset(monkeypatch):
    """With no PULP_AUBIO_BIN, the oracle SKIPS gracefully — never errors, never a gate."""
    monkeypatch.delenv(mir.AUBIO_ENV, raising=False)
    r = mir.run_aubio("ref.wav", "cand.wav")
    assert r["status"] == "skipped"
    assert r["onset_count_delta"] is None
    assert r["role"] == "onset_count_cross_check"
    assert "not set" in r["reason"]


def test_aubio_skips_when_binary_missing(monkeypatch):
    monkeypatch.setenv(mir.AUBIO_ENV, "/nonexistent/aubio-binary-xyz")
    r = mir.run_aubio("ref.wav", "cand.wav")
    assert r["status"] == "skipped" and "not found" in r["reason"]


def test_count_onsets():
    # One event time (seconds) per line; blank lines ignored.
    assert mir.count_onsets("0.125000\n0.500000\n1.024000\n") == 3
    assert mir.count_onsets("") == 0
    assert mir.count_onsets("\n\n") == 0


@pytest.mark.parametrize("line", [
    "aubio 0.4.9",
    "read 128 frames at 44100Hz",
    "error at 0.500000",
    "0.500000 0.9",
    "-1.0",
    "nan",
    "inf",
    "1e3",
    "1_0",
    "0,5",
])
def test_count_onsets_refuses_a_line_that_is_not_a_time(line):
    with pytest.raises(ValueError):
        mir.count_onsets(f"0.125000\n{line}\n")


TIMES_3 = "0.10\n0.20\n0.30\n"
TIMES_5 = "0.10\n0.20\n0.30\n0.40\n0.50\n"


@pytest.fixture
def wavs(tmp_path):
    """Two files that exist. The fake tool never reads them."""
    paths = [tmp_path / "ref.wav", tmp_path / "cand.wav"]
    for path in paths:
        path.write_bytes(b"RIFF")
    return [str(path) for path in paths]


@pytest.fixture
def fake_tool(monkeypatch):
    """Answers each file with (exit code, stdout, stderr) without starting a process, so
    these cases also run on Windows. Returns the list of files it was asked about."""
    def install(ref, cand):
        asked = []

        def run(argv, **_kwargs):
            asked.append(argv[-1])
            code, out, err = cand if "cand" in os.path.basename(argv[-1]) else ref
            return subprocess.CompletedProcess(argv, code, out, err)

        monkeypatch.setenv(mir.AUBIO_ENV, sys.executable)
        monkeypatch.setattr(mir.subprocess, "run", run)
        return asked
    return install


def _assert_error(r, *needles):
    assert r["status"] == "error"
    assert (r["onsets_ref"], r["onsets_cand"], r["onset_count_delta"]) == (None, None, None)
    for needle in needles:
        assert needle in r["reason"], r["reason"]


def test_a_crash_on_both_files_is_an_error_not_agreement(fake_tool, wavs):
    """Two crashes both print nothing. Counting that as 0 and 0 would report a delta of
    0: the tool agreeing that nothing changed when it never analysed either file."""
    fake_tool((1, "", "cannot load numpy"), (1, "", "cannot load numpy"))
    _assert_error(mir.run_aubio(*wavs), "reference", "exited 1", "cannot load numpy")


def test_a_crash_on_the_candidate_alone_is_an_error(fake_tool, wavs):
    fake_tool((0, TIMES_3, ""), (1, "", ""))
    _assert_error(mir.run_aubio(*wavs), "candidate", "exited 1")


def test_death_by_signal_after_partial_output_is_an_error(fake_tool, wavs):
    fake_tool((-11, TIMES_3, ""), (-11, TIMES_3, ""))
    _assert_error(mir.run_aubio(*wavs), "reference", "exited -11")


def test_a_usage_banner_with_a_clean_exit_is_an_error(fake_tool, wavs):
    banner = "aubio 0.4.9\nusage: aubio onset [-i] 2 args\n"
    fake_tool((0, banner, ""), (0, banner, ""))
    _assert_error(mir.run_aubio(*wavs), "reference", "unexpected line")


def test_a_timeout_is_an_error(monkeypatch, wavs):
    def run(argv, **kwargs):
        raise subprocess.TimeoutExpired(argv, kwargs["timeout"])

    monkeypatch.setenv(mir.AUBIO_ENV, sys.executable)
    monkeypatch.setattr(mir.subprocess, "run", run)
    _assert_error(mir.run_aubio(*wavs), "reference", "timeout")


@pytest.mark.parametrize("missing", [0, 1])
def test_a_missing_file_is_an_error_and_starts_nothing(fake_tool, wavs, missing):
    asked = fake_tool((0, "", ""), (0, "", ""))
    os.remove(wavs[missing])
    _assert_error(mir.run_aubio(*wavs), ("reference", "candidate")[missing], "no such file")
    assert asked == []


def test_no_onsets_is_a_valid_answer(fake_tool, wavs):
    """The counterpart of the crash case: a clean exit with no output is a real zero."""
    fake_tool((0, "", ""), (0, "", ""))
    r = mir.run_aubio(*wavs)
    assert r["status"] == "ok"
    assert (r["onsets_ref"], r["onsets_cand"], r["onset_count_delta"]) == (0, 0, 0)


def test_counts_use_stdout_only(fake_tool, wavs):
    fake_tool((0, TIMES_3.replace("\n", "\r\n") + "\n", "read 44100 frames"),
              (0, TIMES_5, "read 48000 frames"))
    r = mir.run_aubio(*wavs)
    assert r["status"] == "ok" and r["advisory"] is True
    assert (r["onsets_ref"], r["onsets_cand"], r["onset_count_delta"]) == (3, 5, 2)


@pytest.mark.skipif(os.name == "nt", reason="the stub is a shell script")
@pytest.mark.parametrize("exit_code", [0, 1])
def test_a_real_process_is_read_the_same_way(monkeypatch, tmp_path, wavs, exit_code):
    stub = tmp_path / "aubio_stub.sh"
    stub.write_text(
        "#!/bin/sh\n"
        '[ "$1" = onset ] || exit 2\n'
        'case "$2" in\n'
        '  *cand*) printf "0.10\\n0.20\\n0.30\\n0.40\\n0.50\\n" ;;\n'
        '  *)      printf "0.10\\n0.20\\n0.30\\n" ;;\n'
        "esac\n"
        f"exit {exit_code}\n",
        encoding="utf-8",
    )
    stub.chmod(stub.stat().st_mode | stat.S_IXUSR)
    monkeypatch.setenv(mir.AUBIO_ENV, str(stub))
    r = mir.run_aubio(*wavs)
    if exit_code:
        _assert_error(r, "reference", "exited 1")
    else:
        assert r["status"] == "ok" and r["onset_count_delta"] == 2


def test_evaluate_returns_aubio_entry(monkeypatch):
    monkeypatch.delenv(mir.AUBIO_ENV, raising=False)
    results = mir.evaluate("ref.wav", "cand.wav")
    assert [r["tool"] for r in results] == ["aubio"]
    assert results[0]["status"] == "skipped"
