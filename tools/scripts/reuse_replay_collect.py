#!/usr/bin/env python3
"""Pulp's collector for the reuse-policy replay: GitHub history and ctest logs -> neutral corpus.

`reuse_policy_replay.py` holds the project-neutral part (record schema,
policies, scoring, scenarios). This module is the Pulp adapter behind its
`collect` subcommand: it knows build.yml's job names and log shape, ctest's
result lines and `--repeat until-pass` retry lines, the receipt notices and
decision annotations, the required-context ruleset, and how a merge-group
commit binds to its PR head. Everything it writes is the neutral JSONL the
scorer reads.
"""
from __future__ import annotations

import concurrent.futures
import datetime as dt
import gzip
import http.client
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path
from typing import Any, Callable, Iterable, Iterator

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "ci"))
import link_members  # noqa: E402
import object_deps  # noqa: E402
from reuse_policy_replay import (  # noqa: E402
    FAIL_OUTCOMES, GREEN_CONCLUSIONS, MIN_SELECTED_PERCENT, PAIR_SCHEMA, RUN_SCHEMA,
    SCRIPT_INPUTS_PATH, TEST_SCHEMA, _parse_time, read_jsonl, validate_run, write_jsonl,
)
import classify_changes  # noqa: E402

# The event listed for run metadata only, never for artifacts.
PUSH_METADATA_EVENT = "push"

# --------------------------------------------------------------------------
# ctest job-log parsing
# --------------------------------------------------------------------------

_TS = r"^\S+Z\s"
TEST_LINE_RE = re.compile(
    _TS + r"\s*(?:(?P<index>\d+)/(?P<total>\d+) )?\s*Test\s+#(?P<num>\d+): (?P<name>.+?) \.*\s*"
    r"(?P<status>Passed|\*\*\*[^\d]*?)\s+(?P<sec>\d+(?:\.\d+)?) sec\s*$")
CTEST_START_RE = re.compile(_TS + r"Test project ")
CTEST_SUMMARY_RE = re.compile(_TS + r"\d+% tests passed, (?P<failed>\d+) tests? failed out of (?P<total>\d+)")
GIT_LOG_CMD_RE = re.compile(_TS + r"\[command\]\S*git log -1 --format=%H\s*$")
SHA_LINE_RE = re.compile(_TS + r"(?P<sha>(?:[0-9a-f]{64}|[0-9a-f]{40}))\s*$")
GATE_ARGS_RE = re.compile(_TS + r"ctest gate args: label_exclude=(?P<exclude>\S*)")
# Workflow commands render without their title in job logs; match the rendered
# line, never the step script that echoes it (which is also in the log).
RECEIPT_ISSUED_RE = re.compile(_TS + r"##\[notice\]exact-tree receipt for (?:[0-9a-f]{64}|[0-9a-f]{40}) on base (?:[0-9a-f]{64}|[0-9a-f]{40})")
RECEIPT_NOT_ISSUED_RE = re.compile(_TS + r"##\[warning\].* the merge group will validate in full")
# Bump when parse_job_log's output changes, so cached parses are redone.
PARSER_VERSION = 4


def outcome_of(status: str) -> str:
    status = status.strip("* ").lower()
    if status == "passed":
        return "pass"
    if status.startswith("skipped") or status.startswith("not run (disabled)"):
        return "skipped"
    if status.startswith("timeout"):
        return "timeout"
    return "fail"


def parse_job_log(lines: Iterable[str]) -> dict:
    """The facts a job log carries: the commit checked out, the ctest session
    that ran the most tests (per-test final outcome, attempts, seconds), and
    whether a receipt was issued."""
    checkout_sha = None
    expect_sha = False
    label_exclude = None
    receipt = None
    sessions: list[dict] = []
    current: dict | None = None
    for line in lines:
        if expect_sha:
            match = SHA_LINE_RE.match(line)
            if match and checkout_sha is None:
                checkout_sha = match.group("sha")
            expect_sha = False
        if GIT_LOG_CMD_RE.match(line):
            expect_sha = True
            continue
        if CTEST_START_RE.match(line):
            current = {"tests": {}, "summary": None, "total": None, "seen": set()}
            sessions.append(current)
            continue
        if current is not None:
            match = TEST_LINE_RE.match(line)
            if match:
                if line in current["seen"]:
                    continue  # the job log repeats a block verbatim; a retry has its own timestamp
                current["seen"].add(line)
                num = int(match.group("num"))
                rec = current["tests"].get(num)
                if rec is None:
                    rec = current["tests"][num] = {"test_id": match.group("name").rstrip(" ."), "num": num,
                                                   "attempts": 0, "duration_s": 0.0}
                rec["attempts"] += 1
                rec["duration_s"] = round(rec["duration_s"] + float(match.group("sec")), 3)
                rec["outcome"] = outcome_of(match.group("status"))
                if match.group("total"):
                    current["total"] = int(match.group("total"))
                continue
            match = CTEST_SUMMARY_RE.match(line)
            if match:
                current["summary"] = {"failed": int(match.group("failed")), "total": int(match.group("total"))}
                continue
        match = GATE_ARGS_RE.match(line)
        if match:
            label_exclude = match.group("exclude")
        if RECEIPT_NOT_ISSUED_RE.match(line):
            receipt = False
        elif receipt is None and RECEIPT_ISSUED_RE.match(line):
            receipt = True
    main = max(sessions, key=lambda s: len(s["tests"]), default=None)
    tests = sorted(main["tests"].values(), key=lambda r: r["num"]) if main else []
    failed = sum(1 for t in tests if t["outcome"] in FAIL_OUTCOMES)
    ctest = {
        "ran": bool(tests),
        "complete": bool(main and main["summary"] is not None),
        "selected": (main or {}).get("total"),
        "executed": len(tests),
        "failed": failed,
        "test_seconds": round(sum(t["duration_s"] for t in tests), 3),
        "label_exclude": label_exclude,
    }
    return {"checkout_sha": checkout_sha, "ctest": ctest, "tests": tests, "receipt_issued": receipt}


# --------------------------------------------------------------------------
# collect: GitHub history -> corpus
# --------------------------------------------------------------------------

API = "https://api.github.com"
REPOSITORY = "Generous-Corp/pulp"
WORKFLOW = "build.yml"
RUN_LISTING_SETTLE_DAYS = 2
QUEUE_BRANCH_RE = re.compile(r"^gh-readonly-queue/[^/]+/pr-(?P<pr>\d+)-(?P<base>(?:[0-9a-f]{64}|[0-9a-f]{40}))$")
REUSE_RECORD_ARTIFACT = "reuse-record-macos"
# The first merge-group and PR-head jobs that write a reuse record (the
# per-target codemodel recording landed then); earlier jobs never had one.
RECORDING_SINCE = "2026-10-01T07:46:19Z"
RECORD_STEP_PREFIX = "Record per-test results for reuse replay"
CTEST_JOB_NAMES = (re.compile(r"^macOS \(ARM64\)"), re.compile(r"^macos$"))


class _CredentialSafeRedirect(urllib.request.HTTPRedirectHandler):
    """Follow a log redirect to blob storage without forwarding the token."""

    def redirect_request(self, request, fp, code, msg, headers, new_url):
        redirected = super().redirect_request(request, fp, code, msg, headers, new_url)
        if redirected is not None and (urllib.parse.urlsplit(request.full_url).netloc
                                       != urllib.parse.urlsplit(new_url).netloc):
            redirected.remove_header("Authorization")
        return redirected


class GitHub:
    """Minimal REST client: token refresh on 401, backoff on rate limits."""

    def __init__(self, repository: str, token: str | None, reserve: int = 2500) -> None:
        self.repository = repository
        self._token = token
        self._explicit = token is not None
        self._lock = threading.Lock()
        self.reserve = reserve
        self.calls = 0

    def token(self, refresh: bool = False) -> str:
        with self._lock:
            if self._token and not refresh:
                return self._token
            if self._explicit and self._token:
                return self._token
            for var in ("GH_TOKEN", "GITHUB_TOKEN"):
                if os.environ.get(var) and not refresh:
                    self._token = os.environ[var]
                    return self._token
            ghapp = shutil.which("ghapp")
            if not ghapp:
                raise RuntimeError("no token: pass --token, set GH_TOKEN, or install ghapp")
            self._token = subprocess.run([ghapp, "auth", "token"], check=True, capture_output=True,
                                         text=True).stdout.strip()
            return self._token

    def _request(self, url: str, accept: str) -> Any:
        for attempt in range(6):
            req = urllib.request.Request(url, headers={
                "Authorization": f"Bearer {self.token()}", "Accept": accept,
                "X-GitHub-Api-Version": "2022-11-28", "User-Agent": "pulp-reuse-policy-replay"})
            opener = urllib.request.build_opener(_CredentialSafeRedirect)
            try:
                self.calls += 1
                resp = opener.open(req, timeout=120)
                remaining = resp.headers.get("x-ratelimit-remaining")
                if remaining is not None and int(remaining) < self.reserve:
                    reset = int(resp.headers.get("x-ratelimit-reset", "0"))
                    wait = max(0, reset - int(time.time())) + 5
                    print(f"collect: rate limit reserve reached ({remaining} left); sleeping {wait}s",
                          file=sys.stderr)
                    time.sleep(wait)
                return resp
            except urllib.error.HTTPError as err:
                if err.code == 401 and urllib.parse.urlsplit(err.url or url).netloc == "api.github.com":
                    self.token(refresh=True)
                    continue
                if err.code in (403, 429) and err.headers.get("x-ratelimit-remaining") == "0":
                    reset = int(err.headers.get("x-ratelimit-reset", "0"))
                    time.sleep(max(0, reset - int(time.time())) + 5)
                    continue
                if err.code >= 500:
                    time.sleep(2 ** attempt)
                    continue
                raise
            except (urllib.error.URLError, TimeoutError, ConnectionError):
                time.sleep(2 ** attempt)
        raise RuntimeError(f"GitHub request kept failing: {url}")

    def json(self, path: str) -> Any:
        url = path if path.startswith("http") else f"{API}/{path.lstrip('/')}"
        with self._request(url, "application/vnd.github+json") as resp:
            return json.loads(resp.read().decode("utf-8"))

    def job_log_lines(self, job_id: int) -> list[str]:
        """The whole job log, or TruncatedLog when the body is shorter than
        its declared length. Iterating a response that drops mid-stream just
        ends early, and a log cut off mid-ctest parses as a plausible short
        run (no receipt, an incomplete suite) rather than as an error."""
        url = f"{API}/repos/{self.repository}/actions/jobs/{job_id}/logs"
        with self._request(url, "application/vnd.github+json") as resp:
            try:
                body = resp.read()
            except http.client.IncompleteRead as err:
                raise TruncatedLog(f"job {job_id}: {len(err.partial)} bytes before the stream ended") from err
            declared = resp.headers.get("Content-Length")
            if declared is not None and int(declared) != len(body):
                raise TruncatedLog(f"job {job_id}: {len(body)} of {declared} bytes")
        return body.decode("utf-8", "replace").splitlines()


class TruncatedLog(RuntimeError):
    """A job log arrived shorter than the length the server declared."""


def _days(since: dt.datetime, until: dt.datetime) -> Iterator[str]:
    day = since.date()
    while day <= until.date():
        yield day.isoformat()
        day += dt.timedelta(days=1)


def record_platform(job: dict | None) -> str:
    """`<os>-<arch>` of the host that wrote a reuse record: its `platform`
    field, or for a record written before that field, its runner image."""
    if not job:
        return "unknown"
    if job.get("platform"):
        return str(job["platform"])
    fields = (job.get("runner_image") or {}).get("fields") or {}
    if fields.get("os") and fields.get("arch"):
        return f"{str(fields['os']).lower()}-{str(fields['arch']).lower()}"
    return "unknown"


class ListingShort(RuntimeError):
    """A run listing came back shorter than the API's own total_count for
    the same query."""

    def __init__(self, event: str, day: str, listed: int, total: Any, page: int) -> None:
        self.row = {"event": event, "day": day, "listed": listed, "total_count": total, "page": page}
        super().__init__(f"{event} runs created {day}: listed {listed} of total_count {total} after page {page}"
                         + (" (the 10-page cap)" if page >= 10 else ""))


class Collector:
    def __init__(self, gh: GitHub, out: Path, repo: Path, workers: int) -> None:
        self.gh = gh
        self.out = out
        self.repo = repo
        self.workers = workers
        self.cache = out / "cache"
        self.cache.mkdir(parents=True, exist_ok=True)
        self._git_lock = threading.Lock()
        self._commit_cache: dict[str, dict | None] = {}
        self.listing_shortfalls: list[dict] = []

    # -- cached reads ------------------------------------------------------
    def _cached(self, name: str, fetch: Callable[[], Any], keep: bool = True) -> Any:
        path = self.cache / name
        if keep and path.exists():
            with gzip.open(path, "rt", encoding="utf-8") as handle:
                return json.load(handle)
        value = fetch()
        if keep:
            path.parent.mkdir(parents=True, exist_ok=True)
            # Two workers can fetch the same key (a head run shared by several
            # groups); each writes its own temporary file, the last rename wins.
            tmp = path.with_name(f"{path.name}.{os.getpid()}.{threading.get_ident()}.tmp")
            with gzip.open(tmp, "wt", encoding="utf-8") as handle:
                json.dump(value, handle)
            tmp.replace(path)
        return value

    def list_runs(self, event: str, since: dt.datetime, until: dt.datetime) -> list[dict]:
        # A day's listing is cached only once it has settled: GitHub's
        # created-date filter has returned an empty page for a busy day a few
        # hours after it ended, and a cached empty day silently drops every
        # pair that needed one of its runs. An empty listing is never cached.
        settled = (dt.datetime.now(dt.timezone.utc).date() - dt.timedelta(days=RUN_LISTING_SETTLE_DAYS)).isoformat()
        runs: list[dict] = []
        for day in _days(since, until):
            def fetch(day=day) -> list[dict]:
                rows, page, total = [], 1, None
                while True:
                    doc = self.gh.json(f"repos/{self.gh.repository}/actions/workflows/{WORKFLOW}/runs"
                                       f"?event={event}&created={day}&per_page=100&page={page}")
                    if total is None:
                        total = doc.get("total_count")
                    batch = doc.get("workflow_runs", [])
                    rows += [{k: r.get(k) for k in ("id", "head_sha", "head_branch", "created_at",
                                                    "updated_at", "status", "conclusion", "event",
                                                    "run_attempt", "path")} for r in batch]
                    if len(batch) < 100 or page >= 10:
                        break
                    page += 1
                # A listing shorter than the count the API states for the same
                # query silently drops every pair needing one of the missing
                # runs. The first page's count is the floor: runs created
                # while the pages are read only add to it.
                listed = len({r["id"] for r in rows})
                if not isinstance(total, int) or listed < total:
                    raise ListingShort(event, day, listed, total, page)
                return rows
            name = f"runs/{event}-{day}.json.gz"
            try:
                rows = self._cached(name, fetch, keep=day <= settled)
            except ListingShort as err:
                # An instrument event either way: recorded in the manifest
                # when the second answer is whole, fatal when it is not.
                print(f"collect: {err}; asking again", file=sys.stderr)
                event_row = dict(err.row, whole_when_asked_again=False)
                self.listing_shortfalls.append(event_row)
                rows = self._cached(name, fetch, keep=day <= settled)
                event_row["whole_when_asked_again"] = True
            if not rows:
                # Never let an empty listing stand in for the day: drop it
                # and ask again, uncached.
                (self.cache / name).unlink(missing_ok=True)
                rows = self._cached(name, fetch, keep=False)
            runs += [r for r in rows if since <= _parse_time(r["created_at"]) <= until]
        return runs

    def jobs(self, run_id: int) -> list[dict]:
        def fetch() -> list[dict]:
            doc = self.gh.json(f"repos/{self.gh.repository}/actions/runs/{run_id}/jobs?per_page=100&filter=latest")
            return [{k: j.get(k) for k in ("id", "name", "status", "conclusion", "runner_name",
                                           "started_at", "completed_at")}
                    | {"steps": [{"name": s.get("name"), "conclusion": s.get("conclusion")}
                                 for s in j.get("steps") or []]}
                    for j in doc.get("jobs", [])]
        return self._cached(f"jobs/{run_id}.json.gz", fetch)

    def parsed_log(self, job_id: int) -> dict:
        def fetch() -> dict:
            for attempt in range(4):
                try:
                    return parse_job_log(self.gh.job_log_lines(job_id))
                except urllib.error.HTTPError as err:
                    if err.code not in (404, 410):
                        raise
                    # Expired past the log retention window: nothing is known.
                    return {"checkout_sha": None, "ctest": {"log_unavailable": True}, "tests": [],
                            "receipt_issued": None}
                except (TruncatedLog, ConnectionError, TimeoutError, urllib.error.URLError):
                    if attempt == 3:
                        raise  # never cache a partial log as if it were the run
                    time.sleep(2 ** attempt)
            raise AssertionError("unreachable")
        try:
            return self._cached(f"logs-v{PARSER_VERSION}/{job_id}.json.gz", fetch)
        except TruncatedLog:
            # Unknown for this collect, and not cached, so the next one retries.
            return {"checkout_sha": None, "ctest": {"log_unavailable": True}, "tests": [],
                    "receipt_issued": None}

    def decision(self, job_id: int) -> str | None:
        def fetch() -> list:
            return self.gh.json(f"repos/{self.gh.repository}/check-runs/{job_id}/annotations?per_page=100")
        verdict = None
        for ann in self._cached(f"annotations/{job_id}.json.gz", fetch):
            if ann.get("title") != "shipyard-receipt-decision":
                continue
            try:
                note = json.loads(ann.get("message") or "{}")
            except json.JSONDecodeError:
                continue
            if note.get("target") == "macos":
                verdict = note.get("verdict")
        return verdict

    def required_contexts(self, head_sha: str, required: tuple[str, ...],
                          as_of: str | None = None) -> dict[str, list[str]] | None:
        """The required contexts other than macos that were red, and those with
        no completed check-run, on the head as of `as_of` (the group's
        creation). None when the head's check-runs cannot be read."""
        def fetch() -> list:
            rows, page = [], 1
            while True:
                doc = self.gh.json(f"repos/{self.gh.repository}/commits/{head_sha}/check-runs?per_page=100&page={page}")
                batch = doc.get("check_runs", [])
                rows += [{k: c.get(k) for k in ("name", "conclusion", "completed_at")} for c in batch]
                if len(batch) < 100 or page >= 5:
                    return rows
                page += 1
        try:
            runs = self._cached(f"checks/{head_sha}.json.gz", fetch)
        except urllib.error.HTTPError:
            return None
        latest: dict[str, dict] = {}
        for cr in runs:
            name = cr.get("name")
            if as_of and (not cr.get("completed_at") or cr["completed_at"] > as_of):
                continue
            if name and (name not in latest or str(cr.get("completed_at") or "") >= str(latest[name].get("completed_at") or "")):
                latest[name] = cr
        out: dict[str, list[str]] = {"red": [], "absent": []}
        for context in required:
            if context == "macos":
                continue  # the full-suite ctest facts stand in for the head's own macos check
            cr = latest.get(context)
            if cr is None:
                out["absent"].append(context)
            elif cr.get("conclusion") not in GREEN_CONCLUSIONS:
                out["red"].append(context)
        return out

    def reuse_record(self, run_id: str) -> dict:
        """What a run's `reuse-record-macos` artifact says about its build:
        `targets` (per CMake target: digest, type, artifacts, dependencies),
        `link` (per executable: direct objects and the archive members its
        link pulled, names expanded), `executables` (test id -> the
        executable it ran), `binaries` (executable -> sha256 of the bytes
        the job ran), the codemodel's `digest_schema` and `generated_headers`
        coverage, and `declared_commit_bound` (executables whose tests the
        record marks `commit_bound`, plus codemodel targets flagged so; None
        when the job did not declare them), and `deps` (object -> the
        repo-relative sources and headers its compile read, a precompiled
        header's own reads included, plus `members`: archive -> member name
        -> objects). A part the run did not record is None."""
        def member(zf: zipfile.ZipFile, prefix: str) -> dict | None:
            name = next((n for n in zf.namelist() if Path(n).name.startswith(prefix)), None)
            return json.loads(zf.read(name)) if name else None

        def fetch() -> dict:
            empty = {"targets": None, "link": None, "executables": None, "binaries": None,
                     "digest_schema": None, "generated_headers": None, "declared_commit_bound": None,
                     "deps": None}
            blob = self.record_zip(run_id)
            if blob is None:
                return empty
            with zipfile.ZipFile(io.BytesIO(blob)) as zf:
                # The gate's alias jobs write a no-suite record under the same
                # artifact name from a Linux runner: only a macOS host's record
                # describes the macOS build.
                if not record_platform(member(zf, "job.json")).startswith("darwin-"):
                    return empty
                model, links, identity = member(zf, "codemodel-"), member(zf, "link-members-"), member(zf, "identity.json")
                deps_doc = member(zf, "object-deps-")
                tests = None
                # Executables of tests the record marks commit_bound. A row
                # with no verdict (null: the job had no codemodel) makes the
                # whole declaration unknown.
                bound_exes: set[str] = set()
                bound_known = False
                name = next((n for n in zf.namelist() if Path(n).name == "tests.jsonl"), None)
                if name:
                    tests = {}
                    bound_known = True
                    for line in zf.read(name).decode("utf-8", "replace").splitlines():
                        if not line.strip():
                            continue
                        row = json.loads(line)
                        exe = (row.get("executable") or "").removeprefix("<build>/")
                        if exe:
                            tests[row["test_id"]] = exe
                        if row.get("commit_bound") is None:
                            bound_known = False
                        elif row["commit_bound"] and exe:
                            bound_exes.add(exe)
            # A record link_members cannot vouch for (unknown schema, an
            # unmodelled kind such as a shared library, a link it could not
            # see) is no record: every reader then rebuilds as if none existed.
            link = None
            if links is not None and link_members.unusable(links) is None:
                names = links.get("members") or {}
                scoped = link_members.shared_scope(links)
                link = {exe.removeprefix("<build>/"): {
                            "objects": [o.removeprefix("<build>/") for o in rec.get("objects") or []],
                            "members": {a.removeprefix("<build>/"): (list(names.get(a) or []) if arc.get("whole") else
                                                                    [names[a][i] for i in arc.get("members") or []
                                                                     if a in names and i < len(names[a])])
                                        for a, arc in (rec.get("archives") or {}).items()}}
                        for exe, rec in (links.get("executables") or {}).items()
                        # A loader of a build-produced shared library is not
                        # keyed (shared_scope); left out, it reads unrecorded.
                        if rec.get("kind", "executable") != "shared"
                        and exe not in scoped}
            targets = None if model is None else {
                n: {k: t.get(k) for k in ("digest", "type", "artifacts", "dependencies")}
                for n, t in (model.get("targets") or {}).items()}
            binaries = None if identity is None else {
                exe.removeprefix("<build>/"): rec.get("sha256")
                for exe, rec in (identity.get("executables") or {}).items() if exe.startswith("<build>/")}
            # Declared only when the build said which targets are commit-bound
            # and every test row carries a verdict; the codemodel's own flags
            # add bound targets no test of this job ran.
            declared = None
            if bound_known and model is not None and isinstance(model.get("commit_bound_declared"), list):
                declared = sorted(bound_exes | {a.removeprefix("<build>/") for t in (model.get("targets") or {}).values()
                                                if t.get("commit_bound") and t.get("type") in ("EXECUTABLE", "MODULE_LIBRARY")
                                                for a in t.get("artifacts") or []})
            return {"targets": targets, "link": link, "executables": tests, "binaries": binaries,
                    "digest_schema": None if model is None else model.get("schema"),
                    "generated_headers": None if model is None else model.get("generated_headers"),
                    "declared_commit_bound": declared, "deps": recorded_deps(deps_doc)}
        return self._cached(f"record-v8/{run_id}.json.gz", fetch)

    def record_zip(self, run_id: str) -> bytes | None:
        """The run's `reuse-record-macos` artifact as downloaded, or None when
        it has none. Kept under `cache/record-zips/`, so every reader shares
        one download and the record outlives the artifact's retention."""
        path = self.cache / "record-zips" / f"{run_id}.zip"
        if path.exists():
            return path.read_bytes()
        listing = self.gh.json(f"repos/{self.gh.repository}/actions/runs/{run_id}/artifacts?per_page=100")
        art = next((a for a in listing.get("artifacts", [])
                    if a.get("name") == REUSE_RECORD_ARTIFACT and not a.get("expired")), None)
        if art is None:
            return None
        with self.gh._request(art["archive_download_url"], "application/vnd.github+json") as resp:
            blob = resp.read()
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(f"{path.name}.{os.getpid()}.{threading.get_ident()}.tmp")
        tmp.write_bytes(blob)
        tmp.replace(path)
        return blob

    def registration_rows(self, run_id: str) -> dict[str, dict] | None:
        """Test name -> {command, properties}: every ctest registration the
        run's reuse record projected, or None when it recorded none."""
        def fetch() -> dict | None:
            blob = self.record_zip(run_id)
            if blob is None:
                return None
            with zipfile.ZipFile(io.BytesIO(blob)) as zf:
                name = next((n for n in zf.namelist() if Path(n).name.startswith("registrations-")), None)
                if name is None:
                    return None
                doc = json.loads(zf.read(name))
            return {row["name"]: {"command": list(row.get("command") or []),
                                  "properties": dict(row.get("properties") or {})}
                    for row in (entry.get("row") or {} for entry in doc.get("rows") or []) if row.get("name")}
        return self._cached(f"registrations-v2/{run_id}.json.gz", fetch)

    def codemodel_targets(self, run_id: str) -> dict[str, dict] | None:
        """The per-target codemodel digests a run recorded, or None."""
        return self.reuse_record(run_id)["targets"]

    def merged_at(self, since: dt.datetime) -> dict[int, str | None]:
        """merged_at per closed pull request updated since `since`."""
        out: dict[int, str | None] = {}
        page = 1
        while page <= 100:
            batch = self.gh.json(f"repos/{self.gh.repository}/pulls?state=closed&sort=updated"
                                 f"&direction=desc&per_page=100&page={page}")
            for pr in batch:
                out[int(pr["number"])] = pr.get("merged_at")
            if len(batch) < 100 or _parse_time(batch[-1]["updated_at"]) < since:
                return out
            page += 1
        return out

    # -- git ---------------------------------------------------------------
    def _git(self, *args: str, check: bool = True, stdin: str | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(["git", "-C", str(self.repo), *args], capture_output=True, text=True,
                              check=check, input=stdin, env=self._git_env)

    @property
    def _git_env(self) -> dict[str, str]:
        """Read commits through any shallow grafts in the clone.

        A shared clone can carry grafts that some other tool's `--depth`
        fetch wrote; they make a merge commit look parentless and cut main's
        history short. Parents and ancestry must come from the commit
        objects, so point git at an empty shallow file for these reads."""
        env = getattr(self, "_env", None)
        if env is None:
            empty = self.cache / "empty-shallow"
            empty.parent.mkdir(parents=True, exist_ok=True)
            empty.write_text("")
            # GIT_NO_LAZY_FETCH: a missing object in a partial clone reads as
            # missing (commit() then asks the API) instead of fetching into it.
            env = self._env = {**os.environ, "GIT_SHALLOW_FILE": str(empty), "GIT_NO_LAZY_FETCH": "1"}
        return env

    def _read_commits(self, shas: list[str]) -> dict[str, dict]:
        """Tree and parents of every local commit among `shas`, in two git calls."""
        if not shas:
            return {}
        check = self._git("cat-file", "--batch-check", check=False, stdin="\n".join(shas) + "\n")
        present = [line.split()[0] for line in check.stdout.splitlines()
                   if len(line.split()) == 3 and line.split()[1] == "commit"]
        if not present:
            return {}
        log = self._git("log", "--no-walk=unsorted", "--format=%H %T %P", "--stdin", check=False,
                        stdin="\n".join(present) + "\n")
        found: dict[str, dict] = {}
        for line in log.stdout.splitlines():
            sha, tree, *parents = line.split()
            found[sha] = {"tree": tree, "parents": parents, "local": True}
        return found

    def prime_commits(self, shas: Iterable[str]) -> None:
        """Read tree and parents of the local ones among `shas` in one pass.

        Never fetches: the collector reads the clone it is given and writes
        nothing to it: a by-sha fetch into a shallow or partial clone can add
        shallow grafts that truncate history for every worktree sharing it.
        A commit that is not local is described from the API by commit()."""
        wanted = [s for s in dict.fromkeys(shas) if s]
        with self._git_lock:
            self._commit_cache.update(self._read_commits(
                [s for s in wanted if not (self._commit_cache.get(s) or {}).get("local")]))

    def commit(self, sha: str | None) -> dict | None:
        if not sha:
            return None
        with self._git_lock:
            if sha not in self._commit_cache:
                res = self._git("show", "-s", "--format=%T %P", sha, check=False)
                if not res.returncode:
                    tree, *parents = res.stdout.split()
                    self._commit_cache[sha] = {"tree": tree, "parents": parents, "local": True}
                else:
                    # An ejected group's merge commit is often no longer
                    # fetchable, but the API still describes it.
                    def fetch() -> dict | None:
                        try:
                            doc = self.gh.json(f"repos/{self.gh.repository}/git/commits/{sha}")
                            return {"tree": doc["tree"]["sha"], "local": False,
                                    "parents": [p["sha"] for p in doc.get("parents", [])]}
                        except (urllib.error.HTTPError, KeyError):
                            return None
                    # A commit object never changes, so its API answer is cached on disk.
                    self._commit_cache[sha] = self._cached(f"commits/{sha}.json.gz", fetch)
            return self._commit_cache[sha]

    def diff_files(self, a: str, b: str) -> list[str] | None:
        res = self._git("diff", "--no-renames", "--name-only", a, b, check=False)
        return None if res.returncode else sorted(p for p in res.stdout.splitlines() if p)

    def entry_delta(self, base: str, group_sha: str) -> list[str] | None:
        """The files a merge group's own entry changed: its commit against its
        first parent (`merge_group.base_sha`, the previous speculative group
        when entries are queued ahead), renames listed as two paths.

        Read from the local clone when both commits are there, else from the
        API's compare, which lists at most 300 files for the whole comparison
        and may page them: every page is read until one comes back short, so
        a delta is only returned when its end was seen. A delta at the 300
        cap, a page that cannot be read, a status other than `ahead`, or any
        read error is None (unreadable), never a short list, so a policy
        reading it fails closed."""
        a, b = self.commit(base), self.commit(group_sha)
        if a and b and a.get("local") and b.get("local"):
            files = self.diff_files(base, group_sha)
            return files if files else None

        per_page, cap = 100, 300

        def fetch() -> list[str] | None:
            out: set[str] = set()
            listed = 0
            for page in range(1, cap // per_page + 2):
                try:
                    doc = self.gh.json(f"repos/{self.gh.repository}/compare/{base}...{group_sha}"
                                       f"?per_page={per_page}&page={page}")
                except urllib.error.HTTPError:
                    return None
                # Every page, not just the first, must say `ahead` and carry a
                # `files` list: a malformed later page is unreadable, never an
                # empty last page that would end a truncated delta early.
                if not isinstance(doc, dict) or doc.get("status") != "ahead":
                    return None
                rows = doc.get("files")
                if not isinstance(rows, list) or (page == 1 and not rows):
                    return None
                if not all(isinstance(row, dict) for row in rows):
                    return None
                listed += len(rows)
                if listed >= cap:
                    return None
                for row in rows:
                    out.add(row.get("filename") or "")
                    if row.get("previous_filename"):
                        out.add(row["previous_filename"])
                if len(rows) < per_page:
                    return None if "" in out else sorted(out)
            return None
        # Keyed apart from the single-page reads cached before every page was
        # read: one of those can hold a truncated list.
        return self._cached(f"compare-paged/{base}-{group_sha}.json.gz", fetch)

    def drift(self, head: dict, group: dict) -> tuple[list[str] | None, str | None]:
        """Files that differ between the head run's and the group's checkouts.

        When either merge commit is not available locally, both are merges of
        the same PR head, so every differing file changed between the two
        bases: that base diff is a SUPERSET of the drift, which can only make
        a drift look less inert, never more."""
        if head["merge_tree"] == group["merge_tree"]:
            return [], "trees"
        a, b = self.commit(head["checkout_sha"]), self.commit(group["checkout_sha"])
        if a and b and a.get("local") and b.get("local"):
            return self.diff_files(head["checkout_sha"], group["checkout_sha"]), "trees"
        if head["checkout_parents"][1] != group["checkout_parents"][1]:
            return None, None
        self.prime_commits([head["base_sha"], group["base_sha"]])
        files = self.diff_files(head["base_sha"], group["base_sha"])
        return (files, "bases") if files else (None, None)

    def script_inputs_at(self, rev: str) -> dict | None:
        """The checked-in script-input list at `rev`, or None when it cannot
        be read. A run's checkout is a merge commit GitHub made, which the
        local clone has usually never fetched (and the collector never
        fetches), so a commit missing locally is read through the API."""
        # One fragment per entry since the list was split; a revision the
        # local clone holds is read from the object store (either layout). A
        # revision missing locally is read through the API, which serves the
        # single file of older revisions; a fragment-layout revision it cannot
        # assemble stays unread (its script tests count as run).
        import script_inputs_store
        fragments = script_inputs_store.FRAGMENT_DIR.as_posix()
        listed = self._git("ls-tree", "-d", "--name-only", rev, "--", fragments, check=False)
        if listed.returncode == 0 and listed.stdout.strip() == fragments:
            try:
                return script_inputs_store.load_ref(Path(self.repo), rev, env=self._git_env)
            except script_inputs_store.StoreError:
                return None
        return self.json_at(rev, script_inputs_store.LEGACY_LIST.as_posix(), "script-inputs")

    def json_at(self, rev: str, path: str, cache: str) -> dict | None:
        """A checked-in JSON file at `rev` (local clone, then the API, cached
        under `cache/`), or None when it cannot be read or parsed."""
        res = self._git("show", f"{rev}:{path}", check=False)
        text = None if res.returncode else res.stdout
        if text is None and self.gh is not None and re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", rev):
            def fetch() -> str | None:
                url = f"{API}/repos/{self.gh.repository}/contents/{path}?ref={rev}"
                try:
                    with self.gh._request(url, "application/vnd.github.raw+json") as resp:
                        return resp.read().decode("utf-8")
                except urllib.error.HTTPError as err:
                    if err.code == 404:
                        return None  # absent at that commit: cached
                    raise
            try:
                text = self._cached(f"{cache}/{rev}.json.gz", fetch)
            except (urllib.error.URLError, RuntimeError, OSError, UnicodeDecodeError):
                text = None  # a failed fetch is unread (its script tests run), and is not cached
        if text is None:
            return None
        try:
            return json.loads(text)
        except json.JSONDecodeError:
            return None

    def input_list_at(self, rev: str) -> set[str] | None:
        doc = self.script_inputs_at(rev)
        if doc is None:
            return None
        return {i.rstrip("/") for entry in doc.get("tests", {}).values() for i in entry.get("inputs", [])}

    def declared_input_hits(self, group: dict, files: list[str]) -> list[str] | None:
        """Drifted files a script test declares, by the list at the group's
        checkout, or (not available locally) the union of its parents' lists."""
        inputs = self.input_list_at(group["checkout_sha"])
        if inputs is None:
            lists = [self.input_list_at(p) for p in group["checkout_parents"]]
            if any(lst is None for lst in lists):
                return None
            inputs = set().union(*lists)
        return sorted(f for f in files if any(f == i or f.startswith(i + "/") for i in inputs))

    # -- runs --------------------------------------------------------------
    @staticmethod
    def ctest_job(jobs: list[dict]) -> dict | None:
        for pattern in CTEST_JOB_NAMES:
            for job in jobs:
                if (pattern.match(job.get("name") or "") and job.get("runner_name")
                        and not str(job.get("runner_name")).startswith("GitHub Actions")
                        and job.get("conclusion") in ("success", "failure")):
                    return job
        return None

    def record_coverage(self, runs: Iterable[dict], since: str = RECORDING_SINCE) -> dict:
        """Completed runs whose macOS suite job executed a test step (it
        concluded success or failure) but that published no reuse record.
        A cancelled or skipped job ran nothing, and a job whose runner was
        lost (its later steps have no conclusion) never reached its
        record step (its later steps have no conclusion); neither is
        counted, the second is reported as `interrupted`. 0 is the expected reading; anything else is a
        recording that went missing although the suite ran."""
        executed, missing, interrupted = 0, [], []
        for run in runs:
            if run.get("status") != "completed" or run["created_at"] < since:
                continue
            job = self.ctest_job(self.jobs(run["id"]))
            if job is None:
                continue
            steps = job.get("steps") or []
            record_step = next((st for st in steps if str(st.get("name", "")).startswith(RECORD_STEP_PREFIX)), None)
            lost = (record_step is not None and record_step.get("conclusion") is None
                    and any(st.get("conclusion") is None for st in steps))
            ran_tests = any(str(st.get("name", "")).startswith("Test") and st.get("conclusion") in ("success", "failure")
                            for st in steps)
            if lost or not ran_tests:
                # The runner went away before the record step could run (its
                # later steps carry no conclusion): no step was left to warn.
                if lost:
                    interrupted.append({"run_id": str(run["id"]), "job_id": job["id"], "runner": job.get("runner_name"),
                                        "tests_ran": ran_tests})
                continue
            executed += 1
            listing = self._cached(f"artifacts/{run['id']}.json.gz", lambda r=run: [
                a.get("name") for a in self.gh.json(
                    f"repos/{self.gh.repository}/actions/runs/{r['id']}/artifacts?per_page=100").get("artifacts", [])])
            if not any(n == REUSE_RECORD_ARTIFACT or str(n).startswith(REUSE_RECORD_ARTIFACT + "-attempt-")
                       for n in listing):
                missing.append({"run_id": str(run["id"]), "event": run.get("event"), "job_id": job["id"],
                                "job_conclusion": job.get("conclusion")})
        return {"since": since, "executed_jobs": executed, "without_record": len(missing),
                "runs_without_record": missing[:50], "interrupted_jobs": len(interrupted),
                "interrupted": interrupted[:50]}

    def run_record(self, run: dict, kind: str, pr: int | None, head_sha: str | None) -> tuple[dict, list[dict]]:
        jobs = self.jobs(run["id"])
        job = self.ctest_job(jobs)
        parsed = self.parsed_log(job["id"]) if job else {"checkout_sha": None, "ctest": {}, "tests": [],
                                                           "receipt_issued": None}
        checkout = parsed["checkout_sha"]
        if checkout is None and kind == "merge_group":
            # The job never checked out (reused, no native input, cancelled
            # before checkout, log expired): the group's commit is still
            # exactly the run's own head, and no suite ran on it.
            checkout = run["head_sha"]
        commit = self.commit(checkout)
        record = {
            "schema": RUN_SCHEMA, "run_id": str(run["id"]), "run_kind": kind, "pr": pr,
            "head_sha": head_sha, "group_sha": run["head_sha"] if kind == "merge_group" else None,
            "workflow_head_sha": run["head_sha"], "created_at": run["created_at"],
            "completed_at": run.get("updated_at"), "run_conclusion": run.get("conclusion"),
            "job_id": job["id"] if job else None, "job_conclusion": job["conclusion"] if job else None,
            "runner_name": job.get("runner_name") if job else None, "runner_image": None,
            "checkout_sha": checkout,
            "checkout_parents": commit["parents"] if commit else None,
            "base_sha": commit["parents"][0] if commit and commit["parents"] else None,
            "merge_tree": commit["tree"] if commit else None,
            "ctest": parsed["ctest"], "receipt_issued": parsed["receipt_issued"],
            # A build failure got as far as checking out and never reached ctest;
            # a job that failed before checkout (a cancelled leg) ran nothing.
            "build_failed": bool(job and job["conclusion"] == "failure" and parsed["checkout_sha"]
                                 and not parsed["ctest"].get("ran")),
            "required_contexts_green": None, "observed_decision": None,
        }
        if kind == "merge_group":
            reuse_job = next((j for j in jobs if j.get("name") == "protected-receipt-reuse"
                              and j.get("conclusion") == "success"), None)
            if reuse_job:
                record["observed_decision"] = self.decision(reuse_job["id"])
            # The required `macos` check as the merge queue saw it (the native
            # leg or the bootstrap that owns the name), and the entry's own
            # delta: what the entry-delta policies and their ALLGREEN
            # attribution read.
            macos = next((j for j in jobs if j.get("name") == "macos"), None)
            record["macos_conclusion"] = macos.get("conclusion") if macos else None
            record["macos_minutes"] = _job_minutes(macos)
            parents = record["checkout_parents"] or []
            record["first_parent_delta_files"] = (self.entry_delta(parents[0], checkout)
                                                  if len(parents) == 2 else None)
        return record, parsed["tests"]

    def collect(self, since: dt.datetime, until: dt.datetime, lookback_days: int = 7,
                groups_only: bool = False) -> dict:
        """`groups_only` records merge groups and no PR-head runs: enough for a
        policy that reads only the group (entry-delta-docs), at a fraction of
        the API calls. Every pair then has no head candidate."""
        groups = self.list_runs("merge_group", since, until)
        groups = [g for g in groups if QUEUE_BRANCH_RE.match(g.get("head_branch") or "")
                  and g.get("status") == "completed"]
        print(f"collect: {len(groups)} completed merge-group runs", file=sys.stderr)
        heads_listing = ([] if groups_only else
                         self.list_runs("pull_request", since - dt.timedelta(days=lookback_days), until))
        by_head: dict[str, list[dict]] = {}
        for run in heads_listing:
            if run.get("status") == "completed":
                by_head.setdefault(run["head_sha"], []).append(run)

        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            for _ in pool.map(lambda g: self.jobs(g["id"]) and None, groups):
                pass
        group_logs = [self.ctest_job(self.jobs(g["id"])) for g in groups]
        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            # Warm the log cache only; keeping the parses would hold every
            # run's per-test rows in memory at once.
            for _ in pool.map(lambda j: j and self.parsed_log(j["id"]) and None, group_logs):
                pass
        self.prime_commits([self.parsed_log(j["id"])["checkout_sha"] for j in group_logs if j]
                            + [g["head_sha"] for g in groups])

        def warm_entry_delta(g: dict) -> None:
            # Each compare is a slow API read; warm the cache in parallel so
            # run_record's own call below is a cache hit.
            commit = self.commit(g["head_sha"])
            if commit and len(commit["parents"]) == 2:
                self.entry_delta(commit["parents"][0], g["head_sha"])
        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            for _ in pool.map(warm_entry_delta, groups):
                pass

        runs: dict[str, dict] = {}
        pairs: list[dict] = []
        group_records: list[dict] = []
        for g in groups:
            pr = int(QUEUE_BRANCH_RE.match(g["head_branch"]).group("pr"))
            commit = self.commit(g["head_sha"])
            head_sha = commit["parents"][1] if commit and len(commit["parents"]) == 2 else None
            record, group_tests = self.run_record(g, "merge_group", pr, head_sha)
            runs[record["run_id"]] = record
            self.write_tests(record, group_tests)  # written now: 21k rows per run add up
            group_records.append(record)

        # Head candidates: completed PR-head runs of the same head created before
        # the group, latest first; logs are read until the first eligible one.
        def head_candidates(group: dict) -> list[dict]:
            created = _parse_time(group["created_at"])
            cands = [r for r in by_head.get(group["head_sha"] or "", []) if _parse_time(r["created_at"]) < created]
            return sorted(cands, key=lambda r: r["created_at"], reverse=True)

        required = _required_contexts(self.repo)

        def resolve_heads(group: dict) -> list[dict]:
            out = []
            for cand in head_candidates(group):
                if not self.ctest_job(self.jobs(cand["id"])):
                    continue
                out.append(cand)
                job = self.ctest_job(self.jobs(cand["id"]))
                parsed = self.parsed_log(job["id"])
                ctest = parsed["ctest"]
                if ctest.get("complete") and ctest.get("failed") == 0:
                    break
            return out

        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            resolved = list(pool.map(resolve_heads, group_records))
        self.prime_commits([self.parsed_log(self.ctest_job(self.jobs(c["id"]))["id"])["checkout_sha"]
                             for cands in resolved for c in cands])

        queue_commits = {g["group_sha"]: g for g in group_records}
        merged_at = self.merged_at(since - dt.timedelta(days=lookback_days))
        head_ids: list[list[str]] = []
        for group, cands in zip(group_records, resolved):
            ids = []
            for cand in cands:
                record, head_tests = self.run_record(cand, "pr_head", group["pr"], cand["head_sha"])
                group_selected = reference_selected(group, group_records)
                executed = record["ctest"].get("executed") or 0
                record["ctest"]["full_suite"] = (bool(group_selected) and
                                                 executed * 100 >= MIN_SELECTED_PERCENT * group_selected)
                if record["run_id"] not in runs:
                    runs[record["run_id"]] = record
                    self.write_tests(record, head_tests)
                ids.append(record["run_id"])
            head_ids.append(ids)

        def build_pair(item: tuple[dict, list[str]]) -> dict:
            group, ids = item
            head_rows = []
            for run_id in ids:
                record = runs[run_id]
                drift = hits = source = None
                if not validate_run(record) and not validate_run(group):
                    drift, source = self.drift(record, group)
                    if drift:
                        hits = self.declared_input_hits(group, drift)
                    elif drift == []:
                        hits = []
                contexts = None
                if record["ctest"].get("complete") and record["ctest"].get("failed") == 0:
                    contexts = self.required_contexts(record["head_sha"], required, group["created_at"])
                head_rows.append({
                    "run_id": run_id, "drift_files": drift, "drift_source": source,
                    "drift_declared_input_hits": hits,
                    "required_contexts_green": None if contexts is None else not (contexts["red"] or contexts["absent"]),
                    "required_contexts_red": None if contexts is None else contexts["red"],
                    "required_contexts_absent": None if contexts is None else contexts["absent"]})
            return {"schema": PAIR_SCHEMA, "pr": group["pr"], "head_sha": group["head_sha"],
                    "group_run_id": group["run_id"], "heads": head_rows,
                    "stacked": _stacked(group, queue_commits, merged_at, self)}

        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            pairs = list(pool.map(build_pair, zip(group_records, head_ids)))

        self.record_attribution(group_records, since, until)

        for record in runs.values():
            record["rejected"] = validate_run(record)

        self.write(runs, pairs)
        manifest = {
            "schema": "pulp-reuse-replay-corpus/v1", "repository": self.gh.repository,
            "since": since.isoformat(), "until": until.isoformat(), "groups_only": groups_only,
            "merge_groups": len(group_records),
            "pairs_with_head_run": sum(1 for p in pairs if p["heads"]),
            "head_runs": sum(1 for r in runs.values() if r["run_kind"] == "pr_head"),
            "rejected_runs": sum(1 for r in runs.values() if r["rejected"]),
            "record_coverage": self.record_coverage(groups + [r for r in heads_listing
                                                              if since <= _parse_time(r["created_at"]) <= until]),
            "listing_shortfalls": self.listing_shortfalls,
            "api_calls": self.gh.calls,
        }
        (self.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        return manifest

    # -- entry-delta attribution facts ------------------------------------
    # What reuse_policy_replay's ALLGREEN attribution of `entry-delta-docs`
    # reads: per merge group, whether it landed on main and the main commit
    # its batch sits on; and, for a group whose own entry is docs-only and
    # that failed, the pull request's merge, the group that landed it, the
    # first main push run containing that merge, the non-test CMake files
    # naming a delta path, and per failing test its tier, declared inputs or
    # executable sources. Anything unread is None, which the scorer treats as
    # "the docs delta may have caused it".

    def _is_ancestor(self, sha: str | None, ref: str = "origin/main") -> bool | None:
        if not sha:
            return None
        res = self._git("merge-base", "--is-ancestor", sha, ref, check=False)
        return {0: True, 1: False}.get(res.returncode)

    def main_base(self, group: dict, queue_commits: dict[str, dict],
                  pushes: list[dict], max_steps: int = 64) -> str | None:
        """Recover the protected base using observations made before each group.

        Current main ancestry cannot distinguish speculative predecessors that
        subsequently landed. A main push witnesses that its head was protected
        by that time; otherwise only a recorded predecessor can be walked.
        Missing history stays unknown, including a chain cut by the window.
        """
        current = group
        for _ in range(max_steps):
            base, created = current.get("base_sha"), current.get("created_at")
            if not base or not created:
                return None
            prior = [p for p in pushes if p.get("head_sha") and p.get("created_at")
                     and _parse_time(p["created_at"]) < _parse_time(created)]
            anchor = max(prior, key=lambda p: _parse_time(p["created_at"]), default=None)
            if anchor and self._is_ancestor(base, anchor["head_sha"]) is True:
                return base
            predecessor = queue_commits.get(base)
            if (not predecessor or not predecessor.get("created_at")
                    or _parse_time(predecessor["created_at"]) > _parse_time(created)):
                return None
            current = predecessor
        return None

    def pr_merge(self, pr: int) -> dict | None:
        def fetch() -> dict | None:
            try:
                doc = self.gh.json(f"repos/{self.gh.repository}/pulls/{pr}")
            except urllib.error.HTTPError:
                return None
            return {"merged_at": doc.get("merged_at"), "merge_commit_sha": doc.get("merge_commit_sha"),
                    "head_sha": (doc.get("head") or {}).get("sha")}
        return self._cached(f"pulls/{pr}.json.gz", fetch)

    def main_push_runs(self, since: dt.datetime) -> list[dict]:
        """Completed `push` runs of main, oldest first. Metadata only (id, sha,
        conclusion, time): no artifact of a push run is ever read, so
        this is the one place the collector lists the `push` event."""
        runs = self.list_runs(PUSH_METADATA_EVENT, since, dt.datetime.now(dt.timezone.utc))
        return sorted((r for r in runs if r.get("head_branch") == "main" and r.get("status") == "completed"),
                      key=lambda r: r["created_at"])

    def first_push_containing(self, merge: dict | None, pushes: list[dict]) -> dict | None:
        """The first completed `push` run of main whose head contains the merge."""
        if not merge or not merge.get("merged_at") or not merge.get("merge_commit_sha"):
            return None
        landed = _parse_time(merge["merged_at"])
        for run in pushes:
            # A cancelled or skipped run proved nothing about the tree.
            if _parse_time(run["created_at"]) < landed or run.get("conclusion") not in ("success", "failure"):
                continue
            if self._is_ancestor(merge["merge_commit_sha"], run["head_sha"]):
                return {"run_id": str(run["id"]), "conclusion": run.get("conclusion"),
                        "head_sha": run["head_sha"], "created_at": run["created_at"]}
        return None

    def _grep_naming(self, rev: str, needles: list[str], pathspecs: list[str]) -> list[str] | None:
        """Files at `rev` under `pathspecs` naming any needle as a literal."""
        found: set[str] = set()
        args = [a for n in needles for a in ("-e", n)]
        for start in range(0, max(len(pathspecs), 1), 400):
            chunk = pathspecs[start:start + 400]
            res = self._git("grep", "-F", "-l", *args, rev, "--", *chunk, check=False)
            if res.returncode not in (0, 1):
                return None
            found |= {line.split(":", 1)[1] for line in res.stdout.splitlines() if ":" in line}
        return sorted(found)

    def registrations(self, run_id: str) -> dict[str, dict] | None:
        """Test name -> {labels, command} from the run's reuse record."""
        def fetch() -> dict | None:
            listing = self.gh.json(f"repos/{self.gh.repository}/actions/runs/{run_id}/artifacts?per_page=100")
            art = next((a for a in listing.get("artifacts", [])
                        if a.get("name") == REUSE_RECORD_ARTIFACT and not a.get("expired")), None)
            if art is None:
                return None
            with self.gh._request(art["archive_download_url"], "application/vnd.github+json") as resp:
                blob = resp.read()
            with zipfile.ZipFile(io.BytesIO(blob)) as zf:
                name = next((n for n in zf.namelist() if Path(n).name.startswith("registrations-")), None)
                if name is None:
                    return None
                doc = json.loads(zf.read(name))
            out = {}
            for entry in doc.get("rows") or []:
                row = entry.get("row") or {}
                if row.get("name"):
                    out[row["name"]] = {"labels": list((row.get("properties") or {}).get("LABELS") or []),
                                        "command": list(row.get("command") or [])}
            return out
        try:
            return self._cached(f"registrations-v1/{run_id}.json.gz", fetch)
        except (urllib.error.URLError, RuntimeError, OSError, zipfile.BadZipFile, ValueError):
            return None

    def _json_in_clone(self, rev: str, path: str) -> dict | None:
        """A JSON file at `rev` from the local clone only (facts_rev is
        always local), or None when absent or unparsable."""
        res = self._git("show", f"{rev}:{path}", check=False)
        if res.returncode:
            return None
        try:
            return json.loads(res.stdout)
        except json.JSONDecodeError:
            return None

    def facts_rev(self, record: dict) -> str | None:
        # Only the tested checkout supplies its declarations and source bytes.
        # Even its parent can have different inputs or deterministic-tier rules.
        sha = record.get("checkout_sha")
        commit = self.commit(sha)
        return sha if commit and commit.get("local") else None

    def test_facts(self, record: dict, failing: list[str], rev: str | None, delta: list[str]) -> dict[str, dict]:
        if rev is None:
            return {name: {"kind": "unknown", "deterministic": None, "declared_inputs": None,
                           "executable": None, "sources_naming_delta": None} for name in failing}
        record_doc = self.reuse_record(record["run_id"])
        regs = self.registrations(record["run_id"])
        drift = self._json_in_clone(rev, "tools/ci/drift_fast.json") or None
        tier_labels = set((drift or {}).get("ctest_labels") or [])
        tier_names = {t.get("name") for t in (drift or {}).get("tests") or [] if isinstance(t, dict)}
        executables = record_doc.get("executables") or {}
        link, deps = record_doc.get("link"), record_doc.get("deps")
        out: dict[str, dict] = {}
        for name in failing:
            reg = (regs or {}).get(name)
            deterministic = None
            if regs is not None and drift is not None:
                labels = set((reg or {}).get("labels") or [])
                deterministic = bool(labels & tier_labels) or name in tier_names
            facts = {"kind": "unknown", "deterministic": deterministic, "declared_inputs": None,
                     "executable": None, "sources_naming_delta": None}
            fragment = self._json_in_clone(rev, f"{SCRIPT_INPUTS_PATH}/tests/{name}.json")
            exe = executables.get(name)
            if fragment is not None:
                rec = fragment.get("record") or {}
                facts["kind"] = "script"
                facts["declared_inputs"] = sorted(set(rec.get("inputs") or []) | {rec.get("entry") or ""} - {""})
            elif exe:
                facts["kind"], facts["executable"] = "compiled", exe
                sources = self._executable_sources(exe, link, deps)
                if sources is not None:
                    facts["sources_naming_delta"] = self._grep_naming(rev, delta, sorted(sources))
                exe_doc = self._json_in_clone(rev, f"{SCRIPT_INPUTS_PATH}/executables/{Path(exe).name}.json")
                if exe_doc and exe_doc.get("inputs"):
                    facts["declared_inputs"] = sorted(exe_doc["inputs"])
            elif reg and reg.get("command") and re.search(r"(?i)python|bash|(^|/)sh$|node|zsh",
                                                           str(reg["command"][0])):
                facts["kind"] = "script"  # a script test with no declared-inputs record
            out[name] = facts
        return out

    @staticmethod
    def _executable_sources(exe: str, link: dict | None, deps: dict | None) -> set[str] | None:
        """Every repo file an executable's link pulled objects compiled from,
        or None when any of its objects has no recorded reads."""
        if not link or not deps or exe not in link:
            return None
        objects = set(link[exe].get("objects") or [])
        for archive, members in (link[exe].get("members") or {}).items():
            if archive.startswith("/"):
                # A prebuilt archive outside the build tree (the toolchain's
                # runtime, a prebuilt Skia/Dawn) is compiled from no file of
                # this checkout, so it cannot read the delta.
                continue
            names = (deps.get("members") or {}).get(archive) or {}
            for member in members:
                if member not in names:
                    return None
                objects |= set(names[member])
        files: set[str] = set()
        for obj in objects:
            reads = (deps.get("objects") or {}).get(obj)
            if reads is None:
                return None
            files |= set(reads)
        return files

    def record_attribution(self, groups: list[dict], since: dt.datetime, until: dt.datetime) -> None:
        # Include observations before the window; insufficient history still
        # leaves the base unknown rather than inferring it from today's main.
        pushes = self.main_push_runs(since - dt.timedelta(days=7)) if groups else []
        queue_commits = {g["group_sha"]: g for g in groups if g.get("group_sha")}
        for g in groups:
            g["landed"] = self._is_ancestor(g.get("group_sha"))
            g["main_base"] = self.main_base(g, queue_commits, pushes)
        judged = []
        for g in groups:
            delta = g.get("first_parent_delta_files")
            if not delta or classify_changes.impact_class(list(delta)) != classify_changes.DOCS_ONLY:
                continue
            path = self.out / "tests" / f"{g['run_id']}.jsonl.gz"
            tests = list(read_jsonl(path)) if path.exists() else []
            failing = sorted({t["test_id"] for t in tests if t.get("outcome") in FAIL_OUTCOMES})
            if failing or g.get("build_failed") or g.get("macos_conclusion") == "failure":
                judged.append((g, failing))
        if not judged:
            return
        landed_groups = sorted((x for x in groups if x.get("landed") and x.get("macos_conclusion") == "success"),
                               key=lambda x: x["created_at"])
        for g, failing in judged:
            delta = list(g["first_parent_delta_files"])
            rev = self.facts_rev(g)
            g["facts_rev"] = rev
            g["delta_cmake_named"] = self._grep_naming(
                rev, delta, ["*CMakeLists.txt", "*.cmake", "*.cmake.in", ":!test/"]) if rev else None
            g["entry_test_facts"] = self.test_facts(g, failing, rev, delta)
            merge = self.pr_merge(g["pr"]) if g.get("pr") else None
            g["pr_merge"] = merge
            # The group that landed the merge: the first green group on main
            # whose commit contains it (the batch head under HEADGREEN, the
            # entry's own group under ALLGREEN).
            landing = None
            sha = (merge or {}).get("merge_commit_sha")
            if sha:
                landing = next((x for x in landed_groups if x["created_at"] >= g["created_at"]
                                and self._is_ancestor(sha, x["group_sha"])), None)
            g["landing_group_run_id"] = landing["run_id"] if landing else None
            g["landing_contains_merge"] = bool(landing)
            g["main_push_run"] = self.first_push_containing(merge, pushes)

    def write(self, runs: dict[str, dict], pairs: list[dict]) -> None:
        write_jsonl(self.out / "runs.jsonl", sorted(runs.values(), key=lambda r: r["created_at"]))
        write_jsonl(self.out / "pairs.jsonl", pairs)

    def write_tests(self, run: dict, rows: list[dict]) -> None:
        run_id = run["run_id"]
        write_jsonl(self.out / "tests" / f"{run_id}.jsonl.gz", (
                {"schema": TEST_SCHEMA, "run_id": run_id, "run_kind": run["run_kind"], "pr": run["pr"],
                 "head_sha": run["head_sha"], "base_sha": run["base_sha"], "merge_tree": run["merge_tree"],
                 "test_id": t["test_id"], "executable": None, "outcome": t["outcome"],
                 "attempts": t["attempts"], "duration_s": t["duration_s"], "source_key": None,
                 "output_key": None, "runner_image": run["runner_image"], "exonerated": None}
                for t in rows))


def _job_minutes(job: dict | None) -> float | None:
    """A job's `completed_at - started_at` in minutes, or None when unknown."""
    if not job or not job.get("started_at") or not job.get("completed_at"):
        return None
    seconds = (_parse_time(job["completed_at"]) - _parse_time(job["started_at"])).total_seconds()
    return round(max(seconds, 0.0) / 60.0, 2)


def reference_selected(group: dict, groups: list[dict]) -> int:
    """How many tests a full suite ran at the group's time: its own count, or,
    when it ran none (reused, build failed), the nearest group that did."""
    own = (group.get("ctest") or {}).get("executed") or 0
    if (group.get("ctest") or {}).get("complete") and own:
        return own
    when = _parse_time(group["created_at"])
    done = [g for g in groups if (g.get("ctest") or {}).get("complete") and (g["ctest"].get("executed") or 0)]
    if not done:
        return 0
    nearest = min(done, key=lambda g: abs((_parse_time(g["created_at"]) - when).total_seconds()))
    return nearest["ctest"]["executed"]


def _stacked(group: dict, queue_commits: dict[str, dict], merged_at: dict[int, str | None],
             collector: Collector) -> bool | None:
    """Was the group's base an entry that had not landed when the group was created?

    The queue lands with the MERGE method, so a landed entry's merge-group
    commit IS the main commit; it landed when its pull request merged."""
    base = group.get("base_sha")
    if not base:
        return None
    if collector._git("merge-base", "--is-ancestor", base, "origin/main", check=False).returncode:
        return True  # the base never reached main
    parent = queue_commits.get(base)
    if parent is None:
        return False  # a main commit whose own group predates the window
    landed = merged_at.get(parent["pr"])
    if landed is None:
        return None
    return _parse_time(landed) > _parse_time(group["created_at"])


def _required_contexts(repo: Path) -> tuple[str, ...]:
    import protected_merge_receipt as pmr
    return pmr.required_contexts_from_ruleset(repo / ".github" / "rulesets" / "main-protection.json")


# --------------------------------------------------------------------------
# Tier-1a source keys reconstructed from git and a build graph
# --------------------------------------------------------------------------
#
# A per-executable source key matches the PR head's when nothing the
# executable is built from changed between the head run's tree and the
# group's tree. Recorded keys do not exist for history, so the replay
# reconstructs the verdict: the drift (files that differ between the two
# checkouts) is propagated through a Ninja graph (sources, headers via the
# recorded deps, archives, links) to the executables it rebuilds. A script
# test is keyed on its own entry in test/ctest_script_inputs/. Three
# variants are written per pair:
#
#   per-entry    a compiled test runs when one of its executables is
#                rebuilt or one of its sources drifted; a script test runs
#                when its own entry changed or a declared input drifted.
#   strict-data  per-entry, plus fail-closed rules for what keys cannot
#                see yet: any drifted runtime data file (no compiled test
#                declares the data it reads) or CMake file runs every
#                compiled test; whole-tree tests (drift, lint, registry,
#                census, probe, ...) and tests whose registration names a
#                shared host resource (a RESOURCE_LOCK, or a gpu or
#                browser-capture label) always run; and a script test is
#                skippable only when it is labelled `hermetic`. This is the
#                variant to ship.
#   list-level   per-entry, except a script test also runs whenever the
#                list file itself changed. A negative control: it must read
#                lower than per-entry.
#   cmake-codemodel
#                strict-data, except a CMake change no longer re-keys every
#                target: only executables whose recorded file-API codemodel
#                digest (sources, compile groups, link line, test
#                registrations) differs between the head job and the group
#                job, or that depend on such a target, are re-keyed. Written
#                only when both jobs recorded a codemodel; an executable the
#                group's codemodel does not describe (a name the graph knows
#                but the recorded build does not) keeps the strict rule.
#
# A test the map does not know (an unmapped compiled test, an executable
# the graph does not build, a script test with no entry) always runs.

SOURCE_KEY_VARIANTS = ("per-entry", "strict-data", "list-level")
# The root CMakeLists.txt carries project(VERSION), which configure_file
# stamps into generated headers; the codemodel digests the generated file's
# path, not its content, so a version bump moves bytes no digest covers.
CONFIGURE_STAMP_PATHS = frozenset({"CMakeLists.txt"})
# A codemodel digest of this schema, with generated headers read from the
# Ninja dependency log, covers the CONTENT of every build-tree file a target
# compiles or includes, so a version bump re-keys only its consumers.
CONTENT_KEYED_SCHEMA = "pulp-codemodel-digest/v2"


def content_keyed(record: dict | None) -> bool:
    return bool(record) and record.get("digest_schema") == CONTENT_KEYED_SCHEMA \
        and record.get("generated_headers") == "ninja-deps"


sys.path.insert(0, str(HERE.parent / "ci"))
from spawn_closure import SpawnIndex  # noqa: E402  tools/ci: the shared spawn-edge source
from executable_keys import (  # noqa: E402  tools/ci: one implementation for the replay and the lane
    CODE_SUFFIXES, COMPILE_SUFFIXES, DATA_SCAN_MIN_DETECTED, DATA_SCAN_MIN_DETECTED_READERS,
    DEPENDENCY_PIN_PATHS, ENVIRONMENT_LABELS, data_scan_saw_readers, environment_bound, object_source,
    spawn_scan_of, spawn_status)
from executable_keys import declared_hit as _declared_hit, scan_entry as _scan_entry  # noqa: E402


def _is_cmake(path: str) -> bool:
    return path.endswith(("CMakeLists.txt", ".cmake"))


LIBRARY_TYPES = frozenset({"STATIC_LIBRARY", "OBJECT_LIBRARY", "SHARED_LIBRARY", "INTERFACE_LIBRARY"})


def codemodel_rekeyed(head: dict[str, dict], group: dict[str, dict],
                      types: tuple[str, ...] = ("EXECUTABLE",),
                      link: dict[str, dict] | None = None,
                      link_edges_only: bool = False) -> tuple[set[str], set[str]]:
    """(artifacts re-keyed by a codemodel change, artifacts the group's
    codemodel describes), both relative to the build dir, for targets of
    `types` (executables by default).

    A target is re-keyed when its digest differs from the head job's or it
    is new. By default so is every target that depends on one, transitively:
    the digest names its dependencies but does not cover their content.

    The digest covers a target's compile flags and the paths of its sources,
    but NOT the bytes of its sources: an edit to a source file leaves every
    digest equal, so an equal digest must never be read as equal sources.
    Generated-header content is covered only by content-keyed records (the
    v2 schema with Ninja dependency data, see `content_keyed`); a legacy
    record falls back to the configure-stamp rule. The Ninja graph result
    (`rebuilt = graph.affected_outputs(drift)` in the caller) is one input
    to test selection. The classifier also matches drift against each
    test's mapped sources, and the recorded replay computes rebuilds from
    link members and object dependencies.

    With `link_edges_only` (content-keyed digests, which already cover each
    target's generated headers, for those records) a change travels only
    where bytes do: from a library to the libraries that depend on it, and
    on to a target whose recorded link (`link`) pulled that library's
    archive members or objects, or, with no recorded link, that depends on
    it. A dependency on an executable, module or utility target is a run-time
    or ordering edge: the dependent is not rebuilt for it (the spawn closure
    re-runs its tests instead)."""
    changed = {n for n, t in group.items() if n not in head or head[n].get("digest") != t.get("digest")}
    dependents: dict[str, set[str]] = {}
    for n, t in group.items():
        for d in t.get("dependencies") or []:
            dependents.setdefault(d, set()).add(n)

    def exes(names: Iterable[str]) -> set[str]:
        return {a.removeprefix("<build>/") for n in names for a in group[n].get("artifacts") or []
                if group[n].get("type") in types}
    if not link_edges_only:
        stack = list(changed)
        while stack:
            for n in dependents.get(stack.pop(), ()):
                if n not in changed:
                    changed.add(n)
                    stack.append(n)
        return exes(changed), exes(group)
    libs = {n for n in changed if group[n].get("type") in LIBRARY_TYPES}
    stack = list(libs)
    while stack:
        for n in dependents.get(stack.pop(), ()):
            if n not in libs and group[n].get("type") in LIBRARY_TYPES:
                libs.add(n)
                stack.append(n)
    archives = {a.removeprefix("<build>/") for n in libs for a in group[n].get("artifacts") or []}
    object_dirs = tuple(f"CMakeFiles/{n}.dir/" for n in libs if group[n].get("type") == "OBJECT_LIBRARY")
    # A library with no artifact (an interface library) reaches its
    # dependents only through their own digests; count them anyway.
    bodiless = {n for n in libs if not group[n].get("artifacts")}
    rekeyed = set(changed)
    for n, t in group.items():
        if n in rekeyed or t.get("type") not in types:
            continue
        deps = set(t.get("dependencies") or [])
        if deps & bodiless:
            rekeyed.add(n)
            continue
        recs = [link.get(a.removeprefix("<build>/")) for a in t.get("artifacts") or []] if link else [None]
        for rec in recs:
            if rec is None:
                hit = bool(deps & libs)
            else:
                hit = bool(set(rec.get("members") or {}) & archives) or any(
                    d in o for o in rec.get("objects") or [] for d in object_dirs)
            if hit:
                rekeyed.add(n)
                break
    return exes(rekeyed), exes(group)


def recorded_outputs(head_bins: dict[str, str] | None, group_bins: dict[str, str] | None,
                     link: Iterable[str]) -> tuple[frozenset[str], frozenset[str]] | None:
    """(executables both jobs recorded a hash for, those whose hash differs),
    or None when either job recorded none."""
    if head_bins is None or group_bins is None:
        return None
    hashed = frozenset(e for e in link if e in head_bins and e in group_bins)
    return hashed, frozenset(e for e in hashed if head_bins[e] != group_bins[e])


def data_hit(executable: str, scan: dict | None, drift: list[str], data: list[str]) -> bool:
    """Whether a drift reaches what one test executable reads from the
    checkout, by its data manifest entry.

    `data` is the drift's runtime-surface files. With no data scan, or an
    executable the scan did not cover, any of them counts. An entry whose
    reads are all declared is hit only through its declared inputs; one
    with undeclared reads by any runtime-surface file; one that may read
    the whole checkout (a tree walker), or in a state this reader does not
    know, by any drift at all, docs included; `data: none`, or no entry for
    a scanned executable, by none."""
    if scan is None:
        return bool(data)
    entry, scanned = _scan_entry(executable, scan)
    if entry is None:
        return bool(data) and not scanned
    state = entry.get("data")
    if state == "none":
        return False
    if state == "declared":
        return _declared_hit(entry.get("inputs") or [], drift)
    if state == "undeclared":
        return bool(data)
    return bool(drift)


def classify_source_keys(drift: list[str], group_tests: list[str], test_map: dict[str, dict],
                         head_entries: dict[str, dict] | None, group_entries: dict[str, dict] | None,
                         rebuilt: set[str], all_executables: set[str],
                         codemodel: tuple[set[str], set[str]] | None = None,
                         commit_bound: frozenset[str] = frozenset(),
                         generated_keyed: bool = False,
                         spawns=None,
                         spawnable: frozenset[str] = frozenset(),
                         spawn_scan: dict | None = None,
                         data_scan: dict | None = None,
                         outputs: tuple[frozenset[str], frozenset[str]] | None = None,
                         modules: frozenset[str] = frozenset(),
                         rebuilt_modules: frozenset[str] = frozenset()) -> dict[str, dict]:
    """Per variant: the tests that must run and the share of executables rebuilt.

    A test can run or load other built programs. `spawns` (a
    tools/ci/spawn_closure.py SpawnIndex) gives each executable's spawn
    closure; a test whose closure holds a rebuilt executable or module runs.
    `spawnable` names the executables no test runs as its own (tools,
    helpers, fixtures) and `modules` the loadable modules. A test can reach
    one without any edge, so in the strict variants, when one is rebuilt, a
    test runs unless `spawn_scan` (see spawn_scan_of) vouches for its
    executable, and one the scan found spawning with no reviewed edge always
    runs. `rebuilt_modules` are the modules the drift rebuilds; the CMake
    rules widen it like the executables.

    `rebuilt` is the set of executables (relative to the build dir) the drift
    reaches through the graph; `all_executables` the ones the graph builds.
    The build share counts only the executables the group's own tests run,
    so a graph configured with more targets than the gate (examples) does
    not dilute it. Pure: the graph and git reads happen before."""
    import test_receipts_shadow  # tools/ci: the always-run names and the runtime-surface rule
    always_run = test_receipts_shadow.ALWAYS_RUN_NAME_RE
    surface = test_receipts_shadow.is_runtime_surface
    drift_set = set(drift)
    pins = bool(DEPENDENCY_PIN_PATHS & set(drift))
    cmake = any(_is_cmake(f) for f in drift) or pins
    import script_inputs_store
    data = sorted(f for f in drift if surface(f) and not _is_cmake(f) and not script_inputs_store.is_store_path(f))
    list_changed = bool(script_inputs_store.store_paths(drift_set))
    out: dict[str, dict] = {}
    counted = {e for name in group_tests for e in (test_map.get(name) or {}).get("executables") or []} & all_executables
    rekeyed, described = codemodel or (set(), set())
    # Executables whose bytes change with no input change (they embed the
    # commit) are rebuilt, and their tests run, in every pair.
    rekeyed = set(rekeyed) | set(commit_bound)
    # Without content-keyed digests a root CMakeLists.txt change (its
    # project(VERSION) reaches generated headers) re-keys everything; with
    # them the digests re-key exactly the consumers.
    stamped = bool(CONFIGURE_STAMP_PATHS & set(drift)) and not generated_keyed
    variants = SOURCE_KEY_VARIANTS + (("cmake-codemodel", "manifest-data") if codemodel is not None else ()) \
        + (("output-key",) if codemodel is not None and outputs is not None else ())
    hashed, changed = outputs or (frozenset(), frozenset())
    for variant in variants:
        # manifest-data is cmake-codemodel with the data rule scoped to each
        # executable's data manifest entry instead of every compiled test.
        # output-key is manifest-data keyed on outputs: an executable whose
        # recorded bytes are the same in both jobs is not rebuilt, whatever
        # its sources or codemodel did; one without a recorded hash in both
        # keeps the source key.
        exact_cmake = variant in ("cmake-codemodel", "manifest-data", "output-key")
        strict = variant in ("strict-data", "cmake-codemodel", "manifest-data", "output-key")
        by_output = variant == "output-key"
        reads = (lambda exes: any(data_hit(e, data_scan, drift, data) for e in exes)) \
            if variant in ("manifest-data", "output-key") else (lambda exes: bool(data))
        # Every executable this variant rebuilds, before narrowing to the
        # ones the group's tests run: a spawned tool counts too.
        if exact_cmake:
            rebuilt_all = all_executables if (pins or stamped) else \
                rebuilt | rekeyed | ((all_executables - described) if cmake else set())
        elif strict:
            rebuilt_all = all_executables if cmake else rebuilt | commit_bound
        else:
            rebuilt_all = set(rebuilt)
        if by_output:
            rebuilt_all = (rebuilt_all - hashed) | changed
        direct = rebuilt_all if by_output else rebuilt
        modules_rebuilt = set(modules) if (pins or stamped or (cmake and not exact_cmake)) else set(rebuilt_modules)
        runtime_rebuilt = rebuilt_all | modules_rebuilt
        # A rebuilt program some test may reach without an edge: tests the
        # spawn scan cannot vouch for run.
        spawn_all = strict and bool((spawnable | modules) & runtime_rebuilt)
        spawn_all_legacy = strict and bool(spawnable & rebuilt_all)
        fallback_only = 0  # compiled tests that run only because of the spawnable fallback
        fallback_only_legacy = 0  # the same under the earlier rule: no scan, every compiled test
        spawn_undeclared = 0  # compiled tests that run because the scan found an unreviewed spawn
        spawn_hit = (lambda exes: spawns is not None and any(spawns.closure(e) & runtime_rebuilt for e in exes)) \
            if strict else (lambda exes: False)
        # The re-key rule a CMake change triggers: everything, or only the
        # executables whose codemodel entry moved (and the undescribed ones).
        cmake_hit = (lambda exes: pins or stamped or bool(set(exes) & rekeyed)
                     or (cmake and not set(exes) <= described)) if exact_cmake \
            else (lambda exes: cmake or bool(set(exes) & commit_bound))
        if by_output:
            # The bytes answer for a hashed executable; the CMake rules only
            # for the rest.
            source_hit = cmake_hit
            cmake_hit = (lambda exes: any(e not in hashed for e in exes)
                         and source_hit([e for e in exes if e not in hashed]))
        run: list[str] = []
        for name in group_tests:
            mapped = test_map.get(name) or {}
            exes = mapped.get("executables") or []
            if strict and (always_run.search(name) or environment_bound(mapped)):
                run.append(name)
            elif exes:
                keyed = (not set(exes) <= all_executables or (strict and (cmake_hit(exes) or reads(exes)))
                         or set(exes) & direct or drift_set & set(mapped.get("sources") or []) or spawn_hit(exes))
                statuses = {spawn_status(e, spawn_scan) for e in exes} if strict else set()
                undeclared = "undeclared" in statuses
                fallback = spawn_all and "unknown" in statuses
                if keyed or undeclared or fallback:
                    run.append(name)
                if undeclared and not keyed:
                    spawn_undeclared += 1
                if fallback and not (keyed or undeclared):
                    fallback_only += 1
                if spawn_all_legacy and not keyed:
                    fallback_only_legacy += 1
            elif group_entries is not None and name in group_entries and head_entries is not None:
                entry = group_entries[name]
                if (head_entries.get(name) != entry or _declared_hit(entry.get("inputs") or [], drift)
                        or (variant == "list-level" and list_changed)
                        or (strict and "hermetic" not in (mapped.get("labels") or []))):
                    run.append(name)
            else:
                run.append(name)  # unknown inputs: never skippable
        total = len(counted)
        rebuilt_set = rebuilt_all & counted
        out[variant] = {"run": sorted(run), "executables_total": total, "executables_rebuilt": len(rebuilt_set),
                        "cmake_changed": cmake, "data_changed": data[:20],
                        "spawnable_rebuilt": sorted((spawnable | modules) & runtime_rebuilt)[:20],
                        # The spawnable fallback's cost: tests that run only
                        # because a rebuilt program might reach them unseen,
                        # now and under the rule before the spawn scan.
                        "spawnable_fallback": spawn_all, "fallback_only_tests": fallback_only,
                        "fallback_only_tests_legacy": fallback_only_legacy,
                        "spawn_scanned": spawn_scan is not None, "spawn_undeclared_tests": spawn_undeclared,
                        "data_scanned": data_scan is not None,
                        "executables_rekeyed": len(rekeyed & all_executables) if exact_cmake else None}
        if codemodel is not None:
            # The same counts over the executables the recorded build
            # describes, where the variants can be compared exactly, and for
            # the binary-hash control every executable the variant rebuilds,
            # including spawned tools and others no group test runs.
            out[variant]["described_total"] = len(counted & described)
            out[variant]["described_rebuilt"] = len(rebuilt_set & described)
            out[variant]["rebuilt"] = sorted(rebuilt_all)
    return out


# The recorded graph. The replay's Ninja graph comes from one configured
# build, whose executable names drift as tests are regrouped. Each job's
# reuse record names the executables it actually linked, their direct
# objects and the archive members each link pulled, so the executables a
# drift rebuilds are taken from the group's own record: an object or member
# is reached when its SOURCE (recovered from the object path) is a drifted
# source, or compiles a header the drift reaches. The older graph is used
# only for that source -> headers step, which follows source paths, not
# executable names. Anything the graph cannot place (a source added since
# the graph was built, an unknown archive member) counts as reached when its
# own source drifted (matched by name for a member) or when any header
# drifted, since a header is the only drift that reaches a source the graph
# never compiled. Toolchain, prebuilt and FetchContent archives are pinned; a
# CMake-level change to them reaches executables through the codemodel.

def recorded_deps(doc: dict | None) -> dict | None:
    """A job's object-deps record as the replay reads it: `objects` (object,
    relative to the build dir -> the repo-relative files its compile read)
    and `members` (archive -> member name -> objects), or None when the
    record is missing or object_deps cannot vouch for it. A stale object is
    left out (unknown). An object that included a precompiled header also
    read whatever that header's own compile read (`<pch>.pch`)."""
    if object_deps.unusable(doc) is not None:
        return None
    raw = object_deps.expand(doc)
    stale = set(doc.get("stale") or [])

    def reads(obj: str, seen: set[str]) -> set[str]:
        out: set[str] = set()
        for token in raw.get(obj) or []:
            if token.startswith("<src>/"):
                out.add(token[len("<src>/"):])
            elif token.startswith("<build>/") and token not in seen:
                for suffix in (".pch", ".gch"):
                    if token + suffix in raw:
                        seen.add(token)
                        out |= reads(token + suffix, seen)
        return out
    objects = {o.removeprefix("<build>/"): sorted(reads(o, set())) for o in raw if o not in stale}
    members = {a.removeprefix("<build>/"): {m: [o.removeprefix("<build>/") for o in objs]
                                            for m, objs in names.items()}
               for a, names in (doc.get("members") or {}).items()}
    return {"objects": objects, "members": members}



class GraphIndex:
    """Source-level facts from a Ninja graph: which compiled sources the
    drift reaches, and which sources each archive member was built from."""

    def __init__(self, graph, source_root: Path, build_dir: Path) -> None:
        root = os.path.realpath(source_root) + os.sep
        self.graph, self.root, self.build = graph, root, os.path.realpath(build_dir)
        self.obj_source: dict[str, str] = {}
        for src, outs in graph.src_to_out.items():
            if src.startswith(root) and src.endswith(COMPILE_SUFFIXES):
                for o in outs:
                    if o.endswith(".o"):
                        self.obj_source[self._rel(o)] = src[len(root):]
        self.sources = set(self.obj_source.values())
        self.archive_members: dict[str, dict[str, set[str]]] = {}
        for i, outs in graph.fwd.items():
            src = self.obj_source.get(self._rel(i))
            if src is None:
                continue
            for o in outs:
                if o.endswith(".a"):
                    self.archive_members.setdefault(self._rel(o), {}).setdefault(os.path.basename(i), set()).add(src)

    def _rel(self, path: str) -> str:
        return os.path.relpath(self.graph.norm(path), self.build)

    def affected_sources(self, drift: list[str]) -> set[str]:
        reached = self.graph.affected_outputs([os.path.join(self.root, f) for f in drift])
        out = {self.obj_source[r] for r in (self._rel(p) for p in reached) if r in self.obj_source}
        return out | {f for f in drift if f.endswith(COMPILE_SUFFIXES)}


def recorded_rebuilt(link: dict[str, dict], drift: list[str], index: "GraphIndex",
                     affected: set[str] | None = None, deps: dict | None = None) -> set[str]:
    """Executables (relative to the build dir) a drift rebuilds, from one
    job's recorded link members. With the job's own object deps
    (recorded_deps), an object or member they place is reached exactly when
    its source or a file its compile read drifted; anything they do not
    place falls back to the Ninja graph. Pure given `index`."""
    affected = index.affected_sources(drift) if affected is None else affected
    header_drift = any(f.endswith(CODE_SUFFIXES) and not f.endswith(COMPILE_SUFFIXES) for f in drift)
    drifted = set(drift)
    drifted_objects = {os.path.basename(f) + ".o" for f in drift if f.endswith(COMPILE_SUFFIXES)}
    reads = (deps or {}).get("objects") or {}
    placed_members = (deps or {}).get("members") or {}

    def object_hit(obj: str) -> bool | None:
        if obj not in reads:
            return None
        return object_source(obj) in drifted or any(r in drifted for r in reads[obj])

    out: set[str] = set()
    for exe, rec in link.items():
        hit = False
        for obj in rec.get("objects") or []:
            exact = object_hit(obj)
            if exact is not None:
                hit = exact
            else:
                src = object_source(obj)
                if src is not None and src in index.sources:
                    hit = src in affected
                else:
                    hit = src in drifted or header_drift
            if hit:
                break
        if not hit:
            for archive, members in (rec.get("members") or {}).items():
                if os.path.isabs(archive) or archive.startswith("_deps/"):
                    continue
                known = index.archive_members.get(archive) or {}
                for m in members:
                    objs = (placed_members.get(archive) or {}).get(m)
                    exact = [object_hit(o) for o in objs] if objs else [None]
                    if None not in exact:
                        hit = any(exact)
                    else:
                        srcs = known.get(m)
                        hit = bool(srcs & affected) if srcs else (m in drifted_objects or header_drift)
                    if hit:
                        break
                if hit:
                    break
        if hit:
            out.add(exe)
    return out


def load_graph(build_dir: Path | None, pickle_path: Path | None):
    """A Ninja graph with header deps: from a pickled affected_tests_shadow
    Graph, or parsed from a configured build dir (slow on a full tree)."""
    import affected_tests_shadow as shadow  # tools/ci: the Ninja graph the affected-test shadow uses
    if pickle_path is not None:
        import pickle
        sys.modules.setdefault("ats", shadow)  # pickles made from a copy of the module
        with open(pickle_path, "rb") as handle:
            return pickle.load(handle)
    edges = shadow.parse_build_ninja((build_dir / "build.ninja").read_text(encoding="utf-8", errors="replace"))
    deps = shadow.parse_ninja_deps(subprocess.run(["ninja", "-C", str(build_dir), "-t", "deps"], check=True,
                                                  capture_output=True, text=True).stdout)
    return shadow.Graph(build_dir, edges, deps)


def same_bytes_evidence(corpus_dir: Path, corpus, rows: list[dict], gh: "GitHub | None" = None) -> list[dict]:
    """For each false-skip row (a skipped test that failed in its group):
    whether it is a same-bytes nondeterministic failure. It qualifies only
    when the test's executable has the same sha256 in the head run the
    policy read and in the group, and some third run passed the same test
    on those same bytes. The scorer still counts every row; this is the
    evidence a read-back may net out, each row naming its witness run."""
    collector = Collector.__new__(Collector)
    collector.cache, collector.gh = corpus_dir / "cache", gh
    records: dict[str, dict | None] = {}

    def digest(run_id: str, test_id: str) -> str | None:
        run_id = str(run_id)
        if run_id not in records:
            try:
                records[run_id] = collector.reuse_record(run_id)
            except Exception:   # an unfetchable record is no evidence, never a match
                records[run_id] = None
        rec = records[run_id] or {}
        exe = (rec.get("executables") or {}).get(test_id)
        return (rec.get("binaries") or {}).get(exe) if exe else None

    pairs = {str(p.get("group_run_id")): p for p in corpus.pairs}
    out = []
    for row in rows:
        pair = pairs.get(str(row["group_run_id"])) or {}
        head = pair.get("source_key_head_run_id") or next((h["run_id"] for h in pair.get("heads") or []), None)
        head_digest = digest(head, row["test_id"]) if head else None
        group_digest = digest(row["group_run_id"], row["test_id"])
        witness = None
        if head_digest and head_digest == group_digest:
            for run_id in sorted(corpus.runs, key=lambda r: corpus.runs[r].get("created_at") or ""):
                if run_id in (str(head), str(row["group_run_id"])):
                    continue
                path = corpus_dir / "tests" / f"{run_id}.jsonl.gz"
                if not path.exists():
                    continue
                passed = False
                with gzip.open(path, "rt", encoding="utf-8") as handle:
                    for line in handle:
                        if row["test_id"] in line:   # cheap prefilter before parsing 20k rows
                            t = json.loads(line)
                            if t.get("test_id") == row["test_id"]:
                                passed = t.get("outcome") == "pass"
                                break
                if passed and digest(run_id, row["test_id"]) == group_digest:
                    witness = run_id
                    break
        out.append(dict(row, head_run_id=head, head_digest=head_digest, group_digest=group_digest,
                        witness_run_id=witness, qualifies=witness is not None))
    return out


KEY_BLIND_LIST_PATH = "tools/ci/key_blind_executables.json"
STAGE0_VARIANT = "cmake-codemodel-recorded"


def key_blind_list_at(collector: "Collector", sha: str) -> set[str] | None:
    """The executable basenames the key-blind list names at `sha`: empty
    when that tree has no list, None when the list cannot be read. git
    reports a path "not in" a commit whose objects a partial clone lacks,
    so absence counts only when the tree is local; otherwise the API."""
    res = collector._git("show", f"{sha}:{KEY_BLIND_LIST_PATH}", check=False)
    text = None if res.returncode else res.stdout
    if text is None:
        if collector._git("cat-file", "-e", f"{sha}^{{tree}}", check=False).returncode == 0:
            return set()
        gh = collector.gh
        if gh is None:
            return None
        try:
            with gh._request(f"{API}/repos/{gh.repository}/contents/{KEY_BLIND_LIST_PATH}?ref={sha}",
                             "application/vnd.github.raw+json") as resp:
                text = resp.read().decode("utf-8")
        except urllib.error.HTTPError as err:
            return set() if err.code == 404 else None
        except (urllib.error.URLError, OSError):
            return None
    try:
        return {Path(e).name for e in (json.loads(text).get("executables") or {})}
    except (json.JSONDecodeError, AttributeError):
        return None


def stage0_pairs(corpus_dir: Path, corpus, fix: str, watched: list[str],
                 contains: Callable[[str, str], bool | None], repo: Path = REPO_ROOT,
                 gh: "GitHub | None" = None) -> dict:
    """The content-keyed pairs whose group checkout contains `fix`, oldest
    first, each classified for the executables `watched` (basenames) that the
    fix was meant to make deterministic:

    - relinked_identical: in both records' link and binaries, same bytes,
      and not unreached;
    - rebuilt: bytes differ and the key rebuilt it (inputs moved);
    - regression: bytes differ and the key did not rebuild it;
    - missing: absent from a record, or neither of the above.

    Each pair also carries how many watched names its group declared
    commit-bound and how many the key-blind list at the group checkout
    named (None when that list could not be read), its unreached
    executables, and those outside the watched set. Groups whose ancestry
    cannot be told are counted, never classified."""
    collector = Collector.__new__(Collector)
    collector.repo, collector.cache, collector.gh = repo, corpus_dir / "cache", gh
    collector._git_lock, collector._commit_cache = threading.Lock(), {}
    lists: dict[str, set[str] | None] = {}

    def key_blind_at(sha: str) -> set[str] | None:
        if sha not in lists:
            lists[sha] = key_blind_list_at(collector, sha)
        return lists[sha]

    def record(run_id: Any) -> dict:
        try:
            return collector.reuse_record(str(run_id)) or {}
        except Exception:   # an unreadable record classifies every watched name as missing
            return {}

    def by_name(d: dict | None) -> dict[str, Any]:
        return {Path(k).name: v for k, v in (d or {}).items()}

    rows, unknown = [], []
    for pair in corpus.pairs:
        keys = pair.get("source_key") or {}
        if keys.get("content_keyed") is not True or STAGE0_VARIANT not in keys:
            continue
        group = corpus.run(pair.get("group_run_id"))
        if not group or not group.get("checkout_sha"):
            continue
        inside = contains(fix, group["checkout_sha"])
        if inside is None:
            unknown.append(group["run_id"])
            continue
        if not inside:
            continue
        variant = keys[STAGE0_VARIANT]
        unreached = {Path(u).name for u in variant.get("unreached_changed_binaries") or []}
        rebuilt = {Path(u).name for u in variant.get("rebuilt") or []}
        head, grp = record(pair.get("source_key_head_run_id")), record(group["run_id"])
        bound = {Path(x).name for x in grp.get("declared_commit_bound") or []}
        listed = key_blind_at(group["checkout_sha"])
        classes = {"relinked_identical": [], "rebuilt": [], "regression": [], "missing": []}
        hl, gl, hb, gb = (by_name(head.get("link")), by_name(grp.get("link")),
                          by_name(head.get("binaries")), by_name(grp.get("binaries")))
        for name in watched:
            if not (name in hl and name in gl and name in hb and name in gb):
                kind = "missing"
            elif hb[name] == gb[name] and name not in unreached:
                kind = "relinked_identical"
            elif hb[name] != gb[name] and name in unreached:
                kind = "regression"
            elif hb[name] != gb[name] and name in rebuilt:
                kind = "rebuilt"
            else:
                kind = "missing"
            classes[kind].append(name)
        rows.append({"pr": pair.get("pr"), "group_run_id": group["run_id"], "checkout_sha": group["checkout_sha"],
                     "created_at": group.get("created_at"), "unreached": sorted(unreached),
                     "unreached_outside": sorted(unreached - set(watched)),
                     "commit_bound": len(bound & set(watched)),
                     "key_blind": None if listed is None else len(listed & set(watched)),
                     **classes, "relinked_clean": len(classes["relinked_identical"]) == len(watched)})
    rows.sort(key=lambda r: r["created_at"] or "")
    return {"pairs": rows, "ancestry_unknown": unknown}


def trailing_clean(rows: list[dict], restart_run: str | None, false_skip_groups: set[str]) -> dict:
    """The run of clean pairs that ends at the newest pair, counted from the
    restart pair at the earliest: clean is no unreached executable and no
    false skip. `broken_by` names the newest pair that is not clean."""
    start = next((i for i, r in enumerate(rows) if str(r["group_run_id"]) == str(restart_run)), None) \
        if restart_run else 0
    if start is None:
        return {"count": None, "restart_found": False, "broken_by": None}
    count, broken = 0, None
    for r in reversed(rows[start:]):
        if r["unreached"] or str(r["group_run_id"]) in false_skip_groups:
            broken = {"pr": r["pr"], "group_run_id": r["group_run_id"]}
            break
        count += 1
    return {"count": count, "restart_found": True, "broken_by": broken}


def data_scan_control(corpus_dir: Path, corpus, repo: Path = REPO_ROOT, gh: "GitHub | None" = None) -> dict:
    """Stage 0's detected-reader control, list by list: every script-input
    list at a content-keyed pair's head or group checkout that declares a
    data scan either shows it saw its known readers or is read as no scan.
    The negative control counts pairs on a failing list that the replay
    nevertheless read as scanned; it must be 0."""
    collector = Collector.__new__(Collector)
    collector.repo, collector.cache, collector.gh = repo, corpus_dir / "cache", gh
    collector._git_lock, collector._commit_cache = threading.Lock(), {}
    shas: set[str] = set()
    v2 = []
    for pair in corpus.pairs:
        keys = pair.get("source_key") or {}
        if keys.get("content_keyed") is not True:
            continue
        v2.append(pair)
        for run_id in (pair.get("group_run_id"), pair.get("source_key_head_run_id")):
            run = corpus.run(run_id)
            if run and run.get("checkout_sha"):
                shas.add(run["checkout_sha"])
    out = {"lists": len(shas), "declaring": 0, "holds": 0, "unreadable": 0, "no_data_scan": 0,
           "fails": {}}
    failing: set[str] = set()
    for sha in sorted(shas):
        doc = collector.script_inputs_at(sha)
        if doc is None:
            out["unreadable"] += 1
            continue
        if "data" not in (doc.get("executables_scanned_for") or []):
            out["no_data_scan"] += 1
            continue
        out["declaring"] += 1
        entries = dict(doc.get("executables") or {})
        if data_scan_saw_readers(entries):
            out["holds"] += 1
            continue
        failing.add(sha)
        declared = [e for e in entries.values() if e.get("data") == "declared"]
        why = ("no declared readers" if not declared else
               "detected_sources absent" if any("detected_sources" not in e for e in declared) else
               "below the detected-reader threshold")
        out["fails"][why] = out["fails"].get(why, 0) + 1
    on_failing = [p for p in v2 if (corpus.run(p.get("group_run_id")) or {}).get("checkout_sha") in failing]
    out["pairs_on_failing_list"] = len(on_failing)
    out["read_as_scanned_on_failing_list"] = sum(
        1 for p in on_failing if (p["source_key"].get(STAGE0_VARIANT) or {}).get("data_scanned"))
    return out


def ancestry(repo: Path, repository: str, gh: "GitHub | None" = None) -> Callable[[str, str], bool | None]:
    """`contains(commit, checkout)` for `cutoff_after`: the local clone's
    answer through any shallow grafts, else the API's compare status, else
    None. A partial clone often lacks merge-queue commits, so the local
    answer alone would leave groups unknown."""
    empty = Path(tempfile.gettempdir()) / "reuse-replay-empty-shallow"
    empty.write_text("")
    env = {**os.environ, "GIT_SHALLOW_FILE": str(empty), "GIT_NO_LAZY_FETCH": "1"}
    client: list = [gh]

    def contains(commit: str, checkout: str) -> bool | None:
        rc = subprocess.run(["git", "-C", str(repo), "merge-base", "--is-ancestor", commit, checkout],
                            capture_output=True, env=env).returncode
        if rc in (0, 1):
            return rc == 0
        if client[0] is None:
            client[0] = GitHub(repository, None)
        try:
            status = client[0].json(f"repos/{repository}/compare/{commit}...{checkout}").get("status")
        except (urllib.error.HTTPError, urllib.error.URLError, OSError):
            return None
        return {"ahead": True, "identical": True, "behind": False, "diverged": False}.get(status)
    return contains


def annotate_source_keys(corpus_dir: Path, repo: Path, graph, graph_source_root: Path, graph_build_dir: Path,
                         test_map: dict[str, dict], only_runs: set[str] | None = None,
                         gh: "GitHub | None" = None, legacy_rules: bool = False,
                         legacy_propagation: bool = False) -> dict:
    """Write the source-key variants into each pair that has a valid head run
    with per-test records; with `gh`, also the cmake-codemodel variant for
    pairs whose head and group jobs both recorded a codemodel. Returns counts
    for the manifest."""
    import reuse_policy_replay as rpr
    corpus = rpr.Corpus.load(corpus_dir)
    collector = Collector.__new__(Collector)
    collector.repo, collector.cache = repo, corpus_dir / "cache"
    collector._git_lock, collector._commit_cache = threading.Lock(), {}
    collector.gh = gh
    entries_cache: dict[str, dict | None] = {}
    with_codemodel = with_recorded = with_v2 = with_scan = with_deps = 0
    index = GraphIndex(graph, graph_source_root, graph_build_dir) if gh is not None else None

    unread: list[str] = []

    docs_cache: dict[str, dict | None] = {}

    def doc_at(sha: str) -> dict | None:
        if sha not in docs_cache:
            docs_cache[sha] = collector.script_inputs_at(sha)
            if docs_cache[sha] is None:
                unread.append(sha)
        return docs_cache[sha]

    def entries(sha: str) -> dict | None:
        doc = doc_at(sha)
        return None if doc is None else doc.get("tests", {})

    build_real = os.path.realpath(graph_build_dir)
    # Executables the graph builds; a test mapped to anything else is unknown.
    built = {os.path.relpath(graph.norm(o), build_real) for outs in graph.fwd.values() for o in outs}
    # Executables whose recorded bytes differed between a head and a group
    # job that checked out the same tree: they embed the commit, so no key
    # over their inputs can stand for them.
    commit_bound: set[str] = set()
    learned_from = 0
    if gh is not None:
        for pair in corpus.pairs:
            head_row = next((h for h in pair.get("heads") or [] if h.get("drift_files") == []), None)
            if head_row is None or (only_runs is not None and str(pair["group_run_id"]) not in only_runs):
                continue
            hb = collector.reuse_record(head_row["run_id"])["binaries"]
            gb = collector.reuse_record(str(pair["group_run_id"]))["binaries"]
            if hb is not None and gb is not None:
                learned_from += 1
                commit_bound |= {e for e in set(hb) & set(gb) if hb[e] != gb[e]}
    commit_bound_set = frozenset(commit_bound)
    all_exes = {e for v in test_map.values() for e in v.get("executables") or []} & built
    done = 0
    for pair in corpus.pairs:
        if only_runs is not None and str(pair["group_run_id"]) not in only_runs:
            continue
        group = corpus.run(pair["group_run_id"])
        head_row = next((h for h in pair.get("heads") or [] if h.get("drift_files") is not None), None)
        if group is None or validate_run(group) or head_row is None:
            continue
        head = corpus.run(head_row["run_id"])
        tests = corpus.tests(group["run_id"])
        if head is None or validate_run(head) or not tests:
            continue
        drift = head_row["drift_files"]
        changed_abs = [os.path.realpath(os.path.join(graph_source_root, f)) for f in drift]
        reached = graph.affected_outputs(changed_abs)
        rebuilt = {os.path.relpath(p, build_real) for p in reached if p.startswith(build_real + os.sep)}
        codemodel = None
        group_record = None
        if gh is not None:
            head_cm, group_record = collector.codemodel_targets(head["run_id"]), collector.reuse_record(group["run_id"])
            if head_cm is not None and group_record["targets"] is not None:
                codemodel = codemodel_rekeyed(head_cm, group_record["targets"])
                with_codemodel += 1
        test_ids = [t["test_id"] for t in tests]
        head_entries, group_entries = entries(head["checkout_sha"]), entries(group["checkout_sha"])
        pair["source_key"] = classify_source_keys(
            drift, test_ids, test_map, head_entries, group_entries, rebuilt, all_exes, codemodel)
        if codemodel is not None and group_record["link"] and group_record["executables"]:
            # The same variants with executables, test mapping and rebuilds
            # taken from the group job's own record instead of the graph's build.
            link = group_record["link"]
            recorded_map = {name: {**(test_map.get(name) or {}), "sources": [],
                                   "executables": [e] if (e := group_record["executables"].get(name)) in link else []}
                            for name in test_ids}
            # Both jobs recorded content-keyed digests and the group declared
            # its commit-bound registrations: the blunt rules retire for this
            # pair. Anything less keeps them.
            head_record = collector.reuse_record(head["run_id"])
            v2 = (not legacy_rules and content_keyed(head_record) and content_keyed(group_record)
                  and group_record.get("declared_commit_bound") is not None)
            bound = frozenset(group_record["declared_commit_bound"]) if v2 else commit_bound_set
            # Content-keyed digests cover each target's own inputs, so a
            # change re-keys only what links its bytes; a run-time edge
            # re-runs through the spawn closure instead.
            split = v2 and not legacy_propagation
            recorded_codemodel = codemodel_rekeyed(head_cm, group_record["targets"], link=link,
                                                   link_edges_only=split)
            spawns = SpawnIndex(group_record["targets"])
            # A module is rebuilt when its codemodel entry moved, or when the
            # drift reaches its recorded link members; a record from before
            # modules were recorded leaves the Ninja graph's build of it, and
            # (unknown to that graph) any code drift.
            mods_rekeyed, modules = codemodel_rekeyed(head_cm, group_record["targets"], ("MODULE_LIBRARY",),
                                                      link=link, link_edges_only=split)
            code_drift = any(f.endswith(CODE_SUFFIXES) for f in drift)
            linked_rebuilt = recorded_rebuilt(link, drift, index, deps=group_record.get("deps"))
            with_deps += int(bool(group_record.get("deps")))
            rebuilt_modules = {m for m in modules if m in mods_rekeyed or (
                m in linked_rebuilt if m in link else m in rebuilt if m in built else code_drift)}
            recorded = classify_source_keys(
                drift, test_ids, recorded_map, head_entries, group_entries,
                linked_rebuilt, set(link), recorded_codemodel, bound, generated_keyed=v2,
                spawns=spawns, spawnable=frozenset(set(link) - set(group_record["executables"].values())),
                spawn_scan=spawn_scan_of(doc_at(group["checkout_sha"])),
                data_scan=spawn_scan_of(doc_at(group["checkout_sha"]), "data"),
                modules=frozenset(modules), rebuilt_modules=frozenset(rebuilt_modules),
                outputs=recorded_outputs(head_record["binaries"], group_record["binaries"], link))
            test_exes = set(group_record["executables"].values())
            spawned_by_tests = {d for e in test_exes for d in spawns.closure(e)}
            with_v2 += int(v2)
            with_scan += int(recorded["strict-data"]["spawn_scanned"])
            # The executable-level control: every executable whose recorded
            # bytes differ between the head and group jobs must be rebuilt.
            head_bins, group_bins = head_record["binaries"], group_record["binaries"]
            for variant in [v for v in ("strict-data", "cmake-codemodel", "manifest-data", "output-key") if v in recorded]:
                if head_bins is not None and group_bins is not None:
                    both = (set(head_bins) & set(group_bins) & set(link))
                    changed = {e for e in both if head_bins[e] != group_bins[e]}
                    recorded[variant]["binaries_compared"] = len(both)
                    recorded[variant]["binaries_changed"] = len(changed)
                    unreached = sorted(changed - set(recorded[variant]["rebuilt"]))
                    recorded[variant]["unreached_changed_binaries"] = unreached
                    # Where to look, not a second gate: one a group test runs,
                    # one a test spawns, or one neither reaches.
                    recorded[variant]["unreached_kinds"] = {
                        e: "backs_test" if e in test_exes else "spawnable" if e in spawned_by_tests else "neither"
                        for e in unreached}
                    # The inverse: rebuilt although the bytes came out the
                    # same, the policy's over-approximation.
                    recorded[variant]["rebuilt_identical_binaries"] = len((both - changed) & set(recorded[variant]["rebuilt"]))
            pair["source_key"]["strict-data-recorded"] = recorded["strict-data"]
            pair["source_key"]["cmake-codemodel-recorded"] = recorded["cmake-codemodel"]
            pair["source_key"]["content_keyed"] = v2
            pair["source_key"]["manifest-data-recorded"] = recorded["manifest-data"]
            if "output-key" in recorded:
                pair["source_key"]["output-key-recorded"] = recorded["output-key"]
            with_recorded += 1
        pair["source_key_head_run_id"] = head_row["run_id"]
        done += 1
    write_jsonl(corpus_dir / "pairs.jsonl", corpus.pairs)
    # A list that cannot be read makes every script test unknown (it runs);
    # name the commits so a low number is traceable to its cause.
    return {"pairs_annotated": done, "pairs_with_codemodel": with_codemodel, "pairs_with_recorded_graph": with_recorded,
            "commit_bound_executables": sorted(commit_bound), "commit_bound_learned_from_pairs": learned_from,
            "pairs_content_keyed": with_v2, "pairs_spawn_scanned": with_scan, "pairs_with_object_deps": with_deps,
            "script_lists_unread": unread[:20], "script_lists_unread_count": len(unread)}
