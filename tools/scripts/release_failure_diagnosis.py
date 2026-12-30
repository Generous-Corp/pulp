#!/usr/bin/env python3
"""Turn a failed release job into an incident entry an agent can act on.

The release reconciler (`release_reconcile.py`) owns the single release
incident issue. A line such as "failing leg: CLI windows-arm64 › Fetch Skia
binaries" says WHERE a release broke but not WHY or what to change, so every
reader has to open the run, scroll the log, and rediscover the fix. This module
reads the failing job's log once and produces:

  - the first meaningful error line (not the generic "exit code 1"),
  - a cause class, and
  - for the classes it recognises, the exact fix and how to verify it.

Everything here is pure (log text and file text in, values out) so the cases
are unit-testable against recorded logs without the GitHub API. The one piece of
live evidence — the digest the upstream release asset carries NOW — is fetched
by the caller and passed in.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field

# Lines the runner prints around every failure. They say a step failed, which
# the step conclusion already told us, and never why.
_GENERIC_ERRORS = (
    re.compile(r"^##\[error\]Process completed with exit code \d+\.?$"),
    re.compile(r"^##\[error\]The operation was canceled\.?$"),
)
_TIMESTAMP = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?Z\s?")
_ERRORISH = re.compile(
    r"(^##\[error\])|(^ERROR\b)|(^error\b)|(\berror(?: C\d{4})?:)|(^FAIL(?:ED)?\b)|(^CMake Error\b)|(Traceback \(most recent call last\))"
    # A shell's own refusal carries no "error" token: `./setup.sh: line 789:
    # unzip: command not found` is the whole explanation when a runner image
    # drops a tool.
    r"|(: command not found$)",
    re.IGNORECASE,
)
_ERROR_LINE_LIMIT = 300
# Color codes the runner leaves on echoed shell lines (`ESC[36;1m ... ESC[0m`).
_ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
# The trace of a step that prints a workflow error: `echo "::error::..."`.
_ECHOED_ERROR = re.compile(r"\becho\b.*::error")

# fetch_skia_for_release.py prints these when a pinned archive's bytes do not
# hash to the pin. The url line is printed on stdout and can land after the
# stderr ERROR block in the merged log, so each field is matched independently.
_DIGEST_MISMATCH = re.compile(r"ERROR: sha256 mismatch")
_EXPECTED = re.compile(r"^\s*expected:\s*([0-9a-f]{64})\s*$", re.MULTILINE)
_ACTUAL = re.compile(r"^\s*actual:\s*([0-9a-f]{64})\s*$", re.MULTILINE)
_URL = re.compile(r"^\s*url:\s*(https://github\.com/\S+)\s*$", re.MULTILINE)
_RELEASE_ASSET_URL = re.compile(
    r"^https://github\.com/([^/]+/[^/]+)/releases/download/(.+)/([^/]+)$"
)
_DISPATCH_GUARD = "Dispatch must run on the tag it publishes"
# Bash's refusal when a script calls a program the runner does not have:
# `./setup.sh: line 789: unzip: command not found`.
_COMMAND_NOT_FOUND = re.compile(r"^(?:(\S+): )?(?:line (\d+): )?([^\s:]+): command not found$")

DIGEST_MISMATCH = "pinned-asset digest mismatch"
PINNED_REVISION = "pinned-revision mismatch"
COMPILE_ERROR = "compile error"
DISPATCH_REF = "re-dispatch from the wrong ref"
MISSING_TOOL = "tool missing from the runner image"
UNCLASSIFIED = "unclassified"

PIN_FILE = "tools/deps/manifest.json"

# Archives whose msvc-toolchain.json is known broken but which were accepted
# deliberately, keyed by (repo, release tag, asset, sha256). The provenance
# rule ("do not repin to an archive with unknown/error provenance") still holds
# for every other archive; an entry here only stops the incident from telling
# an agent to undo an accepted pin. Each entry says why it was accepted.
PROVENANCE_EXCEPTIONS: dict[tuple[str, str, str, str], str] = {
    (
        "danielraffel/skia-builder",
        "chrome/m153",
        "skia-build-win-arm64-gpu-release.zip",
        "18e57481e84992fecccbc4ac0f8f283c4a68d90d7978a61ce2e68f21dd34a9c7",
    ): (
        "Documented exception: this is the chrome/m153 win-arm64 archive pinned "
        "by Pulp PR 10170 (sha256 "
        "18e57481e84992fecccbc4ac0f8f283c4a68d90d7978a61ce2e68f21dd34a9c7). Its "
        "msvc-toolchain.json is known broken (toolset and SDK `unknown`, "
        "clang-cl version `error: no input files`); its contents were verified "
        "by archive comparison instead; and it is Skia 37c5ad6a, not the release "
        "lock's 8b8c3872. That also holds for the old pin: both arm64 uploads "
        "built 37c5ad6a (`built_skia` in the resolve-skia logs of skia-builder "
        "runs 37596862943 and 38178800952; finding: "
        "https://github.com/danielraffel/skia-builder/pull/32#issuecomment-6135800920). "
        "Keep this pin — do not revert PR 10170 over the provenance file. The "
        "provenance rule still applies to any other archive."
    ),
}


def strip_timestamp(line: str) -> str:
    return _ANSI.sub("", _TIMESTAMP.sub("", line.rstrip("\r\n")))


def _scan_errors(lines: list[str]) -> tuple[str, str]:
    """(first specific error line, first generic runner error line)."""
    fallback = ""
    for line in lines:
        if not line or not _ERRORISH.search(line):
            continue
        # `echo "::error::..."` in a shell trace is a command, not an error.
        # The runner echoes the script source before running it, so the same
        # message appears once as the command and once as the real `##[error]`.
        if line.startswith(("echo ", "+ echo")) or _ECHOED_ERROR.search(line):
            continue
        if any(p.match(line) for p in _GENERIC_ERRORS):
            fallback = fallback or line
            continue
        return line, fallback
    return "", fallback


def failing_step_lines(lines: list[str]) -> list[str]:
    """The lines of the step that failed, or [] if the log has no such marker.

    The runner prints `##[group]Run <command>` at the start of every step and
    `##[error]Process completed with exit code N` when one fails, so the failing
    step is the last group opened before the first exit-code error.
    """
    end = next(
        (i for i, line in enumerate(lines) if _GENERIC_ERRORS[0].match(line)), None
    )
    if end is None:
        return []
    start = next(
        (i for i in range(end, -1, -1) if lines[i].startswith("##[group]Run ")), 0
    )
    return lines[start:end + 1]


def missing_tool(log_text: str) -> str | None:
    """The failing step's terminal `<tool>: command not found` line, or None.

    The refusal must be the LAST thing the failing step printed before the
    runner's exit marker, because that is what a `set -e` script dies on. A
    refusal earlier in the step (an optional-tool probe the script handled, or
    an earlier step's) followed by other output is not why it stopped.
    """
    lines = [strip_timestamp(raw).strip() for raw in log_text.splitlines()]
    step = failing_step_lines(lines)
    if not step:
        return None
    last = _last_output_line(step)
    return last[:_ERROR_LINE_LIMIT] if _COMMAND_NOT_FOUND.match(last) else None


def failing_step_error(log_text: str) -> str:
    """The first specific error inside the failing step, or "".

    Stricter than `first_error_line`: no whole-log fallback. When the step has
    no exit-code marker (runner lost, timeout, cancellation) or no specific
    line, there is no evidence of what failed, and an earlier step's
    error-shaped line (the apt dbus warning every Linux job prints) must not
    stand in for it. Used where two failures are compared for identity.
    """
    lines = [strip_timestamp(raw).strip() for raw in log_text.splitlines()]
    return _scan_errors(failing_step_lines(lines))[0][:_ERROR_LINE_LIMIT]


def _header_close(lines: list[str], start: int) -> int | None:
    """Index of the `##[endgroup]` closing the header opened at `start`."""
    for j in range(start + 1, len(lines)):
        if lines[j].startswith("##[endgroup]"):
            return j
        if lines[j].startswith("##[group]"):
            return None
    return None


def _without_step_sources(lines: list[str]) -> list[str]:
    """`lines` minus the script source the runner echoes before each step.

    Every step opens with `##[group]Run <command>`, then the step's whole script,
    shell and environment, then `##[endgroup]`. That block is code, not output:
    a heredoc containing `raise SystemExit(f"::error::...")` reads as an error
    there even though the step that holds it succeeded.

    A header with no closing `##[endgroup]` before the next group opens (a
    truncated or hand-written log) is kept: without its close there is no
    telling where the source ends.
    """
    out: list[str] = []
    i = 0
    while i < len(lines):
        if lines[i].startswith("##[group]Run "):
            close = _header_close(lines, i)
            if close is not None:
                i = close + 1
                continue
        out.append(lines[i])
        i += 1
    return out


def _last_output_line(step: list[str]) -> str:
    """The last line the failing step printed before the runner's exit marker.

    When nothing in the step is error-shaped, the command's final words are
    still the best evidence of why it stopped: a `set -e` script dies right
    after the line that failed.
    """
    for line in reversed(_without_step_sources(step)):
        if line and not line.startswith("##["):
            return line
    return ""


def first_error_line(log_text: str) -> str:
    """Return the first line that says what went wrong, or "".

    The failing step is searched first: an earlier step can print an
    error-shaped line and still succeed (a dbus warning during apt setup sits
    thousands of lines before the packager's real refusal). When the failing
    step is known but prints nothing error-shaped, its last output line is the
    answer; the rest of the log belongs to steps that succeeded and is never
    searched. Generic runner lines ("Process completed with exit code 1") are
    used only when nothing more specific exists, because they are always
    present and never actionable.
    """
    lines = [strip_timestamp(raw).strip() for raw in log_text.splitlines()]
    step = failing_step_lines(lines)
    if step:
        specific, fallback = _scan_errors(_without_step_sources(step))
        if specific:
            return specific[:_ERROR_LINE_LIMIT]
        return (_last_output_line(step) or fallback)[:_ERROR_LINE_LIMIT]
    specific, fallback = _scan_errors(_without_step_sources(lines))
    return (specific or fallback)[:_ERROR_LINE_LIMIT]


@dataclass(frozen=True)
class AssetPin:
    """Where a pinned release asset lives in the pin file, and what it pins."""

    key: str
    url: str
    line: int          # 1-based line of the `"sha256":` entry
    pinned: str        # the digest the pin file currently holds


def find_pin(manifest_text: str, url: str) -> AssetPin | None:
    """Locate the `release_assets` entry whose url is `url`.

    Line numbers come from the text, not a JSON round-trip, because the point
    is to tell a reader which line to edit.
    """
    lines = manifest_text.splitlines()
    url_needle = f'"url": "{url}"'
    for index, line in enumerate(lines):
        if url_needle not in line:
            continue
        key = ""
        for back in range(index - 1, max(index - 4, -1), -1):
            m = re.match(r'\s*"([^"]+)":\s*\{\s*$', lines[back])
            if m:
                key = m.group(1)
                break
        for fwd in range(index + 1, min(index + 4, len(lines))):
            m = re.search(r'"sha256":\s*"([0-9a-f]{64})"', lines[fwd])
            if m:
                return AssetPin(key=key, url=url, line=fwd + 1, pinned=m.group(1))
    return None


def release_asset_coordinates(url: str) -> tuple[str, str, str] | None:
    """Split a release download url into (owner/repo, tag, asset name)."""
    m = _RELEASE_ASSET_URL.match(url)
    return (m.group(1), m.group(2), m.group(3)) if m else None


@dataclass(frozen=True)
class Diagnosis:
    """One failed release job, explained."""

    workflow: str
    tag: str
    run_url: str
    job: str
    step: str
    first_error: str
    cause: str
    fix: tuple[str, ...] = ()
    verify: tuple[str, ...] = ()
    details: dict = field(default_factory=dict)

    @property
    def tag_immutable(self) -> bool:
        """Can no re-run of this tag succeed?

        A digest mismatch is tag-immutable only when the upstream asset itself
        now carries the digest the run observed: then the pin frozen in the
        tag's tree names bytes that no longer exist, and every re-run fails the
        same way. Without that confirmation a mismatch could be a truncated
        download, which a re-run can fix.
        """
        if self.cause == MISSING_TOOL:
            return True
        return self.cause == DIGEST_MISMATCH and bool(
            self.details.get("upstream_confirms")
        )

    def render(self) -> list[str]:
        """Markdown lines, indented to sit under an incident bullet."""
        out = [
            f"  - **Workflow:** {self.workflow} — [run]({self.run_url})",
            f"  - **Failing job › step:** `{self.job}` › `{self.step}`",
            f"  - **First error:** `{self.first_error or '(none: the job log was empty or could not be fetched; the reconciler run names the fetch error)'}`",
            f"  - **Cause class:** {self.cause}",
        ]
        if self.fix:
            out.append("  - **Fix:**")
            out.extend(f"    {i}. {step}" for i, step in enumerate(self.fix, 1))
        if self.verify:
            out.append("  - **Verify:**")
            out.extend(f"    - {step}" for step in self.verify)
        return out


def diagnose(
    *,
    workflow: str,
    tag: str,
    run_url: str,
    job: str,
    step: str,
    log_text: str,
    manifest_text: str = "",
    upstream_digest: str | None = None,
) -> Diagnosis:
    """Explain one failed job. `upstream_digest` is the asset's live digest."""
    first = first_error_line(log_text)
    base = dict(workflow=workflow, tag=tag, run_url=run_url, job=job, step=step,
                first_error=first)

    if _DIGEST_MISMATCH.search(log_text):
        return _digest_mismatch(base, log_text, manifest_text, upstream_digest)

    if step == _DISPATCH_GUARD or "Refusing to publish" in log_text:
        return Diagnosis(
            **base,
            cause=DISPATCH_REF,
            fix=(
                f"Re-dispatch with the tag as the ref: `gh workflow run "
                f"{_workflow_file(workflow)} --ref {tag} -f version={tag}`. "
                "A dispatch from `main` is refused because its provenance would "
                "not name the tag commit.",
                "If the tag's own workflow is broken, cut a new tag from the "
                "fixed `main` instead.",
            ),
            verify=(f"The re-dispatched run passes `{_DISPATCH_GUARD}`.",),
        )

    if "does not match pinned revision" in log_text:
        return Diagnosis(
            **base,
            cause=PINNED_REVISION,
            fix=(
                "A pinned runtime revision no longer matches what the tag's tree "
                "records. Update the pin on `main` (see the first error for the "
                "dependency) and cut a new patch tag — the tag is immutable.",
            ),
            verify=("The next SDK tag's `Release CLI` run passes this step.",),
        )

    # Classified from the step's terminal line, the same evidence the
    # reconciler's circuit uses, so a handled probe never reads as the cause.
    missing = _COMMAND_NOT_FOUND.match(missing_tool(log_text) or "")
    if missing:
        script, line, tool = missing.groups()
        where = f" (`{script}` line {line})" if script and line else ""
        return Diagnosis(
            **base,
            cause=MISSING_TOOL,
            fix=(
                f"The runner image no longer provides `{tool}`{where}. Hosted "
                "images change without a Pulp commit, so re-running the tag "
                "cannot help while the image stays as it is.",
                f"On `main`, make the script work without `{tool}` (or install "
                "it in the workflow before the step), then cut a new tag: the "
                "tag's own script is frozen.",
            ),
            verify=(f"The next SDK tag's `{workflow}` run passes `{step}`.",),
        )

    if re.search(r"error C[2-9]\d{3}:|:\d+:\d+: error:", log_text):
        return Diagnosis(
            **base,
            cause=COMPILE_ERROR,
            fix=(
                "Fix the source named in the first error on `main` and cut a new "
                "patch tag; the tag's sources are immutable, so re-running it "
                "cannot help.",
            ),
            verify=("The next SDK tag's `Release CLI` run passes this job.",),
        )

    return Diagnosis(
        **base,
        cause=UNCLASSIFIED,
        fix=(
            "Open the run, read the failing step around the first error, and "
            "decide whether it is transient (re-run the failed jobs) or a "
            "property of the tag (fix on `main`, cut a new tag).",
        ),
        verify=(f"A later `{workflow}` run for {tag} or a newer tag succeeds.",),
    )


def _workflow_file(workflow: str) -> str:
    return {"Release CLI": "release-cli.yml",
            "Sign and Release": "sign-and-release.yml"}.get(workflow, workflow)


def _digest_mismatch(
    base: dict, log_text: str, manifest_text: str, upstream_digest: str | None
) -> Diagnosis:
    log_text = "\n".join(strip_timestamp(line) for line in log_text.splitlines())
    expected = _EXPECTED.search(log_text)
    actual = _ACTUAL.search(log_text)
    url_m = _URL.search(log_text)
    old = expected.group(1) if expected else "(not in log)"
    new = actual.group(1) if actual else "(not in log)"
    url = url_m.group(1) if url_m else ""
    pin = find_pin(manifest_text, url) if url and manifest_text else None
    coords = release_asset_coordinates(url) if url else None
    upstream_confirms = bool(upstream_digest and actual and upstream_digest == new)

    details = {"pinned": old, "observed": new, "url": url,
               "upstream_digest": upstream_digest or "",
               "upstream_confirms": upstream_confirms}
    fix: list[str] = []
    if pin:
        details.update(pin_file=PIN_FILE, pin_line=pin.line, pin_key=pin.key)
        location = f"`{PIN_FILE}` line {pin.line} (release_assets `{pin.key}`)"
        if pin.pinned == new:
            fix.append(
                f"`main` already pins the new digest at {location}; the failed "
                f"tag froze the old pin. Cut a new patch tag from `main`."
            )
        else:
            fix.append(
                f"Pin to change: {location}: `{pin.pinned}` → `{new}` (the "
                f"tag pinned `{old}`)."
            )
    else:
        fix.append(
            f"Pin to change: the `sha256` next to `{url or 'the asset url'}` in "
            f"`{PIN_FILE}`: `{old}` → `{new}`."
        )

    if coords:
        repo, rel_tag, asset = coords
        api = f"repos/{repo}/releases/tags/{rel_tag}"
        status = (
            f"confirmed: the upstream asset now carries `sha256:{upstream_digest}`"
            if upstream_confirms
            else (f"NOT confirmed: the upstream asset carries `sha256:{upstream_digest}`, "
                  "not the observed digest — suspect a corrupt or truncated download "
                  "and re-run before repinning")
            if upstream_digest
            else "upstream digest not checked"
        )
        fix.insert(0, (
            f"Provenance check BEFORE repinning ({status}): "
            f"`gh api {api} --jq '.assets[]|select(.name==\"{asset}\")|{{digest,updated_at}}'` "
            f"must print `sha256:{new}`; read the release notes "
            f"(`gh api {api} --jq .body`) for an asset-replacement entry naming the "
            f"old and new digest and why the bytes changed."
        ))
        exception = PROVENANCE_EXCEPTIONS.get((repo, rel_tag, asset, new))
        if exception:
            details["provenance_exception"] = True
            fix.insert(1, exception)
        elif "-win-" in asset:
            fix.insert(1, (
                f"Windows archive: `gh release download {rel_tag} --repo {repo} "
                f"--pattern {asset}` then `unzip -p {asset} 'build/*/msvc-toolchain.json'` "
                "— the toolset, SDK and compiler versions must be real values, with "
                "no `unknown` and no `error`. Do not repin to an archive whose "
                "provenance is broken."
            ))
    fix.append(
        "Land the repin on `main` and cut a new patch tag: the failed tag's pin "
        "is frozen in its tree, so re-dispatching it cannot succeed."
    )
    return Diagnosis(
        **base,
        cause=DIGEST_MISMATCH,
        fix=tuple(fix),
        verify=(
            f"The next SDK tag's `Release CLI` run passes `{base['job']} › {base['step']}` "
            "and publishes; this incident then closes once that tag supersedes the failed one.",
        ),
        details=details,
    )
