#!/usr/bin/env python3
"""Receipt mode of the Vellum freeze check: no silent drift from the last export.

Vellum's mirror is a copy of named Pulp files at one Pulp commit, recorded in
an export receipt. Until Pulp's copy of those files is frozen, a Pulp change to
one of them either reaches Vellum on the next re-export or it does not, and
nothing in the diff says which. This check makes that a recorded decision.

A pinned copy of the newest receipt lives under ``PIN_DIRECTORY``. A change
fails when it modifies, adds or deletes an exported path, changes a path a
generated export input is produced from, or adds any file under a directory
that holds exported source, unless an event added by the same change covers
the path and states ``vellum_inherits`` explicitly. Three event kinds count:

- a change event (``.github/vellum-change-events/``) covers the paths of the
  transferred slices it names;
- an expansion-watch event (``.github/vellum-expansion-watch-events/``) covers
  the paths its capability families select;
- an export event (``EXPORT_EVENT_DIRECTORY``) covers the exact paths it lists.
  It is the only vehicle for an exported path that is in neither a transferred
  slice nor a watch family.

Two events that state different values for one path conflict, and the check
fails. The one way to settle a conflict is an export event that names the
earlier export event it corrects in ``supersedes``: for the paths it lists, the
superseded event's value no longer counts and the correcting event's value
does. It may list only paths every superseded event lists, so it corrects a
recorded decision and cannot claim a path nobody decided.

Paths the pin lists as frozen owe no inheritance decision, because a frozen
path is not edited in Pulp at all: its authoritative copy is Vellum's. A change
to a frozen path fails unless a change event added by the same change covers it
through its transferred slice with disposition ``framework-backport`` (bringing
a named Vellum commit back) or ``emergency-exception``. A ``pulp-only`` change
event does not unfreeze a path.

Once Vellum transfers an export's units to its native ``framework/`` root
(the rename and ownership flip), there is no later re-export: nothing carries
a Pulp edit to Vellum again. ``TRANSFER_PATH`` records that transfer: the
Vellum pull request and transfer record it is keyed to, and the exact Pulp
paths transferred. While it is present at the base, ``vellum_inherits: true``
is refused for every path receipt mode judges, whatever made it owe a
decision (an exported path of the pinned receipt, a generated-input producer,
or a file under an exported source directory), and on any event covering a
frozen path; the pinned receipt and the transfer's export may differ, and
neither is re-exported. ``vellum_inherits: false`` records a Pulp-only edit;
a change Vellum needs is made first in Vellum's ``framework/``. The record
cannot be removed or edited once it lands, and where a Vellum reader is
available, ``transfer_copy_problems`` proves it equals Vellum's transfer record
at the immutable ``framework_commit``, a commit on Vellum's main.

While the transfer is in effect, ``vellum_inherits: false`` is a claim about
Vellum, and the check makes the claim answerable instead of taking a rationale's
word for it:

- An added ``false`` export event states where Vellum stands in a structured
  field, ``vellum_needs_basis``. ``"vellum_ref"`` takes a ``vellum_ref``: the
  Vellum issue tracking the port, ``Generous-Corp/vellum#<n>``, or the Vellum
  commit that already has the change, ``Generous-Corp/vellum@<sha>``; the
  trusted lane proves the ref. ``"not_applicable"`` takes no ref and a
  ``vellum_needs_reason`` for the reviewer. The reason is never parsed for a
  claim: a free-text classifier cannot tell "Vellum is unaffected" from
  "Vellum will ship it", so the claim lives in the basis and a reviewer reads
  the reason.
- An event decides the commits it was written for, not every later edit of its
  paths. Each non-merge commit in the change that touches a path an added
  export event decides must be the commit that adds that event or be listed in
  its ``covers_commits``. A later commit that changes the same file again needs
  its own look: list it after re-checking the claim, or add another event.
  Merge commits are skipped, so merging main costs nothing. Pulp lands pull
  requests as merge commits, so the SHAs an event lists stay valid on main.
- An added change or expansion-watch event's ``false`` no longer decides a
  path; the path reads as missing until an export event decides it, because
  only an export event carries the claim and the commit list.

``claim_ref_problems`` proves, where a Vellum reader is available, that each
commit ref is on Vellum's main and each issue ref is a Vellum issue.

The pin, the receipt copy and the slice map are always read at the BASE
commit, so a change cannot exempt itself by editing them; a re-pin takes effect
for the changes after it. Events are read at the head commit, since they are
the change's own statements.

``receipt_copy_problems`` proves each pinned copy is Vellum's receipt: its Git
blob id must equal the one Vellum's main serves for ``receipt_source``. It needs
a Vellum reader, so only the trusted lanes run it.
"""

from __future__ import annotations

import dataclasses
import datetime as dt
import hashlib
import json
import pathlib
import posixpath
import re
import subprocess
import sys
from typing import Any, Callable, Iterable

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import vellum_expansion_watch_check as watch  # noqa: E402  (needs the path insert)


PIN_DIRECTORY = ".github/vellum-export-receipt"
PIN_PATH = f"{PIN_DIRECTORY}/pin.json"
TRANSFER_PATH = f"{PIN_DIRECTORY}/framework-transfer.json"
TRANSFER_KEYS = {
    "schema_version", "framework_repository", "framework_pull_request", "transfer_record",
    "transfer_record_sha256", "framework_commit", "export_id", "pulp_sha", "transferred_paths",
}
EXPORT_EVENT_DIRECTORY = ".github/vellum-export-events"
CHANGE_EVENT_DIRECTORY = ".github/vellum-change-events"
WATCH_EVENT_DIRECTORY = ".github/vellum-expansion-watch-events"
MAP_PATH = ".github/vellum-ownership.json"
RECEIPT_SCHEMA = "pulp.vellum.export-receipt.v2"
PULP_REPOSITORY = "Generous-Corp/pulp"
FRAMEWORK_REPOSITORY = "Generous-Corp/vellum"
EXPORT_ID_RE = re.compile(r"^[0-9]{8}-[0-9a-f]{12}$")
EVENT_ID_RE = re.compile(r"^[0-9]{8}-[a-z0-9][a-z0-9-]{2,79}$")
SHA40_RE = re.compile(r"^([0-9a-f]{64}|[0-9a-f]{40})$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
# Where Vellum stands on a change Pulp keeps: the issue tracking its port, or
# the Vellum commit that already has it.
VELLUM_REF_RE = re.compile(r"^Generous-Corp/vellum(?:#([1-9][0-9]{0,6})|@((?:[0-9a-f]{64}|[0-9a-f]{40})))$")
MIN_REASON_CHARS = 24
MAX_EVENT_BYTES = 32 * 1024
# Where an added false export event says Vellum stands. The claim is this
# field, never the reason text.
VELLUM_NEEDS_BASES = ("vellum_ref", "not_applicable")
CLAIM_KEYS = ("vellum_needs_basis", "vellum_ref", "vellum_needs_reason")
# The issues endpoint answers for Vellum's own issues with this repository URL.
VELLUM_REPOSITORY_URL = "https://api.github.com/repos/Generous-Corp/vellum"


def export_claim_problem(event: dict) -> str | None:
    """Why an export event's Vellum claim fields are malformed, or None.

    The receipt gate and the preflight that writes export events both ask
    this, so an event the preflight writes is one the gate accepts. Field
    presence decides, so an explicit null counts as present. Whether a false
    event must carry a claim at all depends on the transfer, which the caller
    judges.
    """
    if "vellum_needs" in event:
        return ('vellum_needs is no longer read; state vellum_needs_basis: '
                '"not_applicable" with a vellum_needs_reason, or "vellum_ref" with a vellum_ref')
    if not any(key in event for key in CLAIM_KEYS):
        return None
    if "vellum_needs_basis" not in event:
        return ('vellum_ref and vellum_needs_reason need a vellum_needs_basis of '
                '"vellum_ref" or "not_applicable"')
    basis = event["vellum_needs_basis"]
    if basis == "vellum_ref":
        if "vellum_needs_reason" in event:
            return 'vellum_needs_basis "vellum_ref" takes a vellum_ref, not a vellum_needs_reason'
        ref = event.get("vellum_ref")
        if not isinstance(ref, str) or not VELLUM_REF_RE.fullmatch(ref):
            return ('vellum_needs_basis "vellum_ref" needs a vellum_ref of '
                    'Generous-Corp/vellum#<issue> or Generous-Corp/vellum@<40-or-64-hex commit>')
        return None
    if basis == "not_applicable":
        if "vellum_ref" in event:
            return 'vellum_needs_basis "not_applicable" takes no vellum_ref, not even null'
        reason = event.get("vellum_needs_reason")
        if (not isinstance(reason, str) or len(reason.strip()) < MIN_REASON_CHARS
                or reason.lstrip().startswith("<")):
            return ('vellum_needs_basis "not_applicable" needs a vellum_needs_reason saying '
                    f'why Vellum needs nothing (at least {MIN_REASON_CHARS} characters, '
                    'not a <placeholder>)')
        return None
    return f'vellum_needs_basis must be "vellum_ref" or "not_applicable", not {basis!r}'


# The one command that repairs an added export event after main re-pins the
# receipt or merges an event that decides the same paths.
REPIN_COMMAND = (
    "python3 tools/scripts/vellum_receipt_drift.py --repin-events && "
    "git commit -am 'chore(vellum): re-pin export events to the pinned receipt'"
)
# The change-event dispositions that may touch a frozen path.
FROZEN_EDIT_DISPOSITIONS = frozenset({"framework-backport", "emergency-exception"})
MAX_RECEIPT_BYTES = 8 * 1024 * 1024
# A directory holding an exported file with one of these suffixes is a source
# directory of an exported target: a file added anywhere under it is compiled
# into, generated into, or shipped beside that target.
SOURCE_SUFFIXES = frozenset({
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc", ".inl",
    ".ipp", ".m", ".mm", ".js", ".mjs", ".cjs", ".ts", ".tsx", ".jsx",
    ".glsl", ".wgsl", ".sksl", ".metal",
})


class ReceiptDriftError(RuntimeError):
    """The pin, receipt or an event is malformed, or the check cannot run."""


class ReceiptInputError(ReceiptDriftError):
    """A committed input the gate rejects, as opposed to a check that could not run.

    The freeze checker writes a failing report naming it, so a local preflight
    reports the rejection instead of reading an empty report as clean.
    """


@dataclasses.dataclass(frozen=True)
class Pin:
    export_id: str
    receipt_path: str
    receipt_sha256: str
    frozen_paths: tuple[str, ...]


@dataclasses.dataclass(frozen=True)
class Transfer:
    export_id: str
    paths: frozenset[str]
    record_sha256: str
    framework_commit: str
    pull_request: int


@dataclasses.dataclass(frozen=True)
class Receipt:
    export_id: str
    pulp_sha: str
    exported: frozenset[str]
    producers: frozenset[str]
    source_dirs: frozenset[str]


def _git(repo: pathlib.Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[bytes]:
    result = subprocess.run(
        ["git", "-C", str(repo), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if check and result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise ReceiptDriftError(f"git {' '.join(args)} failed: {detail}")
    return result


def _blob(repo: pathlib.Path, commit: str, path: str, max_bytes: int) -> bytes | None:
    """The bytes of a regular file at ``commit``; None when absent."""
    listing = _git(repo, "ls-tree", "-z", commit, "--", path).stdout
    if not listing:
        return None
    meta, _, name = listing.rstrip(b"\0").partition(b"\t")
    mode, kind, _ = meta.split(b" ", 2)
    if name.decode("utf-8", errors="replace") != path or kind != b"blob":
        raise ReceiptDriftError(f"{commit[:12]}:{path} is not a file")
    if mode not in (b"100644", b"100755"):
        raise ReceiptDriftError(f"{commit[:12]}:{path} must be a regular file, not mode {mode.decode()}")
    size = int(_git(repo, "cat-file", "-s", f"{commit}:{path}").stdout.strip())
    if size > max_bytes:
        raise ReceiptDriftError(f"{commit[:12]}:{path} exceeds {max_bytes} bytes")
    return _git(repo, "cat-file", "blob", f"{commit}:{path}").stdout


def _strict_json(raw: bytes, where: str) -> Any:
    def pairs(items: list[tuple[str, Any]]) -> dict[str, Any]:
        result: dict[str, Any] = {}
        for key, value in items:
            if key in result:
                raise ReceiptDriftError(f"{where}: duplicate JSON key {key!r}")
            result[key] = value
        return result

    try:
        return json.loads(raw.decode("utf-8"), object_pairs_hook=pairs)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ReceiptDriftError(f"{where}: invalid JSON: {exc}") from exc


def _exact_keys(value: Any, keys: set[str], where: str) -> dict[str, Any]:
    if not isinstance(value, dict) or set(value) != keys:
        actual = set(value) if isinstance(value, dict) else set()
        raise ReceiptDriftError(
            f"{where}: fields differ; missing={sorted(keys - actual)} "
            f"unexpected={sorted(actual - keys)}"
        )
    return value


def _safe_path(value: Any, where: str, *, directory_ok: bool = False) -> str:
    if not isinstance(value, str) or not value:
        raise ReceiptDriftError(f"{where}: expected a repository-relative path")
    body = value[:-1] if directory_ok and value.endswith("/") else value
    parts = body.split("/")
    if (
        value.startswith("/")
        or "\\" in value
        or any(part in {"", ".", ".."} for part in parts)
        or any(marker in value for marker in "*?[]")
    ):
        raise ReceiptDriftError(f"{where}: {value!r} is not one exact repository path")
    return value


def _sorted_unique(value: Any, where: str, *, allow_empty: bool) -> list[Any]:
    if not isinstance(value, list) or (not value and not allow_empty):
        raise ReceiptDriftError(f"{where}: expected a{'n' if allow_empty else ' non-empty'} array")
    if not all(isinstance(item, str) for item in value) or value != sorted(set(value)):
        raise ReceiptDriftError(f"{where}: entries must be sorted, unique strings")
    return value


def parse_pin(raw: bytes) -> Pin:
    value = _exact_keys(
        _strict_json(raw, PIN_PATH),
        {
            "schema_version", "framework_repository", "export_id", "receipt_source",
            "receipt_path", "receipt_sha256", "frozen_paths",
        },
        PIN_PATH,
    )
    if type(value["schema_version"]) is not int or value["schema_version"] != 1:
        raise ReceiptDriftError(f"{PIN_PATH}: schema_version must be 1")
    if value["framework_repository"] != FRAMEWORK_REPOSITORY:
        raise ReceiptDriftError(f"{PIN_PATH}: framework_repository must be {FRAMEWORK_REPOSITORY}")
    export_id = value["export_id"]
    if not isinstance(export_id, str) or not EXPORT_ID_RE.fullmatch(export_id):
        raise ReceiptDriftError(f"{PIN_PATH}: export_id is malformed")
    if value["receipt_source"] != f"provenance/mirror/receipts/{export_id}.json":
        raise ReceiptDriftError(f"{PIN_PATH}: receipt_source must name Vellum's receipt {export_id}")
    if value["receipt_path"] != f"{PIN_DIRECTORY}/{export_id}.json":
        raise ReceiptDriftError(f"{PIN_PATH}: receipt_path must be {PIN_DIRECTORY}/{export_id}.json")
    digest = value["receipt_sha256"]
    if not isinstance(digest, str) or not SHA256_RE.fullmatch(digest):
        raise ReceiptDriftError(f"{PIN_PATH}: receipt_sha256 must be a sha256 hex digest")
    frozen = _sorted_unique(value["frozen_paths"], f"{PIN_PATH}.frozen_paths", allow_empty=True)
    for index, path in enumerate(frozen):
        _safe_path(path, f"{PIN_PATH}.frozen_paths[{index}]", directory_ok=True)
    return Pin(export_id, value["receipt_path"], digest, tuple(frozen))


def parse_transfer(raw: bytes) -> Transfer:
    value = _exact_keys(_strict_json(raw, TRANSFER_PATH), TRANSFER_KEYS, TRANSFER_PATH)
    if type(value["schema_version"]) is not int or value["schema_version"] != 1:
        raise ReceiptDriftError(f"{TRANSFER_PATH}: schema_version must be 1")
    if value["framework_repository"] != FRAMEWORK_REPOSITORY:
        raise ReceiptDriftError(f"{TRANSFER_PATH}: framework_repository must be {FRAMEWORK_REPOSITORY}")
    number = value["framework_pull_request"]
    if type(number) is not int or number <= 0:
        raise ReceiptDriftError(f"{TRANSFER_PATH}: framework_pull_request must be a pull request number")
    if value["transfer_record"] != "provenance/framework/transfer.json":
        raise ReceiptDriftError(f"{TRANSFER_PATH}: transfer_record must be provenance/framework/transfer.json")
    digest = value["transfer_record_sha256"]
    if not isinstance(digest, str) or not SHA256_RE.fullmatch(digest):
        raise ReceiptDriftError(f"{TRANSFER_PATH}: transfer_record_sha256 must be a sha256 hex digest")
    framework_commit = value["framework_commit"]
    if not isinstance(framework_commit, str) or not SHA40_RE.fullmatch(framework_commit):
        raise ReceiptDriftError(f"{TRANSFER_PATH}: framework_commit must be the 40-hex Vellum commit of the transfer")
    export_id = value["export_id"]
    if not isinstance(export_id, str) or not EXPORT_ID_RE.fullmatch(export_id):
        raise ReceiptDriftError(f"{TRANSFER_PATH}: export_id is malformed")
    pulp_sha = value["pulp_sha"]
    if not isinstance(pulp_sha, str) or not SHA40_RE.fullmatch(pulp_sha) or not export_id.endswith(pulp_sha[:12]):
        raise ReceiptDriftError(f"{TRANSFER_PATH}: pulp_sha must be the export's 40-hex Pulp commit")
    paths = _sorted_unique(value["transferred_paths"], f"{TRANSFER_PATH}.transferred_paths", allow_empty=False)
    for index, path in enumerate(paths):
        _safe_path(path, f"{TRANSFER_PATH}.transferred_paths[{index}]")
    return Transfer(export_id, frozenset(paths), digest, framework_commit, number)


def transfer_copy_problems(
    repo: pathlib.Path, commits: Iterable[str], fetch: Callable[[str], Any]
) -> list[str]:
    """Each framework-transfer record that is not Vellum's transfer record at its commit.

    Like ``receipt_copy_problems``: ``fetch`` reads the GitHub REST API and a
    fetch failure propagates, so an unreachable Vellum never reads as a match.
    The record names ``framework_commit``, the Vellum commit that landed the
    transfer, and ``framework_pull_request``. The commit must be on Vellum's
    main and be that pull request's merge into main (merged, based on main, its
    ``merge_commit_sha``), and the record must equal ``provenance/framework/transfer.json`` at
    that commit (its SHA-256 and its ``pulp_path`` set). Reading at an immutable commit, not at main, means a later
    Vellum edit to its record cannot invalidate Pulp's, which cannot be edited.
    """
    problems: list[str] = []
    seen: set[bytes] = set()
    source = "provenance/framework/transfer.json"
    for commit in commits:
        raw = _blob(repo, commit, TRANSFER_PATH, MAX_RECEIPT_BYTES)
        if raw is None or raw in seen:
            continue
        seen.add(raw)
        transfer = parse_transfer(raw)
        at = transfer.framework_commit
        compared = fetch(f"repos/{FRAMEWORK_REPOSITORY}/compare/{at}...main?per_page=1")
        if not isinstance(compared, dict) or compared.get("status") not in ("ahead", "identical"):
            status = compared.get("status") if isinstance(compared, dict) else None
            problems.append(f"{FRAMEWORK_REPOSITORY} commit {at[:12]} is not on main (compare status {status!r})")
            continue
        # The commit must be the merge of the named pull request into main:
        # the pull request is merged, based on main, and its merge_commit_sha
        # is this commit. A commit from the pull request's own branch is also
        # associated with it, so association alone does not prove the merge.
        pulls = fetch(f"repos/{FRAMEWORK_REPOSITORY}/commits/{at}/pulls", expected=list)
        merged = [
            pull for pull in (pulls if isinstance(pulls, list) else [])
            if isinstance(pull, dict) and pull.get("number") == transfer.pull_request
            and isinstance(pull.get("base"), dict) and pull["base"].get("ref") == "main"
            and pull.get("merged_at") and pull.get("merge_commit_sha") == at
        ]
        if not merged:
            problems.append(
                f"{FRAMEWORK_REPOSITORY} commit {at[:12]} is not the merge of pull request "
                f"#{transfer.pull_request} into main"
            )
            continue
        remote = fetch(f"repos/{FRAMEWORK_REPOSITORY}/contents/{source}?ref={at}")
        if not isinstance(remote, dict) or remote.get("type") != "file" or remote.get("path") != source:
            problems.append(f"{FRAMEWORK_REPOSITORY} commit {at[:12]} has no file {source}")
            continue
        if remote.get("encoding") != "base64" or not isinstance(remote.get("content"), str):
            problems.append(f"{FRAMEWORK_REPOSITORY}@{at[:12]}:{source} came back without its content")
            continue
        import base64  # noqa: PLC0415  (only the trusted lanes read Vellum)
        try:
            data = base64.b64decode(remote["content"], validate=False)
            record = json.loads(data)
            paths = {row["pulp_path"] for row in record["records"]}
        except (ValueError, KeyError, TypeError) as exc:
            problems.append(f"{FRAMEWORK_REPOSITORY}@{at[:12]}:{source} is unreadable: {exc}")
            continue
        if hashlib.sha256(data).hexdigest() != transfer.record_sha256:
            problems.append(
                f"{commit[:12]}:{TRANSFER_PATH} names transfer record "
                f"{transfer.record_sha256[:12]}, but {FRAMEWORK_REPOSITORY}@{at[:12]}:{source} is "
                f"{hashlib.sha256(data).hexdigest()[:12]}"
            )
        if paths != set(transfer.paths):
            problems.append(
                f"{commit[:12]}:{TRANSFER_PATH} lists {len(transfer.paths)} paths, but "
                f"{FRAMEWORK_REPOSITORY}@{at[:12]}:{source} transfers {len(paths)} "
                f"({len(set(transfer.paths) ^ paths)} differ)"
            )
    return problems


def transfer_in_effect(repo: pathlib.Path, base: str, head: str) -> Transfer | None:
    """The framework transfer judging ``base..head``: the record at the base, if any.

    Like the pin, it takes effect for the changes after the one that adds it,
    and a record that has landed may be neither removed nor edited.
    """
    base_raw = _blob(repo, base, TRANSFER_PATH, MAX_RECEIPT_BYTES)
    head_raw = _blob(repo, head, TRANSFER_PATH, MAX_RECEIPT_BYTES)
    if base_raw is None:
        if head_raw is not None:
            parse_transfer(head_raw)  # the introducing change must still be well formed
        return None
    if head_raw is None:
        raise ReceiptDriftError(f"{TRANSFER_PATH} cannot be removed: the transfer is permanent")
    if head_raw != base_raw:
        raise ReceiptDriftError(f"{TRANSFER_PATH} cannot be edited once it has landed")
    return parse_transfer(base_raw)


def receipt_copy_problems(
    repo: pathlib.Path, commits: Iterable[str], fetch: Callable[[str], Any]
) -> list[str]:
    """Each pinned receipt copy whose blob differs from Vellum main's receipt.

    ``fetch`` takes a GitHub REST path and returns its decoded JSON; a fetch
    failure propagates, so an unreachable Vellum never reads as a match. The
    pin at each commit is checked, so the base pin that judges this change and
    a head re-pin that judges the next ones are both Vellum's bytes.
    """
    problems: list[str] = []
    seen: set[tuple[str, str]] = set()
    for commit in commits:
        raw = _blob(repo, commit, PIN_PATH, MAX_EVENT_BYTES)
        if raw is None:
            continue
        pin = parse_pin(raw)
        listing = _git(repo, "ls-tree", commit, "--", pin.receipt_path).stdout.decode()
        fields = listing.split()
        if len(fields) < 4 or fields[1] != "blob":
            problems.append(f"{commit[:12]}:{pin.receipt_path} is not a pinned file")
            continue
        local = fields[2]
        if (pin.export_id, local) in seen:
            continue
        seen.add((pin.export_id, local))
        source = f"provenance/mirror/receipts/{pin.export_id}.json"
        remote = fetch(f"repos/{FRAMEWORK_REPOSITORY}/contents/{source}?ref=main")
        if not isinstance(remote, dict) or remote.get("type") != "file" or remote.get("path") != source:
            problems.append(f"{FRAMEWORK_REPOSITORY} main has no file {source}")
        elif remote.get("sha") != local:
            problems.append(
                f"{pin.receipt_path} is blob {local[:12]}, but {FRAMEWORK_REPOSITORY} main's "
                f"{source} is {str(remote.get('sha'))[:12]}; the pinned copy is not Vellum's receipt"
            )
    return problems


def parse_receipt(raw: bytes, pin: Pin) -> Receipt:
    if hashlib.sha256(raw).hexdigest() != pin.receipt_sha256:
        raise ReceiptDriftError(
            f"{pin.receipt_path}: bytes differ from the pinned receipt_sha256; "
            "re-pin the receipt and its digest together"
        )
    value = _strict_json(raw, pin.receipt_path)
    if not isinstance(value, dict):
        raise ReceiptDriftError(f"{pin.receipt_path}: expected an object")
    if value.get("schema") != RECEIPT_SCHEMA:
        raise ReceiptDriftError(f"{pin.receipt_path}: schema must be {RECEIPT_SCHEMA}")
    if value.get("export_id") != pin.export_id:
        raise ReceiptDriftError(f"{pin.receipt_path}: export_id differs from the pin")
    if value.get("pulp_repository") != PULP_REPOSITORY:
        raise ReceiptDriftError(f"{pin.receipt_path}: pulp_repository must be {PULP_REPOSITORY}")
    pulp_sha = value.get("pulp_sha")
    if not isinstance(pulp_sha, str) or not SHA40_RE.fullmatch(pulp_sha):
        raise ReceiptDriftError(f"{pin.receipt_path}: pulp_sha must be a full commit SHA")
    if pulp_sha[:12] != pin.export_id.split("-", 1)[1]:
        raise ReceiptDriftError(f"{pin.receipt_path}: pulp_sha does not match the export_id")
    files = value.get("files")
    if not isinstance(files, list) or not files:
        raise ReceiptDriftError(f"{pin.receipt_path}: files must be a non-empty array")
    exported: set[str] = set()
    for index, row in enumerate(files):
        if not isinstance(row, dict):
            raise ReceiptDriftError(f"{pin.receipt_path}: files[{index}] must be an object")
        exported.add(_safe_path(row.get("pulp_path"), f"{pin.receipt_path}: files[{index}].pulp_path"))
    if len(exported) != len(files):
        raise ReceiptDriftError(f"{pin.receipt_path}: files repeat a pulp_path")
    producers: set[str] = set()
    generated = value.get("generated_inputs", [])
    if not isinstance(generated, list):
        raise ReceiptDriftError(f"{pin.receipt_path}: generated_inputs must be an array")
    for index, row in enumerate(generated):
        paths = row.get("producer_paths") if isinstance(row, dict) else None
        if not isinstance(paths, list):
            raise ReceiptDriftError(
                f"{pin.receipt_path}: generated_inputs[{index}].producer_paths must be an array"
            )
        for path_index, path in enumerate(paths):
            producers.add(_safe_path(
                path,
                f"{pin.receipt_path}: generated_inputs[{index}].producer_paths[{path_index}]",
            ))
    source_dirs = {
        posixpath.dirname(path)
        for path in exported
        if posixpath.splitext(path)[1] in SOURCE_SUFFIXES and "/" in path
    }
    return Receipt(pin.export_id, pulp_sha, frozenset(exported), frozenset(producers),
                   frozenset(source_dirs))


def _changes(repo: pathlib.Path, base: str, head: str) -> list[tuple[str, str]]:
    # --ignore-submodules=none: a gitlink added under an exported directory is
    # a change even when .gitmodules says ignore = all.
    raw = _git(repo, "diff", "--name-status", "-z", "--no-renames", "--no-ext-diff",
               "--ignore-submodules=none", base, head, "--").stdout.split(b"\0")
    if raw and raw[-1] == b"":
        raw.pop()
    if len(raw) % 2:
        raise ReceiptDriftError("git diff returned a truncated name-status record")
    rows = []
    for index in range(0, len(raw), 2):
        status = raw[index].decode("ascii")
        try:
            path = raw[index + 1].decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ReceiptDriftError("changed paths must be valid UTF-8") from exc
        rows.append((status[:1], path))
    return rows


def _is_frozen(path: str, frozen: Iterable[str]) -> bool:
    return any(path == item or (item.endswith("/") and path.startswith(item)) for item in frozen)


def _under(path: str, directories: frozenset[str]) -> bool:
    parent = posixpath.dirname(path)
    while parent:
        if parent in directories:
            return True
        parent = posixpath.dirname(parent)
    return False


def drifted_paths(
    changes: Iterable[tuple[str, str]],
    receipt: Receipt,
    pin: Pin,
    existed_at_export: Callable[[str], bool] = lambda path: True,
) -> dict[str, str]:
    """Changed paths that owe an inheritance decision, with the reason each one does.

    A file under an exported source directory that did not exist at the export
    commit is one the next re-export picks up, so every change to it owes a
    decision, not only the one that adds it. A file that existed then and was
    not exported (another platform's source, say) owes nothing.
    """
    owed: dict[str, str] = {}
    for status, path in changes:
        if _is_frozen(path, pin.frozen_paths):
            continue
        if path in receipt.exported:
            owed[path] = "exported"
        elif path in receipt.producers:
            owed[path] = "produces a generated export input"
        elif _under(path, receipt.source_dirs):
            if status == "A":
                owed[path] = "added in an exported source directory"
            elif not existed_at_export(path):
                owed[path] = "added to an exported source directory since the export"
    return owed


def frozen_edits(changes: Iterable[tuple[str, str]], pin: Pin) -> list[str]:
    """Changed paths the pin freezes: each needs a backport or emergency event."""
    return sorted({path for _, path in changes if _is_frozen(path, pin.frozen_paths)})


def frozen_edit_coverage(
    repo: pathlib.Path,
    head: str,
    changes: list[tuple[str, str]],
    edits: list[str],
    slice_paths: dict[str, list[str]],
) -> set[str]:
    """Frozen paths an added change event covers with an unfreezing disposition."""
    covered: set[str] = set()
    if not edits:
        return covered
    for status, path in changes:
        if (
            status != "A"
            or posixpath.dirname(path) != CHANGE_EVENT_DIRECTORY
            or not path.endswith(".json")
        ):
            continue
        raw = _blob(repo, head, path, MAX_EVENT_BYTES)
        if raw is None:
            continue
        event = _strict_json(raw, path)
        if (
            not isinstance(event, dict)
            or event.get("kind") != "change"
            or event.get("disposition") not in FROZEN_EDIT_DISPOSITIONS
        ):
            continue
        slices = event.get("slices", [])
        if not isinstance(slices, list) or not all(isinstance(x, str) for x in slices):
            raise ReceiptDriftError(f"{path}: slices must be a list of slice ids")
        patterns = [pattern for slice_id in slices for pattern in slice_paths.get(slice_id, [])]
        covered.update(item for item in edits if any(_slice_matches(item, p) for p in patterns))
    return covered


def frozen_inheritance_claims(
    repo: pathlib.Path,
    head: str,
    changes: list[tuple[str, str]],
    edits: list[str],
    slice_paths: dict[str, list[str]],
) -> set[str]:
    """Frozen edits an added change or watch event covers while stating ``vellum_inherits: true``."""
    claimed: set[str] = set()
    if not edits:
        return claimed
    for status, path in changes:
        directory = posixpath.dirname(path)
        if status != "A" or directory not in (CHANGE_EVENT_DIRECTORY, WATCH_EVENT_DIRECTORY) \
                or not path.endswith(".json"):
            continue
        raw = _blob(repo, head, path, MAX_EVENT_BYTES)
        if raw is None:
            continue
        event = _strict_json(raw, path)
        if not isinstance(event, dict) or event.get("vellum_inherits") is not True:
            continue
        if directory == CHANGE_EVENT_DIRECTORY:
            slices = event.get("slices", [])
            if not isinstance(slices, list) or not all(isinstance(x, str) for x in slices):
                raise ReceiptDriftError(f"{path}: slices must be a list of slice ids")
            claimed.update(item for item in edits if any(
                _slice_matches(item, pattern) for slice_id in slices for pattern in slice_paths.get(slice_id, [])))
        else:
            families = event.get("capability_families", [])
            if not isinstance(families, list) or not all(isinstance(x, str) for x in families):
                raise ReceiptDriftError(f"{path}: capability_families must be a list of names")
            claimed.update(item for item in edits if any(
                watch._matches(item, selector) for family in families
                for selector in watch.EXPECTED_SCOPES.get(family, [])))
    return claimed


def _existed_at(repo: pathlib.Path, commit: str) -> Callable[[str], bool]:
    def existed(path: str) -> bool:
        return _git(repo, "cat-file", "-e", f"{commit}:{path}", check=False).returncode == 0

    return existed


def _require_commit(repo: pathlib.Path, sha: str, head: str, where: str) -> None:
    """The receipt's Pulp commit must be real Pulp history, reachable from head."""
    if _git(repo, "cat-file", "-e", f"{sha}^{{commit}}", check=False).returncode:
        raise ReceiptDriftError(
            f"{where}: pulp_sha {sha} is not in this checkout; the check needs full history"
        )
    if _git(repo, "merge-base", "--is-ancestor", sha, head, check=False).returncode:
        raise ReceiptDriftError(f"{where}: pulp_sha {sha} is not an ancestor of {head}")


def _parse_utc(value: Any, where: str) -> None:
    if not isinstance(value, str) or not value.endswith("Z"):
        raise ReceiptDriftError(f"{where}: expected an ISO-8601 UTC timestamp ending in Z")
    try:
        dt.datetime.fromisoformat(value[:-1] + "+00:00")
    except ValueError as exc:
        raise ReceiptDriftError(f"{where}: expected an ISO-8601 UTC timestamp") from exc


@dataclasses.dataclass(frozen=True)
class ExportEvent:
    event_id: str
    paths: tuple[str, ...]
    inherits: bool
    supersedes: tuple[str, ...]
    vellum_ref: str | None = None
    basis: str | None = None
    covers_commits: tuple[str, ...] = ()


EXPORT_EVENT_KEYS = frozenset({
    "schema_version", "event_id", "kind", "created_at", "receipt_export_id",
    "paths", "vellum_inherits", "rationale",
})
# Optional on any export event; receipt mode requires the claim fields on the
# events a change adds while the framework transfer is in effect.
EXPORT_EVENT_OPTIONAL_KEYS = frozenset({
    "supersedes", "vellum_needs_basis", "vellum_ref", "vellum_needs_reason", "covers_commits",
    # Read only to refuse it with the name of its replacement.
    "vellum_needs",
})


def validate_export_event(value: Any, path: str, pin: Pin) -> ExportEvent:
    """Parse one export event, raising ReceiptInputError for a malformed one."""
    try:
        return _validate_export_event(value, path, pin)
    except ReceiptInputError:
        raise
    except ReceiptDriftError as exc:
        raise ReceiptInputError(str(exc)) from exc


def _validate_export_event(value: Any, path: str, pin: Pin) -> ExportEvent:
    keys = set(EXPORT_EVENT_KEYS)
    if isinstance(value, dict):
        keys |= EXPORT_EVENT_OPTIONAL_KEYS & set(value)
    event = _exact_keys(value, keys, path)
    if type(event["schema_version"]) is not int or event["schema_version"] != 1:
        raise ReceiptDriftError(f"{path}: schema_version must be 1")
    event_id = event["event_id"]
    if not isinstance(event_id, str) or not EVENT_ID_RE.fullmatch(event_id):
        raise ReceiptDriftError(f"{path}: event_id is malformed")
    if posixpath.basename(path) != f"{event_id}.json":
        raise ReceiptDriftError(f"{path}: file name must be {event_id}.json")
    if event["kind"] != "exported-path-change":
        raise ReceiptDriftError(f"{path}: kind must be exported-path-change")
    _parse_utc(event["created_at"], f"{path}.created_at")
    if event["receipt_export_id"] != pin.export_id:
        raise ReceiptDriftError(
            f"{path}: receipt_export_id must name the pinned receipt {pin.export_id}, "
            f"not {event['receipt_export_id']!r}. The pin moved on main after this event "
            "was written, and merging main does not rewrite the event. Re-pin the events "
            f"this branch adds, then commit (receipt mode reads committed HEAD, not the "
            f"working tree):\n    {REPIN_COMMAND}"
        )
    paths = _sorted_unique(event["paths"], f"{path}.paths", allow_empty=False)
    for index, item in enumerate(paths):
        _safe_path(item, f"{path}.paths[{index}]")
    if type(event["vellum_inherits"]) is not bool:
        raise ReceiptDriftError(f"{path}: vellum_inherits must be true or false")
    if not isinstance(event["rationale"], str) or len(event["rationale"].strip()) < 24:
        raise ReceiptDriftError(f"{path}: rationale must explain the decision")
    supersedes: list[str] = []
    if "supersedes" in event:
        supersedes = _sorted_unique(event["supersedes"], f"{path}.supersedes", allow_empty=False)
        for item in supersedes:
            if not EVENT_ID_RE.fullmatch(item) or item == event_id:
                raise ReceiptDriftError(
                    f"{path}: supersedes must name other export events by event_id"
                )
    problem = export_claim_problem(event)
    if problem:
        raise ReceiptDriftError(f"{path}: {problem}")
    basis = event.get("vellum_needs_basis")
    vellum_ref = event.get("vellum_ref") if basis == "vellum_ref" else None
    covers: list[str] = []
    if "covers_commits" in event:
        covers = _sorted_unique(event["covers_commits"], f"{path}.covers_commits", allow_empty=False)
        if not all(isinstance(item, str) and SHA40_RE.fullmatch(item) for item in covers):
            raise ReceiptDriftError(f"{path}: covers_commits must list full 40-hex commit SHAs")
    return ExportEvent(event_id, tuple(paths), event["vellum_inherits"], tuple(supersedes),
                       vellum_ref, basis, tuple(covers))


def _export_event_paths(repo: pathlib.Path, commit: str) -> list[str]:
    """The export event files in ``commit``'s tree."""
    listing = _git(repo, "ls-tree", "-z", "--name-only", commit,
                   "--", f"{EXPORT_EVENT_DIRECTORY}/").stdout
    return sorted(
        name for name in listing.decode("utf-8", errors="replace").split("\0")
        if name.endswith(".json") and posixpath.dirname(name) == EXPORT_EVENT_DIRECTORY
    )


def decided_at(repo: pathlib.Path, commit: str) -> dict[str, list[str]]:
    """Each path an export event in ``commit``'s tree lists, with those events.

    Events are read loosely: a landed event may name an older receipt and still
    be the record that decided its paths.
    """
    decided: dict[str, list[str]] = {}
    for event_path in _export_event_paths(repo, commit):
        raw = _blob(repo, commit, event_path, MAX_EVENT_BYTES)
        try:
            value = json.loads(raw.decode("utf-8")) if raw is not None else None
        except (UnicodeDecodeError, json.JSONDecodeError):
            continue
        paths = value.get("paths") if isinstance(value, dict) else None
        for item in paths if isinstance(paths, list) else []:
            if isinstance(item, str):
                decided.setdefault(item, []).append(event_path)
    return decided


def describe_stray(repo: pathlib.Path, base: str | None, path: str, stray: list[str]) -> str:
    """The "does not owe" error, naming the base events that already decide the paths."""
    lines = [f"{path}: claims paths this change does not owe a decision for: " + ", ".join(stray)]
    decided = decided_at(repo, base) if base else {}
    owners = sorted({event for item in stray for event in decided.get(item, [])})
    if owners:
        lines.append(
            "  Already decided by an export event merged on the base (a stacked change whose "
            "base landed its own event):"
        )
        for event in owners:
            covered = [item for item in stray if event in decided.get(item, [])]
            lines.append(f"    - {event}: {', '.join(covered)}")
    lines.append(
        "  Drop those paths from this event (and fix a stale receipt_export_id) with the "
        "command below, then commit; receipt mode reads committed HEAD, not the working tree:"
    )
    lines.append(f"    {REPIN_COMMAND}")
    return "\n".join(lines)


def _apply_supersession(
    repo: pathlib.Path,
    head: str,
    pin: Pin,
    decisions: dict[str, dict[str, bool]],
    correcting: list[tuple[str, ExportEvent]],
) -> None:
    """Drop each superseded export event's value for the paths its correction lists."""
    for path, event in correcting:
        for superseded_id in event.supersedes:
            superseded_path = f"{EXPORT_EVENT_DIRECTORY}/{superseded_id}.json"
            raw = _blob(repo, head, superseded_path, MAX_EVENT_BYTES)
            if raw is None:
                raise ReceiptDriftError(
                    f"{path}: supersedes {superseded_id}, which is not an export event"
                )
            superseded = validate_export_event(
                _strict_json(raw, superseded_path), superseded_path, pin
            )
            unclaimed = [item for item in event.paths if item not in superseded.paths]
            if unclaimed:
                raise ReceiptDriftError(
                    f"{path}: lists paths {superseded_id} does not decide: "
                    + ", ".join(unclaimed)
                )
            for item in event.paths:
                decisions.get(item, {}).pop(superseded_path, None)


def _slice_matches(path: str, pattern: str) -> bool:
    """The freeze check's slice-path semantics (vellum_freeze_check._matches)."""
    if pattern.endswith("/"):
        return path.startswith(pattern)
    if any(marker in pattern for marker in "*?["):
        return pathlib.PurePosixPath(path).match(pattern)
    return path == pattern


def _transferred_slice_paths(base_map: dict[str, Any] | None) -> dict[str, list[str]]:
    if not isinstance(base_map, dict):
        return {}
    result: dict[str, list[str]] = {}
    for item in base_map.get("slices", []):
        if (
            isinstance(item, dict)
            and item.get("state") == "framework-authoritative-transferred"
            and isinstance(item.get("id"), str)
            and isinstance(item.get("paths"), list)
        ):
            result[item["id"]] = [path for path in item["paths"] if isinstance(path, str)]
    return result


def collect_decisions(
    repo: pathlib.Path,
    head: str,
    changes: list[tuple[str, str]],
    owed: dict[str, str],
    pin: Pin,
    slice_paths: dict[str, list[str]],
    base: str | None = None,
    transfer_active: bool = False,
    effective: dict[str, list[str]] | None = None,
) -> tuple[dict[str, set[bool]], list[str]]:
    """Each owed path's stated inheritance values, and the events read.

    ``effective``, when given, is filled with each owed path's deciding events
    after supersession: the events whose commits can cover edits to it.

    ``base`` only sharpens the error for a stray path: it names the export
    event at the base that already decides it. With ``transfer_active``, a
    change or watch event's ``false`` decides nothing: only an export event
    carries the claim and the commits it covers.
    """
    decisions: dict[str, dict[str, bool]] = {path: {} for path in owed}
    correcting: list[tuple[str, ExportEvent]] = []
    events: list[str] = []
    for status, path in changes:
        directory = posixpath.dirname(path)
        if directory == EXPORT_EVENT_DIRECTORY:
            if status != "A":
                raise ReceiptDriftError(f"{path}: export events are append-only")
            if not path.endswith(".json"):
                raise ReceiptDriftError(f"{path}: export events are .json files")
            raw = _blob(repo, head, path, MAX_EVENT_BYTES)
            if raw is None:
                raise ReceiptDriftError(f"{path}: cannot read the added export event")
            event = validate_export_event(_strict_json(raw, path), path, pin)
            # A correction may name a path this change leaves alone: the path's
            # decision was recorded earlier, and _apply_supersession proves it.
            stray = [] if event.supersedes else [
                item for item in event.paths if item not in owed
            ]
            if stray:
                raise ReceiptDriftError(describe_stray(repo, base, path, stray))
            for item in event.paths:
                if item in decisions:
                    decisions[item][path] = event.inherits
            if event.supersedes:
                correcting.append((path, event))
            events.append(path)
            continue
        if directory not in (CHANGE_EVENT_DIRECTORY, WATCH_EVENT_DIRECTORY) or status != "A":
            continue
        if not path.endswith(".json"):
            continue
        raw = _blob(repo, head, path, MAX_EVENT_BYTES)
        if raw is None:
            continue
        event = _strict_json(raw, path)
        if not isinstance(event, dict) or "vellum_inherits" not in event:
            continue
        inherits = event["vellum_inherits"]
        if type(inherits) is not bool:
            raise ReceiptDriftError(f"{path}: vellum_inherits must be true or false")
        if transfer_active and inherits is False:
            continue
        if directory == CHANGE_EVENT_DIRECTORY:
            if event.get("kind") != "change":
                continue
            slices = event.get("slices", [])
            if not isinstance(slices, list) or not all(isinstance(x, str) for x in slices):
                raise ReceiptDriftError(f"{path}: slices must be a list of slice ids")
            patterns = [
                pattern
                for slice_id in slices
                for pattern in slice_paths.get(slice_id, [])
            ]
            covered = [
                item for item in owed if any(_slice_matches(item, p) for p in patterns)
            ]
        else:
            families = event.get("capability_families", [])
            if not isinstance(families, list) or not all(isinstance(x, str) for x in families):
                raise ReceiptDriftError(f"{path}: capability_families must be a list of names")
            patterns = [
                selector
                for family in families
                for selector in watch.EXPECTED_SCOPES.get(family, [])
            ]
            covered = [
                item for item in owed if any(watch._matches(item, p) for p in patterns)
            ]
        for item in covered:
            decisions[item][path] = inherits
        events.append(path)
    _apply_supersession(repo, head, pin, decisions, correcting)
    if effective is not None:
        effective.update({path: sorted(values) for path, values in decisions.items()})
    return {path: set(values.values()) for path, values in decisions.items()}, events


def _added_export_events(
    repo: pathlib.Path, head: str, changes: list[tuple[str, str]], pin: Pin
) -> list[tuple[str, ExportEvent]]:
    added = []
    for status, path in changes:
        if status == "A" and posixpath.dirname(path) == EXPORT_EVENT_DIRECTORY \
                and path.endswith(".json"):
            raw = _blob(repo, head, path, MAX_EVENT_BYTES)
            if raw is not None:
                added.append((path, validate_export_event(_strict_json(raw, path), path, pin)))
    return added


def range_commit_changes(repo: pathlib.Path, base: str, head: str) -> list[tuple[str, dict[str, str]]]:
    """Every non-merge commit in ``base..head``, oldest first, with {path: status}.

    No pathspec, so no history simplification: a merge that keeps one parent's
    version of a path still leaves the other parent's commits here. Renames are
    split into a delete and an add, so both names are seen. The preflight that
    lists an event's commits uses this too, so both see the same commits.
    """
    raw = _git(repo, "-c", "core.quotePath=false", "log", "--no-merges", "--no-renames",
               "--reverse", "-z", "--format=%x01%H", "--name-status",
               f"{base}..{head}").stdout.decode()
    commits: list[tuple[str, dict[str, str]]] = []
    for record in raw.split("\x01")[1:]:
        fields = record.split("\x00")
        head_line = fields[0].split("\n", 1)
        sha = head_line[0].strip()
        rest = [head_line[1].lstrip("\n")] if len(head_line) > 1 else []
        rest += fields[1:]
        rest = [item.strip("\n") for item in rest]
        rest = [item for item in rest if item != ""]
        changed: dict[str, str] = {}
        for index in range(0, len(rest) - 1, 2):
            changed[rest[index + 1]] = rest[index][:1]
        commits.append((sha, changed))
    return commits


def claim_problems(
    repo: pathlib.Path,
    base: str,
    head: str,
    changes: list[tuple[str, str]],
    owed: dict[str, str],
    pin: Pin,
    effective: dict[str, list[str]],
) -> tuple[list[str], dict[str, list[str]]]:
    """Added export events that make no claim, and edits no event looked at.

    Returns (``false`` events with no ``vellum_needs_basis``, {owed path:
    non-merge commits in ``base..head`` that touch it and that the events now
    deciding it neither add nor list}). Coverage comes from the effective
    events in ``effective``, after supersession, so a superseded event's commit
    does not cover the correction that replaced it.
    """
    added = dict(_added_export_events(repo, head, changes, pin))
    commits = range_commit_changes(repo, base, head)
    in_range = {sha: changed for sha, changed in commits}
    adders: dict[str, str] = {}
    for sha, changed in commits:
        for item, status in changed.items():
            if status == "A" and item in added:
                adders.setdefault(item, sha)
    unclaimed = sorted(path for path, event in added.items()
                       if event.inherits is False and event.basis is None)
    for path, event in added.items():
        for sha in event.covers_commits:
            # A listed commit outside the range covers nothing here, so it is
            # inert rather than an error: a stacked base that landed, or a
            # range the merge queue judges, may leave it out.
            if sha in in_range and not set(in_range[sha]) & set(event.paths):
                raise ReceiptInputError(
                    f"{path}: covers_commits names {sha[:12]}, which changes none of its paths"
                )
    covered: dict[str, set[str]] = {}
    for item in owed:
        deciding = [event_path for event_path in effective.get(item, []) if event_path in added]
        if not deciding:
            continue
        looked = covered.setdefault(item, set())
        for event_path in deciding:
            if event_path in adders:
                looked.add(adders[event_path])
            looked.update(added[event_path].covers_commits)
    uncovered: dict[str, list[str]] = {}
    for item in sorted(covered):
        late = [sha for sha, changed in commits if item in changed and sha not in covered[item]]
        if late:
            uncovered[item] = late
    return unclaimed, uncovered


def claim_ref_problems(
    repo: pathlib.Path, base: str, head: str, fetch: Callable[[str], Any]
) -> list[str]:
    """Each ``vellum_ref`` an added export event names that Vellum does not have.

    A commit ref must be on Vellum's main; an issue ref must be a Vellum issue.
    Like ``receipt_copy_problems``, a fetch failure propagates.
    """
    pin_raw = _blob(repo, base, PIN_PATH, MAX_EVENT_BYTES) or _blob(repo, head, PIN_PATH, MAX_EVENT_BYTES)
    if pin_raw is None:
        return []
    pin = parse_pin(pin_raw)
    problems: list[str] = []
    for path, event in _added_export_events(repo, head, _changes(repo, base, head), pin):
        if event.vellum_ref is None:
            continue
        match = VELLUM_REF_RE.fullmatch(event.vellum_ref)
        issue, commit = match.group(1), match.group(2)
        if commit:
            compared = fetch(f"repos/{FRAMEWORK_REPOSITORY}/compare/{commit}...main?per_page=1")
            status = compared.get("status") if isinstance(compared, dict) else None
            if status not in ("ahead", "identical"):
                problems.append(f"{path}: vellum_ref commit {commit[:12]} is not on Vellum main "
                                f"(compare status {status!r})")
        else:
            found = fetch(f"repos/{FRAMEWORK_REPOSITORY}/issues/{issue}")
            # The client follows redirects, so the answer must name the issue
            # it is: an integer number in Vellum's own repository.
            if (not isinstance(found, dict) or type(found.get("number")) is not int
                    or found["number"] != int(issue)
                    or not isinstance(found.get("repository_url"), str)
                    or found["repository_url"].lower() != VELLUM_REPOSITORY_URL.lower()):
                problems.append(f"{path}: vellum_ref {event.vellum_ref} is not a Vellum issue")
            elif "pull_request" in found:
                # The issues endpoint also answers for a pull request; a PR is
                # not the issue tracking the port.
                problems.append(f"{path}: vellum_ref {event.vellum_ref} is a pull request, "
                                "not a Vellum issue")
    return problems


def check(repo: pathlib.Path, base: str, head: str) -> dict[str, Any]:
    """Judge ``base..head``. Raises ReceiptDriftError when the check cannot run."""
    base_pin_raw = _blob(repo, base, PIN_PATH, MAX_EVENT_BYTES)
    head_pin_raw = _blob(repo, head, PIN_PATH, MAX_EVENT_BYTES)
    if base_pin_raw is None and head_pin_raw is None:
        return {"status": "pass", "state": "inactive", "export_id": None,
                "owed": {}, "missing": [], "conflicting": [], "frozen": [], "events": [],
                "unclaimed": [], "uncovered_commits": {}}
    if base_pin_raw is not None and head_pin_raw is None:
        raise ReceiptDriftError(
            f"{PIN_PATH} cannot be removed; retiring the receipt guard is a change "
            "to vellum_receipt_drift.py and its workflow, not to its data"
        )
    # The base pin judges the change. Only the change that introduces the pin
    # is judged by its own copy, because no earlier one exists.
    pin_commit = base if base_pin_raw is not None else head
    pin = parse_pin(base_pin_raw if base_pin_raw is not None else head_pin_raw)
    receipt_raw = _blob(repo, pin_commit, pin.receipt_path, MAX_RECEIPT_BYTES)
    if receipt_raw is None:
        raise ReceiptDriftError(f"{pin_commit[:12]}:{pin.receipt_path} is missing")
    receipt = parse_receipt(receipt_raw, pin)
    if head_pin_raw is not None and pin_commit == base:
        head_pin = parse_pin(head_pin_raw)
        head_receipt = _blob(repo, head, head_pin.receipt_path, MAX_RECEIPT_BYTES)
        if head_receipt is None:
            raise ReceiptDriftError(f"{head_pin.receipt_path} is missing at the head commit")
        new_receipt = parse_receipt(head_receipt, head_pin)
        _require_commit(repo, new_receipt.pulp_sha, head, head_pin.receipt_path)

    _require_commit(repo, receipt.pulp_sha, head, pin.receipt_path)
    changes = _changes(repo, base, head)
    owed = drifted_paths(changes, receipt, pin, _existed_at(repo, receipt.pulp_sha))
    map_raw = _blob(repo, base, MAP_PATH, MAX_RECEIPT_BYTES)
    base_map = _strict_json(map_raw, MAP_PATH) if map_raw is not None else None
    slice_paths = _transferred_slice_paths(base_map)
    transfer = transfer_in_effect(repo, base, head)
    effective: dict[str, list[str]] = {}
    decisions, events = collect_decisions(repo, head, changes, owed, pin, slice_paths, base,
                                          transfer_active=transfer is not None,
                                          effective=effective)
    missing = sorted(path for path, values in decisions.items() if not values)
    conflicting = sorted(path for path, values in decisions.items() if len(values) > 1)
    edits = frozen_edits(changes, pin)
    unfrozen = frozen_edit_coverage(repo, head, changes, edits, slice_paths)
    frozen = [path for path in edits if path not in unfrozen]
    # After the transfer there is no re-export, so "Vellum inherits this" is
    # false for every path judged here, however it came to owe a decision and
    # whichever export listed it, and on any event covering a frozen path.
    inherited: list[str] = []
    unclaimed: list[str] = []
    uncovered: dict[str, list[str]] = {}
    if transfer is not None:
        inherited = sorted(
            {path for path, values in decisions.items() if True in values}
            | frozen_inheritance_claims(repo, head, changes, edits, slice_paths)
        )
        unclaimed, uncovered = claim_problems(repo, base, head, changes, owed, pin, effective)
    return {
        "status": "fail" if missing or conflicting or frozen or inherited or unclaimed
        or uncovered else "pass",
        "unclaimed": unclaimed,
        "uncovered_commits": uncovered,
        "transfer": transfer.export_id if transfer is not None else None,
        "inherited_after_transfer": inherited,
        "state": "active",
        "export_id": pin.export_id,
        "owed": dict(sorted(owed.items())),
        "missing": missing,
        "conflicting": conflicting,
        "frozen": frozen,
        "events": sorted(events),
    }


def describe_inherited(report: dict[str, Any]) -> str:
    lines = [
        f"Vellum's framework transfer (export {report['transfer']}) is in effect, so no re-export "
        "carries a Pulp edit and vellum_inherits cannot be true for:",
        "",
    ]
    lines.extend(f"    - {path}" for path in report["inherited_after_transfer"])
    lines.append("")
    lines.append(
        '  Fix: state "vellum_inherits": false (a Pulp-only edit) with a vellum_needs_basis, '
        'and make any change Vellum needs in Vellum\'s framework/.'
    )
    return "\n".join(lines)


def describe_undecided(report: dict[str, Any]) -> str:
    lines = [
        f"changed paths exported by Vellum receipt {report['export_id']} need an "
        "explicit vellum_inherits decision"
    ]
    if report["missing"]:
        lines.append("")
        lines.append("  No added event states whether Vellum inherits these:")
        lines.extend(
            f"    - {path} ({report['owed'][path]})" for path in report["missing"]
        )
    if report["conflicting"]:
        lines.append("")
        lines.append("  Added events disagree about whether Vellum inherits these:")
        lines.extend(f"    - {path}" for path in report["conflicting"])
    lines.append("")
    lines.append(
        '  Fix: set "vellum_inherits": true or false on the change event or watch '
        "event that covers the path, or add"
    )
    lines.append(
        f"  {EXPORT_EVENT_DIRECTORY}/<event_id>.json (kind exported-path-change) "
        "listing the exact paths."
    )
    if report.get("transfer"):
        lines.append(
            "  The framework transfer is in effect: only an export event's false decides a "
            "path, with a vellum_ref or"
        )
        lines.append(
            '  vellum_needs_basis; a change or watch event\'s false is not read.'
        )
    lines.append(
        "  See .agents/skills/pulp-vellum-change-routing/SKILL.md, "
        '"Receipt mode".'
    )
    return "\n".join(lines)


def describe_failure(report: dict[str, Any]) -> str:
    """Every failing part of the report, each with its own explanation and fix."""
    parts = []
    if report["missing"] or report["conflicting"]:
        parts.append(describe_undecided(report))
    if report.get("frozen"):
        parts.append(describe_frozen(report))
    if report.get("inherited_after_transfer"):
        parts.append(describe_inherited(report))
    if report.get("unclaimed"):
        parts.append(describe_unclaimed(report))
    if report.get("uncovered_commits"):
        parts.append(describe_uncovered(report))
    return "\n\n".join(parts)


def describe_unclaimed(report: dict[str, Any]) -> str:
    lines = [
        'export events state "vellum_inherits": false without saying where Vellum stands:',
        "",
    ]
    lines.extend(f"    - {path}" for path in report["unclaimed"])
    lines.append("")
    lines.append(
        "  Pulp's copy of these paths is deleted when the cutover flips, so a fix that "
        "lives only in Pulp is lost."
    )
    lines.append("  Add exactly one claim:")
    lines.append(
        '    "vellum_needs_basis": "vellum_ref", "vellum_ref": "Generous-Corp/vellum#<issue>"'
        '   (the issue tracking the port), or'
    )
    lines.append(
        '    "vellum_needs_basis": "vellum_ref", "vellum_ref": "Generous-Corp/vellum@<40-hex>"'
        '  (the Vellum commit that already has it), or'
    )
    lines.append(
        '    "vellum_needs_basis": "not_applicable", "vellum_needs_reason": "<why Vellum needs nothing>"'
    )
    lines.append(
        "  The basis is the claim; the reason is read by the reviewer, not by this check. "
        "If Vellum has or will make the change, cite the Vellum commit or issue."
    )
    return "\n".join(lines)


def describe_uncovered(report: dict[str, Any]) -> str:
    lines = [
        "commits change a decided path that the deciding export event neither adds nor lists:",
        "",
    ]
    for path, commits in sorted(report["uncovered_commits"].items()):
        lines.append(f"    - {path}: " + ", ".join(sha[:12] for sha in commits))
    lines.append("")
    lines.append(
        "  An event's claim covers the commit that adds it and the commits it lists, not "
        "every edit of its paths. Re-check the claim against each commit,"
    )
    lines.append(
        '  then list its full SHA in that event\'s "covers_commits" (update vellum_ref if '
        "Vellum now needs a port),"
    )
    lines.append("  or add a new export event in the same commit as the edit.")
    return "\n".join(lines)


def describe_frozen(report: dict[str, Any]) -> str:
    lines = [
        f"changed paths are frozen in Pulp since Vellum export {report['export_id']}; "
        "their authoritative copy is Vellum's",
        "",
    ]
    lines.extend(f"    - {path}" for path in report["frozen"])
    lines.append("")
    lines.append(
        "  Fix: make the change in Vellum. To bring a Vellum commit back, or for an "
        "emergency, add a change event"
    )
    lines.append(
        f"  in {CHANGE_EVENT_DIRECTORY}/ naming the path's transferred slice with "
        "disposition framework-backport or emergency-exception."
    )
    return "\n".join(lines)


def _judged_changes(repo: pathlib.Path, main: str, head: str) -> list[tuple[str, str]]:
    """The changes CI judges: ``head`` merged into ``main``, measured from ``main``.

    The freeze lanes diff live main against the merge of the branch into it, so
    a branch that has not merged main is judged without main's later changes.
    When the merge conflicts, the fork-point diff is the conservative stand-in.
    """
    merged = _git(repo, "merge-tree", "--write-tree", main, head, check=False)
    tree = merged.stdout.decode("utf-8", errors="replace").split("\n", 1)[0].strip()
    if merged.returncode == 0 and re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", tree):
        return _changes(repo, main, tree)
    fork = _git(repo, "merge-base", main, head).stdout.decode().strip()
    return _changes(repo, fork, head)


def repin_events(
    repo: pathlib.Path, main_ref: str = "origin/main", head_ref: str = "HEAD"
) -> tuple[list[str], list[str]]:
    """Rewrite the export events this branch adds so receipt mode accepts them.

    Only events the branch ADDS since its fork point from ``main_ref``, and
    that do not exist on ``main_ref``, are touched. Each gets the receipt id
    pinned on ``main_ref``. Paths an export event already on ``main_ref``
    decides are dropped when this branch does not change them again, and an
    event left with no path is deleted. A correcting event (``supersedes``) may
    list undecided paths by design, so its paths are kept. Files are rewritten
    in the working tree. Returns (what changed, what still needs a hand), and
    running it again changes nothing.
    """
    main = _git(repo, "rev-parse", "--verify", f"{main_ref}^{{commit}}").stdout.decode().strip()
    head = _git(repo, "rev-parse", "--verify", f"{head_ref}^{{commit}}").stdout.decode().strip()
    pin_raw = _blob(repo, main, PIN_PATH, MAX_EVENT_BYTES)
    if pin_raw is None:
        raise ReceiptDriftError(f"{main_ref} pins no receipt ({PIN_PATH}); nothing to re-pin to")
    pin = parse_pin(pin_raw)
    fork = _git(repo, "merge-base", main, head).stdout.decode().strip()
    added = [
        path for status, path in _changes(repo, fork, head)
        if status == "A" and posixpath.dirname(path) == EXPORT_EVENT_DIRECTORY
        and path.endswith(".json") and _blob(repo, main, path, MAX_EVENT_BYTES) is None
    ]
    if not added:
        return [], []
    receipt_raw = _blob(repo, main, pin.receipt_path, MAX_RECEIPT_BYTES)
    if receipt_raw is None:
        raise ReceiptDriftError(f"{main_ref}:{pin.receipt_path} is missing")
    receipt = parse_receipt(receipt_raw, pin)
    owed = drifted_paths(_judged_changes(repo, main, head), receipt, pin,
                         _existed_at(repo, receipt.pulp_sha))
    decided = decided_at(repo, main)
    report: list[str] = []
    notes: list[str] = []
    for rel in added:
        target = repo / rel
        if not target.is_file():
            notes.append(f"{rel}: not in the working tree; skipped")
            continue
        try:
            event = _strict_json(target.read_bytes(), rel)
        except ReceiptDriftError as exc:
            notes.append(f"{rel}: skipped, {exc}")
            continue
        if not isinstance(event, dict):
            notes.append(f"{rel}: skipped, not a JSON object")
            continue
        changed = False
        old_id = event.get("receipt_export_id")
        if old_id != pin.export_id:
            event["receipt_export_id"] = pin.export_id
            report.append(f"{rel}: receipt_export_id {old_id} -> {pin.export_id}")
            changed = True
        paths = event.get("paths")
        if not event.get("supersedes") and isinstance(paths, list):
            pruned = [item for item in paths if item in decided and item not in owed]
            if pruned:
                owners = sorted({owner for item in pruned for owner in decided[item]})
                kept = [item for item in paths if item not in pruned]
                report.append(
                    f"{rel}: dropped {', '.join(pruned)} (already decided on {main_ref} by "
                    f"{', '.join(owners)})"
                )
                if not kept:
                    target.unlink()
                    report.append(f"{rel}: deleted, every path it listed is already decided")
                    continue
                event["paths"] = kept
                changed = True
            stray = [item for item in event.get("paths", [])
                     if isinstance(item, str) and item not in owed]
            if stray:
                notes.append(
                    f"{rel}: still lists paths this branch does not change and no event on "
                    f"{main_ref} decides: {', '.join(stray)}; remove them by hand"
                )
        if changed:
            target.write_text(json.dumps(event, indent=2, ensure_ascii=False) + "\n",
                              encoding="utf-8")
    return report, notes


def main(argv: list[str] | None = None) -> int:
    import argparse  # noqa: PLC0415  (only the command line needs it)

    parser = argparse.ArgumentParser(
        description="Receipt-mode helpers. The check itself runs as "
                    "`vellum_freeze_check.py --receipt-mode`.")
    parser.add_argument(
        "--repin-events", action="store_true",
        help="rewrite the export events this branch adds to name the receipt pinned on "
             "--base-branch, and drop paths an export event there already decides")
    parser.add_argument("--repo", type=pathlib.Path, default=pathlib.Path.cwd())
    parser.add_argument("--base-branch", default="origin/main")
    args = parser.parse_args(argv)
    if not args.repin_events:
        parser.print_help(sys.stderr)
        return 2
    try:
        top = _git(args.repo, "rev-parse", "--show-toplevel").stdout.decode().strip()
        changed, notes = repin_events(pathlib.Path(top), args.base_branch)
    except ReceiptDriftError as exc:
        print(f"vellum-receipt --repin-events: {exc}", file=sys.stderr)
        return 1
    for line in notes:
        print(f"vellum-receipt --repin-events: note: {line}", file=sys.stderr)
    if not changed:
        print("vellum-receipt --repin-events: nothing to change; the export events this "
              "branch adds already name the pinned receipt and no path of theirs is "
              "decided on the base branch.")
        return 0
    for line in changed:
        print(f"vellum-receipt --repin-events: {line}")
    print("Commit the result: receipt mode reads committed HEAD, not the working tree.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
