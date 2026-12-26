"""MIR structural oracles (opt-in, license-fenced): advisory cross-checks, NOT metrics.

This is a *separate* layer from `perceptual.py`. Those tools are full-reference
perceptual **quality** predictors (a MOS/ODG scalar: "is it worse overall?"). aubio is a
feature **extractor** (onset / beat / pitch / MFCC): it produces structural features,
not a quality score, so it does not belong beside ViSQOL/PEAQ. Its value here is an
INDEPENDENT count of the hits in each file: a changed count hints that hits were lost,
doubled or merged.

A count says nothing about WHEN the hits land. Hits that all move by a few milliseconds
leave it unchanged, so a delta of 0 is not evidence about timing and does not validate
the `onset_drift` detector.

It is **advisory, never a gate, never a committed baseline** (a GPL/dev-local oracle must
never become required validation evidence). Same license fence as Layer B: reached ONLY
across a process boundary, ONLY via `PULP_AUBIO_BIN`, no bundling/import/auto-download,
and `skipped` when absent (always in public CI).

`PULP_AUBIO_BIN` is expected to be the aubio multi-tool binary; this adapter invokes its
`onset` subcommand (`aubio onset <file>`) on the reference and the candidate. The parser
has been checked against stub programs only, not a real aubio. aubio is GPL-3.0 and
developer-supplied only.
"""
from __future__ import annotations

import os
import re
import subprocess
from typing import Any

from .external_tools import resolve_env_binary

AUBIO_ENV = "PULP_AUBIO_BIN"
# One time in seconds and nothing else. `float()` alone would also take nan, inf and 1e3.
_ONSET_TIME = re.compile(r"[0-9]+(\.[0-9]+)?")


def _resolve(env_var: str) -> tuple[str | None, str]:
    return resolve_env_binary(env_var, "MIR oracle")


def count_onsets(text: str) -> int:
    """Count the onset times in the tool's stdout: one time in seconds per line, blank
    lines ignored. Raises `ValueError` on any other line, so a banner or an error message
    is never counted as a hit. Empty output is a real answer: no onsets."""
    n = 0
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        if not _ONSET_TIME.fullmatch(line):
            raise ValueError(f"unexpected line on stdout: {line[:80]!r}")
        n += 1
    return n


def _aubio_onsets(binary: str, wav: str, timeout_s: float) -> int:
    proc = subprocess.run(
        [binary, "onset", wav],
        capture_output=True, text=True, timeout=timeout_s,
    )
    if proc.returncode != 0:
        # Any stdout is partial and must not be counted: two failed runs would
        # otherwise read as "same onsets in both files".
        tail = [ln for ln in proc.stderr.strip().splitlines() if ln][-3:]
        detail = f"; stderr: {' | '.join(tail)}" if tail else ""
        raise RuntimeError(f"exited {proc.returncode}{detail}")
    return count_onsets(proc.stdout)


def run_aubio(reference_wav: str, candidate_wav: str, timeout_s: float = 180.0) -> dict[str, Any]:
    """Independent onset-count cross-check via aubio (`PULP_AUBIO_BIN`). Advisory.

    `skipped`: the tool is not installed, so nothing ran. `error`: it ran and gave no
    usable answer for one of the files, or a file is missing. In both cases the counts and
    the delta are None. Only `ok` carries numbers, and a nonzero delta is a hint to
    investigate, never a verdict."""
    base = {"tool": "aubio", "role": "onset_count_cross_check",
            "onsets_ref": None, "onsets_cand": None, "onset_count_delta": None}
    binary, reason = _resolve(AUBIO_ENV)
    if binary is None:
        return {**base, "status": "skipped", "reason": reason}
    for which, wav in (("reference", reference_wav), ("candidate", candidate_wav)):
        if not os.path.isfile(wav):
            return {**base, "status": "error", "reason": f"{which}: no such file: {wav}"}
    counts = []
    for which, wav in (("reference", reference_wav), ("candidate", candidate_wav)):
        try:
            counts.append(_aubio_onsets(binary, wav, timeout_s))
        except subprocess.TimeoutExpired:
            return {**base, "status": "error", "reason": f"{which}: timeout"}
        except Exception as exc:  # never let an opt-in tool break the run
            return {**base, "status": "error", "reason": f"{which}: {exc}"}
    return {**base, "status": "ok", "advisory": True,
            "onsets_ref": counts[0], "onsets_cand": counts[1],
            "onset_count_delta": counts[1] - counts[0]}


def evaluate(reference_wav: str, candidate_wav: str) -> list[dict[str, Any]]:
    """All available MIR structural oracles for a (reference, candidate) WAV pair.
    Advisory; each entry degrades to `skipped` independently when its tool isn't
    installed. These are cross-checks, not quality metrics or gates."""
    return [run_aubio(reference_wav, candidate_wav)]
