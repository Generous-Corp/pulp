#!/usr/bin/env python3
"""Runner-routing black-hole gate.

Reconciles the declared routing contract (runner_topology.json) against the
LIVE repo variables and the LIVE registered runners, and fails when a lane
targets a label set nothing can serve.

WHY THIS EXISTS
    GitHub does not validate `runs-on`. A job requesting a label no runner
    carries is not an error — it is QUEUED, forever, indistinguishable from
    "the pool is busy". So a routing variable can be edited to point at a
    label that does not exist and the only symptom is jobs piling up while
    the pool looks saturated. A relief valve routed into a black hole is
    worse than no relief valve: it reports healthy and relieves nothing.

WHAT IT CHECKS
    drift        — live variable value != the lane's contracted `expect`.
                   Makes the variable a reviewed artifact instead of a
                   blind edit.
    undeclared   — a live `*_RUNS_ON_JSON` variable with no lane. A new lane
                   added without a contract row.
    black-hole   — the lane's labels are satisfiable by no runner.
    queue-stalled
                 — the lane has no live runner AND work has been queued on it
                   for longer than the provisioning budget. Distinct from
                   black-hole: the lane is contracted and was served recently,
                   so history looks healthy while the provisioner is dead.
    visibility-incomplete
                 — the labels matched nothing, but a runner scope REFUSED the
                   query, so the census never looked everywhere. Reported at
                   the lane's normal level, not below it: a real black hole on
                   an org-scoped lane is indistinguishable from this.
    degraded     — the only runners that match are offline (may just be asleep).
    hosted       — a GitHub-hosted scalar outside the allowlist (typo catch).
    must-unset   — a variable contracted to stay unset is set (cost guard).
    event-class  — optional TartCI source profile, installed receipt, and
                   private desired-fleet fixtures disagree with the Pulp v2
                   contract. These are read-only inputs; no host is queried.

LABEL MATCHING
    GitHub dispatches a job to a runner only when the runner carries EVERY
    label in the `runs-on` array. Matching here is subset containment, not
    "any label overlaps".

THREE RUNNER STATES, NOT TWO
    online / offline is not the whole story. Tart runners register JIT and
    ephemeral (tools/ci/tart-runner.sh): they exist only while a job runs.
    For those lanes "no runner carries this label" proves nothing on its own —
    the pool may simply be idle. So an ephemeral lane with no live match is
    adjudicated on SERVICE HISTORY instead: a label set that has served no job
    in the lookback window has no provisioner behind it, and that is a black
    hole. A persistent lane is adjudicated on the registry directly.

    python3 tools/scripts/runner_topology_check.py --mode=report   # exit 1 on error
    python3 tools/scripts/runner_topology_check.py --mode=hint     # advisory
    python3 tools/scripts/runner_topology_check.py --mode=static   # offline:
        # every lane vs the checked-in advertised-labels snapshot (declared
        # supply, never live) + routing-override expiry; no network
    python3 tools/scripts/runner_topology_check.py --runners-json fixtures/r.json \
        --variables-json fixtures/v.json --jobs-json fixtures/j.json   # offline
    python3 tools/scripts/runner_topology_check.py \
        --fleet-profile fixtures/m3.toml --fleet-receipt fixtures/r.json \
        --fleet-source-manifest fixtures/fleet.json                    # read-only
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any
from urllib.parse import quote

sys.path.insert(0, str(Path(__file__).resolve().parent))
import workflow_runner_selector_audit  # noqa: E402
import runner_topology_static as static_audit  # noqa: E402

# Run as a script this module is `__main__`; the static audit resolves it by
# name, so alias it rather than letting that import load a second copy.
sys.modules.setdefault("runner_topology_check", sys.modules[__name__])

HERE = Path(__file__).resolve().parent
DEFAULT_CONTRACT = HERE / "runner_topology.json"
DEFAULT_REPO = "Generous-Corp/pulp"

SELF_HOSTED = "self-hosted"

ERROR = "error"
WARN = "warn"
# INFO reaches the step summary and nothing else: render() prints it, the
# exit code ignores it, so a finding at this level can never open an issue
# or turn a scheduled run red.
INFO = "info"
OK = "ok"


# ── Types ───────────────────────────────────────────────────────────────


@dataclass
class Lane:
    variable: str
    purpose: str
    expect: Any
    provisioning: str
    severity: str
    hosts: list[str] = field(default_factory=list)
    # What the consuming workflow's `|| <default>` supplies when the variable
    # is unset. None means the workflow has no fallback, so unset = no route.
    unset_fallback: Any = None
    require_explicit_value: bool = False
    dispatch_only: bool = False
    # Cites an entry in the contract's `overrides` array when the contracted
    # value is a deliberate temporary state rather than the steady design.
    override_id: str | None = None
    supervisor: str | None = None
    # The value an operator SETS the variable to when the lane's own pool is
    # down. Static mode adjudicates it like `expect`, so a documented rollback
    # that would queue forever is a failure rather than advice.
    break_glass_rollback: Any = None
    # Workflow names whose minted runners a deliberately opportunistic lane
    # rides. Static mode reports such a lane OPPORTUNISTIC, not UNSERVED, when
    # no registration mints for its own workflow but registrations minting for
    # one of these carry its labels; with no such carrier it is still UNSERVED.
    served_opportunistically_by: list[str] = field(default_factory=list)

    @property
    def is_self_hosted(self) -> bool:
        return isinstance(self.expect, list) and SELF_HOSTED in self.expect


@dataclass
class Runner:
    name: str
    status: str
    labels: set[str]

    @property
    def online(self) -> bool:
        return self.status == "online"


@dataclass
class RoutingControl:
    expect: str
    unset_fallback: str | None = None


@dataclass
class Contract:
    lanes: list[Lane]
    github_hosted_labels: set[str]
    sentinels: set[str]
    must_remain_unset: list[str]
    must_remain_unset_why: str
    routing_controls: dict[str, RoutingControl]
    lookback_hours: int
    runs_per_workflow: int
    queued_stall_seconds: int = 1800
    event_class_v2: dict[str, Any] | None = None
    # Per-host service-silence census. Empty hosts disables it entirely.
    hosts: dict[str, list[str]] = field(default_factory=dict)
    host_silence_hours: int = 6
    host_demand_min_jobs: int = 5
    host_observation_hours: int = 72
    host_max_runs: int = 900
    host_severity: str = INFO
    host_workflow: str = "build.yml"
    # Declared-supply inputs for --mode=static. A self-hosted lane whose
    # supervisor is not covered by the snapshot is reported UNKNOWN, never
    # judged against registrations that could not have served it anyway.
    static_snapshot: str | None = None
    static_covered_supervisors: set[str] = field(default_factory=set)
    static_default_supervisor: str | None = None
    raw: dict[str, Any] = field(default_factory=dict)


@dataclass
class Finding:
    level: str
    kind: str
    variable: str
    detail: str


@dataclass
class ServiceRecord:
    """One job a host actually ran, as the jobs API already reports it.

    `runner_name` and `completed_at` are the per-host timestamp the fleet
    already has; nothing needs to be installed on a host to produce it. Labels
    travel along because a silent host's verdict needs to know which label sets
    that host is observed to serve, and that is read from its own history
    rather than declared a second time in the contract.
    """
    runner_name: str
    labels: set[str]
    status: str
    completed_at: datetime | None
    name: str = ""
    run_id: str = ""

    @property
    def self_hosted(self) -> bool:
        return SELF_HOSTED in self.labels


@dataclass
class RunnerInventory:
    """The runner census, plus an honest account of what it could not see.

    `unread_scopes` is load-bearing and separate from `warnings`: a scope that
    REFUSED the query is not a scope that answered "no runners". Adjudicating
    the two alike is how a check ends up asserting a fleet state it never
    observed, so the refusal travels as data rather than as prose.
    """
    runners: list[Runner] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    unread_scopes: list[str] = field(default_factory=list)


# ── Contract loading ────────────────────────────────────────────────────


def load_contract(path: Path) -> Contract:
    data = json.loads(path.read_text(encoding="utf-8"))
    lanes = [
        Lane(
            variable=raw["variable"],
            purpose=raw.get("purpose", ""),
            expect=raw["expect"],
            provisioning=raw["provisioning"],
            severity=raw.get("severity", "advisory"),
            hosts=raw.get("hosts", []) or [],
            unset_fallback=raw.get("unset_fallback"),
            require_explicit_value=bool(raw.get("require_explicit_value", False)),
            dispatch_only=bool(raw.get("dispatch_only", False)),
            override_id=raw.get("override_id"),
            supervisor=raw.get("supervisor"),
            break_glass_rollback=raw.get("break_glass_rollback"),
            served_opportunistically_by=list(
                (raw.get("opportunistic_service") or {}).get("minted_for") or []),
        )
        for raw in data.get("lanes", [])
    ]
    unset = data.get("must_remain_unset", {}) or {}
    evidence = data.get("service_evidence", {}) or {}
    host_block = data.get("hosts", {}) or {}
    # A host entry is the one shape that carries runner_name_prefixes; every
    # other key in the block is a knob or a reviewed `_why` note.
    hosts = {
        name: list(raw.get("runner_name_prefixes", []))
        for name, raw in host_block.items()
        if isinstance(raw, dict) and raw.get("runner_name_prefixes")
    }
    controls = {}
    for name, raw in (data.get("routing_controls", {}) or {}).items():
        if isinstance(raw, str):
            controls[name] = RoutingControl(expect=raw)
        else:
            controls[name] = RoutingControl(
                expect=raw["expect"],
                unset_fallback=raw.get("unset_fallback"),
            )
    supply = data.get("static_supply", {}) or {}
    return Contract(
        lanes=lanes,
        github_hosted_labels=set(data.get("github_hosted_labels", [])),
        sentinels=set(data.get("sentinels", [])),
        must_remain_unset=list(unset.get("variables", [])),
        must_remain_unset_why=unset.get("why", ""),
        routing_controls=controls,
        lookback_hours=int(evidence.get("lookback_hours", 168)),
        runs_per_workflow=int(evidence.get("runs_per_workflow", 20)),
        queued_stall_seconds=int(evidence.get("queued_stall_seconds", 1800)),
        event_class_v2=data.get("event_class_v2"),
        hosts=hosts,
        host_silence_hours=int(host_block.get("silence_hours", 6)),
        host_demand_min_jobs=int(host_block.get("demand_min_jobs", 5)),
        host_observation_hours=int(host_block.get("observation_hours", 72)),
        host_max_runs=int(host_block.get("max_runs", 900)),
        host_severity=str(host_block.get("severity", INFO)),
        host_workflow=str(host_block.get("workflow", "build.yml")),
        static_snapshot=supply.get("snapshot"),
        static_covered_supervisors=set(supply.get("covered_supervisors", [])),
        static_default_supervisor=supply.get("default_supervisor"),
        raw=data,
    )


def load_toml_fixture(path: Path) -> dict[str, Any]:
    """Load optional profile evidence without raising the CLI's Python floor."""
    try:
        import tomllib
    except ImportError:
        try:
            import tomli as tomllib  # type: ignore[import-not-found,no-redef]
        except ImportError as exc:
            raise ValueError(
                "--fleet-profile requires Python 3.11+ or the optional tomli package"
            ) from exc
    return tomllib.loads(path.read_text(encoding="utf-8"))


# ── Live state ──────────────────────────────────────────────────────────


def resolve_cli() -> str:
    """Pick the GitHub CLI to call.

    Locally, `ghapp` authenticates as the Shipyard GitHub App and draws on its
    own 12,500/hr bucket; plain `gh` burns the personal 5,000/hr token shared
    with the human and trips secondary rate limits. So `ghapp` wins whenever it
    exists. On a GitHub-hosted runner it does not exist, and the workflow
    supplies a token via GH_TOKEN instead.
    """
    override = os.environ.get("PULP_GH_CLI")
    if override:
        return override
    return "ghapp" if shutil.which("ghapp") else "gh"


def _api(args: list[str]) -> Any:
    # `gh api --paginate` writes one JSON document per page unless --slurp is
    # present.  Slurp the pages so the stdout stream is always one valid JSON
    # document; the callers below flatten the endpoint's row key explicitly.
    command = list(args)
    if "--paginate" in command and "--slurp" not in command:
        command.append("--slurp")
    out = subprocess.run(
        [resolve_cli(), "api", *command],
        check=True, capture_output=True, text=True, encoding="utf-8"
    )
    return json.loads(out.stdout)


def _paginated_rows(data: Any, key: str) -> list[Any]:
    """Flatten a slurped GitHub response into rows for *key*.

    `gh --paginate --slurp` returns a list of page objects.  Fixture and
    single-page callers still commonly provide one object, so accept both
    shapes while rejecting malformed page rows through the normal parsers.
    """
    if isinstance(data, list) and data and not any(
            isinstance(page, dict) and key in page for page in data):
        # Already-flattened fixture rows (the shape used by the pure tests).
        return data
    pages = data if isinstance(data, list) else [data]
    rows: list[Any] = []
    for page in pages:
        if isinstance(page, dict):
            value = page.get(key, [])
            if isinstance(value, list):
                rows.extend(value)
    return rows


def fetch_runners(repo: str) -> list[Runner]:
    """Every runner that can serve this repo — repo-level AND org-level.

    The repo endpoint is structurally blind to runners registered in an ORG
    runner group, and Pulp's Linux capacity lives in exactly such a group. A
    repo-only query therefore reports zero Linux runners on a healthy fleet.
    This is not hypothetical: on 2026-08-16 two independent sessions read a
    repo-only result and concluded the Mac Pro Linux lane was dead. Neither
    query could have seen it either way.

    That blindness is worse here than in an ad-hoc probe, because this function
    feeds black-hole adjudication: a lane served entirely by org runners would
    be declared unroutable. Union both scopes so the verdict is about the
    fleet rather than about which endpoint was asked.

    An org query can legitimately fail on permissions. That degradation is
    surfaced, never swallowed — a silent fallback to repo-only would reproduce
    the exact failure this exists to prevent.
    """
    return fetch_runner_inventory(repo).runners


def fetch_runner_inventory(repo: str) -> RunnerInventory:
    """Census both scopes, and report which ones refused to answer."""
    warnings: list[str] = []
    unread_scopes: list[str] = []
    by_name: dict[str, Runner] = {}

    repo_payload = _api([f"repos/{repo}/actions/runners", "--paginate"])
    warnings.extend(_count_warnings(repo_payload, f"repos/{repo}"))
    for runner in parse_runners(repo_payload):
        by_name[runner.name] = runner

    org = repo.split("/", 1)[0]
    if org and "/" in repo:
        try:
            org_payload = _api([f"orgs/{org}/actions/runners", "--paginate"])
        except subprocess.CalledProcessError as exc:
            # Usually a token without org:admin. Say so: an operator who does
            # not know the org scope was skipped will read a partial inventory
            # as a complete one.
            detail = (exc.stderr or "").strip().splitlines()
            unread_scopes.append(f"orgs/{org}")
            warnings.append(
                f"org runner scope orgs/{org} was NOT read "
                f"({detail[-1][:160] if detail else 'unknown error'}); "
                "org-group runners are invisible to this run"
            )
        else:
            warnings.extend(_count_warnings(org_payload, f"orgs/{org}"))
            for runner in parse_runners(org_payload):
                by_name.setdefault(runner.name, runner)

    return RunnerInventory(
        runners=list(by_name.values()),
        warnings=warnings,
        unread_scopes=unread_scopes,
    )


def _count_warnings(payload: Any, scope: str) -> list[str]:
    """Flag a payload whose rendered rows disagree with its own total_count.

    A truncated or unpaginated response renders fewer rows than it reports, and
    an empty render alongside a non-zero `total_count` reads as "no runners"
    when it means "you did not receive them" — the misreading that cost a
    session on 2026-08-16.
    """
    pages = payload if isinstance(payload, list) else [payload]
    totals = [p.get("total_count") for p in pages
              if isinstance(p, dict) and isinstance(p.get("total_count"), int)]
    if not totals:
        return []
    rows = _paginated_rows(payload, "runners")
    total = max(totals)
    if len(rows) != total:
        return [
            f"{scope} returned {len(rows)} runner rows but reports "
            f"total_count={total}; the inventory is incomplete"
        ]
    return []


def parse_runners(data: Any) -> list[Runner]:
    runners = _paginated_rows(data, "runners") if isinstance(data, (dict, list)) else data
    return [
        Runner(
            name=r["name"],
            status=r.get("status", "offline"),
            labels={lbl["name"] if isinstance(lbl, dict) else lbl
                    for lbl in r.get("labels", [])},
        )
        for r in runners
    ]


def fetch_variables(repo: str) -> dict[str, str]:
    data = _api([f"repos/{repo}/actions/variables", "--paginate"])
    return parse_variables(data)


def parse_variables(data: Any) -> dict[str, str]:
    items = _paginated_rows(data, "variables") if isinstance(data, (dict, list)) else data
    return {v["name"]: v["value"] for v in items}


def find_consuming_workflows(variable: str, workflows_dir: Path) -> list[str]:
    """Which workflow files route jobs using this variable?

    Scanning a lane's OWN workflow is what makes service history meaningful.
    A repo-wide "last N runs" scan is not a time window at all on a busy repo:
    measured here, 100 runs covered well under an hour, so a lane used by a
    weekly release would look unserved — and be condemned as a black hole —
    every single sweep. Scoping to the consuming workflow means 20 runs of
    `release-cli.yml` reach back months for a handful of API calls.
    """
    needle = f"vars.{variable}"
    found: list[str] = []
    if not workflows_dir.is_dir():
        return found
    for path in sorted(workflows_dir.glob("*.yml")) + sorted(workflows_dir.glob("*.yaml")):
        try:
            if needle in path.read_text(encoding="utf-8"):
                found.append(path.name)
        except OSError:
            continue
    return found


def fetch_served_label_sets(
    repo: str,
    lookback_hours: int,
    workflows: list[str],
    runs_per_workflow: int,
    *,
    manual_only: bool = False,
) -> list[set[str]]:
    """Label sets a consuming workflow actually dispatched jobs to.

    The jobs API reports each job's REQUESTED labels, which is exactly the
    routing question: was anything willing to serve this label set? Bounded on
    both axes — `lookback_hours` is the window the verdict claims, and
    `runs_per_workflow` caps API cost so an hourly cron cannot walk unbounded
    history.
    """
    cutoff = datetime.now(timezone.utc) - timedelta(hours=lookback_hours)
    served: list[set[str]] = []
    for wf in workflows:
        event_filter = "&event=workflow_dispatch" if manual_only else ""
        try:
            runs = _api([
                f"repos/{repo}/actions/workflows/{wf}/runs"
                f"?per_page={min(runs_per_workflow, 100)}{event_filter}",
            ])
        except subprocess.CalledProcessError:
            continue
        for run in runs.get("workflow_runs", [])[:runs_per_workflow]:
            created = run.get("created_at")
            if created and _parse_ts(created) < cutoff:
                break  # newest-first: the rest of this workflow is older
            try:
                jobs = _api([f"repos/{repo}/actions/runs/{run['id']}/jobs"])
            except subprocess.CalledProcessError:
                continue
            for job in jobs.get("jobs", []):
                # A job that never started proves nothing: a QUEUED job is the
                # black-hole symptom itself, not evidence of service.
                if job.get("status") == "queued":
                    continue
                served.append(set(job.get("labels", [])))
    return served


def _parse_ts(value: str) -> datetime:
    return datetime.fromisoformat(value.replace("Z", "+00:00"))


def parse_served_label_sets(data: Any) -> list[set[str]]:
    return [set(entry) for entry in data]


# ── Per-host service records ────────────────────────────────────────────


def _service_record(job: dict[str, Any]) -> ServiceRecord | None:
    """One jobs-API entry as evidence a host served work, or None.

    A job GitHub never placed on a runner reports `runner_name: null`, and most
    of them are `skipped` conditionals, and they are the majority of the
    payload on a busy day (369 of 654 jobs in a measured 12h sample). Counting
    one as service would credit a host for work no host ran.
    """
    name = job.get("runner_name")
    if not name or job.get("conclusion") == "skipped":
        return None
    completed = job.get("completed_at")
    return ServiceRecord(
        runner_name=str(name),
        labels=set(job.get("labels", []) or []),
        status=str(job.get("status", "")),
        completed_at=_parse_ts(completed) if completed else None,
        name=str(job.get("name", "")),
        run_id=str(job.get("run_id", "") or ""),
    )


def parse_service_records(data: Any) -> list[ServiceRecord]:
    """Service records from a jobs-API-shaped fixture (list of job objects)."""
    records = []
    for job in data or []:
        record = _service_record(job)
        if record is not None:
            records.append(record)
    return records


def static_service_records(records: list[ServiceRecord], degraded: list[str] | None = None):
    """A service-record provider backed by a fixed list (fixtures, tests).

    Providers take the census clock so a history-reading one cannot drift from
    the classifier. A fixed list has no history to read, so it ignores it.
    """
    return lambda now=None: (list(records), list(degraded or []))


def _host_of(runner_name: str, hosts: dict[str, list[str]]) -> str | None:
    for host, prefixes in hosts.items():
        if any(runner_name.startswith(prefix) for prefix in prefixes):
            return host
    return None


def host_last_served(records: list[ServiceRecord], prefixes: list[str]) -> datetime | None:
    """When this host last COMPLETED a job, or None if it never did here.

    The prefix is the host identity: tartci names an ephemeral runner
    `<lane>-<supervisor pid>-<boot index>`, so the lane prefix survives every
    boot while the full name does not.
    """
    stamps = [
        record.completed_at for record in records
        if record.completed_at is not None
        and record.status == "completed"
        and any(record.runner_name.startswith(prefix) for prefix in prefixes)
    ]
    return max(stamps) if stamps else None


def _every_lane_proven_non_silent(
    records: list[ServiceRecord],
    hosts: dict[str, list[str]],
    silence_cutoff: datetime,
) -> bool:
    """Is every declared prefix already known to have served inside the window?

    This, and not "every host has been observed", is the point the walk can
    stop. Runs are ordered by `created_at` but the predicate is over job
    `completed_at`, and the two decouple: a queued job or a rerun (a retry
    keeps its run's original `created_at`) can complete hours after the run was
    created, so an older run can carry a NEWER completion. A lane whose
    best-so-far completion is still at or before the cutoff is exactly the lane
    an older run can rescue, so walking must continue while any lane is in that
    state. Once a lane has a completion after the cutoff it cannot be silent,
    and no older run can take that back.

    The bound is per PREFIX even though the verdict is per host, and the
    difference is load-bearing for a fused host -- one declaring more than one
    prefix, as m5 did while it carried both a gate lane and a preamble runner.
    Proving such a host over the UNION of its prefixes lets its busiest lane
    stop the walk, after which the quiet lane's real last completion is never
    read and `host-lane-census` reports that lane as having served nothing all
    window. That is the one line the shadow week exists to read, and a fused
    host is exactly the shape where it would have been wrong. The price is
    symmetric and is why a prefix is dropped from the map once its runner is
    retired: a fused host whose second lane is quiet pays the full walk on
    every sweep, the same cost a host short of the window already pays.
    """
    for prefixes in hosts.values():
        for prefix in prefixes:
            last = host_last_served(records, [prefix])
            if last is None or last <= silence_cutoff:
                return False
    return True


def fetch_service_records(
    repo: str,
    workflow: str,
    observation_hours: int,
    silence_hours: int,
    max_runs: int,
    hosts: dict[str, list[str]],
    now: datetime | None = None,
) -> tuple[list[ServiceRecord], list[str]]:
    """Jobs the fleet ran for `workflow`, newest first, plus what went unread.

    This deliberately does NOT reuse `service_evidence.runs_per_workflow`. That
    cap is 20 runs, which on this repo measured under an hour of history, so it
    cannot cover a 6h silence window, let alone establish that a host has been
    observed at all. So the walk is filtered server-side with `created>=` and
    paginated, and bounded two ways instead: it stops as soon as it is past the
    silence window and every declared PREFIX is already proven non-silent, and
    it refuses to exceed `max_runs` in any case. The bound is per prefix, not
    per host, because a host that declares several prefixes would otherwise let
    its cheapest always-up lane stop the walk, and the quiet lane's real last
    completion would never be read. The verdict stays per host; only the walk's
    bound moved down to the lane.

    A lane that has not served inside the window therefore pays the full walk
    on every sweep. That is the one case where the full walk is the evidence:
    it is also the only case where an older run can still change the answer,
    because a queued job or a rerun completes long after the run it belongs to
    was created. The corollary is a live cost, not a hypothetical: a prefix
    that stays declared after its pool is retired can never be proven, so every
    sweep walks the entire observation window until the contract drops it.

    The second return value names every read that failed or was cut short. It
    travels as data rather than being swallowed, because a window that was not
    fully read cannot tell a silent host from an unobserved one.

    `now` is the instant the classifier judges against. It has to be the same
    one, or the walk can stop on a proof the classifier then computes its
    cutoff past: a lane proven by less than the walk's own wall time would be
    re-read as silent on records the walk stopped fetching precisely because of
    that proof. Narrow, but it is the direction this rule must never fire in.
    """
    now = now or datetime.now(timezone.utc)
    observed_cutoff = now - timedelta(hours=observation_hours)
    silence_cutoff = now - timedelta(hours=silence_hours)
    created = "created=" + quote(">=" + observed_cutoff.strftime("%Y-%m-%dT%H:%M:%SZ"))
    records: list[ServiceRecord] = []
    degraded: list[str] = []
    walked = 0
    page = 1
    reached_window_start = False

    while walked < max_runs and not reached_window_start:
        try:
            payload = _api([
                f"repos/{repo}/actions/workflows/{workflow}/runs"
                f"?per_page=100&page={page}&{created}",
            ])
        except subprocess.CalledProcessError:
            degraded.append(f"run page {page} of {workflow} could not be read")
            break
        runs = payload.get("workflow_runs", []) or []
        if not runs:
            reached_window_start = True
            break
        for run in runs:
            created_at = run.get("created_at")
            run_started = _parse_ts(created_at) if created_at else None
            if run_started is not None and run_started < observed_cutoff:
                reached_window_start = True
                break
            if walked >= max_runs:
                break
            walked += 1
            try:
                jobs = _api([f"repos/{repo}/actions/runs/{run['id']}/jobs?per_page=100"])
            except subprocess.CalledProcessError:
                degraded.append(f"jobs for run {run['id']} could not be read")
                continue
            for job in jobs.get("jobs", []) or []:
                record = _service_record(job)
                if record is not None:
                    records.append(record)
            if (run_started is not None and run_started < silence_cutoff
                    and _every_lane_proven_non_silent(
                        records, hosts, silence_cutoff)):
                # Everything the census needs is now in hand: the walk is past
                # the silence window, and every declared lane already has a
                # completion inside it, which no older run can undo. A lane
                # still short of that is why the walk keeps going: its rescuing
                # completion may sit on an older, longer-queued run. Demand is
                # only ever consulted for a host that is NOT proven, and such a
                # host holds the walk open, so a verdict never rests on a
                # half-read demand count.
                return records, degraded
        page += 1

    if not reached_window_start and not degraded:
        degraded.append(
            f"the run walk hit its {max_runs}-run cap before reaching back "
            f"{observation_hours}h, so the window is incomplete"
        )
    return records, degraded


def _host_registration(
    host: str, prefixes: list[str], runners: list[Runner]
) -> str:
    """Persistent-registration state for a lane, the silence discriminator.

    A lane that is silent AND unregistered is plausibly powered off. A lane
    that is silent while a persistent runner of its own reports `online` is the
    m5 shape: up, registered, advertising labels, and serving nothing. The rule
    does not diagnose either; it reports the discriminator so an operator does
    not have to go and look.

    Scoped to the prefixes it is given rather than the whole host, so a fused
    host's ephemeral lane cannot borrow its persistent sibling's registration
    as an alibi -- which is the same substitution the verdict itself used to
    make.
    """
    rows = sorted(
        f"{runner.name}={runner.status}"
        for runner in runners
        if any(runner.name.startswith(prefix) for prefix in prefixes)
    )
    if rows:
        return ", ".join(rows)
    scope = (f"the prefix {prefixes[0]!r}" if len(prefixes) == 1
             else "this host's prefixes")
    return f"no runner registered under {scope}"


def _stamp(value: datetime) -> str:
    return value.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _age_minutes(now: datetime, then: datetime) -> int:
    """Whole minutes from `then` to `now`, never negative.

    The walk reads pages of history against one pinned instant, so a job that
    completes while the sweep is mid-walk carries a stamp AFTER that instant
    and prints a negative age. The reading is honest and the clamp is only for
    the text: a completion newer than the clock is zero minutes old, not minus
    three, and the verdict never looks at this number.
    """
    return max(0, int((now - then).total_seconds() // 60))


def _lane_breakdown(
    rows: list[ServiceRecord], prefixes: list[str], now: datetime
) -> str:
    """Per-prefix last-served for one host, in the order the map declares.

    The rule's unit of identity is the host, but the evidence is the lane, and
    the motivating incident was a LANE failure: m5's gate lane served nothing
    while the box stayed up. A host whose prefixes fuse a persistent lane with
    an ephemeral one can have the persistent lane vouch for the whole host, so
    the shadow week has to be able to see the lanes separately before anyone
    argues the host predicate is enough.
    """
    parts = []
    for prefix in prefixes:
        lane = [
            r for r in rows
            if r.status == "completed" and r.completed_at
            and r.runner_name.startswith(prefix)
        ]
        if not lane:
            parts.append(f"{prefix}: no completion in window")
            continue
        newest = max(r.completed_at for r in lane)
        parts.append(
            f"{prefix}: {len(lane)} job(s), last "
            f"{_age_minutes(now, newest)}m ago"
        )
    return "; ".join(parts)


def classify_host_silence(
    contract: Contract,
    records: list[ServiceRecord],
    runners: list[Runner],
    *,
    now: datetime | None = None,
    degraded: list[str] | None = None,
) -> list[Finding]:
    """Which declared LANES stopped serving pulp while the work kept flowing?

    silent(lane) := observed(lane)
                    AND (now - last_served(lane)) > silence_hours
                    AND demand(lane, silence_hours) >= demand_min_jobs

    The unit is the lane (one declared prefix), not the host. A host that
    declares two prefixes runs two independent registrations, and the busy one
    kept the quiet one's verdict at host-last-served for as long as it kept
    serving: one host, two lanes, one alibi covering both.

    Demand is the clause that makes this survivable. Silence on its own fires
    every quiet night and gets muted within a week; silence beside work that
    was demonstrably being served is a lane that could have taken it and did
    not. Demand is read two ways, because a lane with a sibling and a lane
    without one are different questions:

      * sibling demand — another declared lane completed jobs carrying a label
        set this lane is observed to serve. The normal case.
      * displaced work — no declared lane serves any label set this one serves,
        so sibling demand is unmeasurable by construction. Then the question is
        asked of the work instead: did the jobs this lane runs keep completing
        somewhere else, hosted runners included? A singleton lane has no
        redundancy, which is the reason to watch it, not a reason to mute it.
    """
    hosts = contract.hosts
    if not hosts:
        return []
    level = contract.host_severity
    now = now or datetime.now(timezone.utc)
    silence_cutoff = now - timedelta(hours=contract.host_silence_hours)
    findings: list[Finding] = []

    # Guard (a): a window that was not fully read supports no silence verdict.
    if degraded:
        findings.append(Finding(
            level, "host-silence-degraded", "fleet",
            "per-host silence was NOT evaluated this sweep: "
            + "; ".join(degraded)
            + ". A partially read window cannot distinguish a silent host from "
            "an unread one, so every host-silent verdict is suppressed rather "
            "than reported on evidence that does not support it.",
        ))
        return findings

    fleet = [record for record in records if record.self_hosted]
    mapped: dict[str, list[ServiceRecord]] = {}
    unmapped: set[str] = set()
    for record in fleet:
        host = _host_of(record.runner_name, hosts)
        if host is None:
            unmapped.add(record.runner_name)
        else:
            mapped.setdefault(host, []).append(record)

    # Guard (b): self-hosted jobs ran and NONE of them map. That is a renamed
    # lane, not a silent fleet, and reading it as silence would page for every
    # host at once. Scoped to self-hosted jobs on purpose: a GitHub-hosted
    # runner name never matches a fleet prefix, so counting hosted jobs here
    # would let a hosted-only window declare the map broken.
    if fleet and not mapped:
        for host in hosts:
            findings.append(Finding(
                level, "host-map-broken", host,
                f"{len(fleet)} self-hosted job(s) ran in the window and not one "
                f"runner name matched any declared host prefix "
                f"(saw {', '.join(sorted(unmapped)[:6])}). The prefix map in "
                "runner_topology.json is stale, most likely a lane rename. "
                "Silence is not evaluated while the map cannot identify a host.",
            ))
        return findings

    if unmapped:
        findings.append(Finding(
            INFO, "host-map-unmapped", "fleet",
            f"{len(unmapped)} self-hosted runner name(s) matched no declared "
            f"host prefix: {', '.join(sorted(unmapped)[:8])}. A partial rename "
            "shows up here every sweep before it can silently shrink the map.",
        ))

    for host, prefixes in hosts.items():
        rows = mapped.get(host, [])

        # A fused host's lanes are adjudicated separately below, so this line
        # is no longer the only place they can be told apart. It stays because
        # reading one host's lanes side by side is cheaper for an operator than
        # correlating two findings that arrive in different places.
        if len(prefixes) > 1 and rows:
            findings.append(Finding(
                INFO, "host-lane-census", host,
                _lane_breakdown(rows, prefixes, now)
                + ". Each lane carries its own verdict: a host's always-up "
                "lane cannot vouch for a lane beside it that stopped.",
            ))

        for prefix in prefixes:
            # The lane is the unit of the verdict. A host that declares one
            # prefix IS its lane, so it keeps its bare name and its episode
            # key; only a fused host needs the qualifier to tell its lanes
            # apart. Adding a second prefix to a host therefore re-keys its
            # episodes once, which is the reviewed cost of declaring it.
            lane = host if len(prefixes) == 1 else f"{host}/{prefix}"
            lane_rows = [r for r in rows if r.runner_name.startswith(prefix)]
            completed = [
                r for r in lane_rows if r.status == "completed" and r.completed_at
            ]
            inflight = [r for r in lane_rows if r.status != "completed"]
            registration = _host_registration(host, [prefix], runners)

            # BOOTSTRAP: a lane with no mapped job at all in the observation
            # window is not silent, it is unobserved. A lane that has never
            # reported must not be able to page, and a lane decommissioned for
            # a month falls out of observation on its own rather than needing
            # to be un-declared.
            if not completed and not inflight:
                findings.append(Finding(
                    INFO, "host-unobserved", lane,
                    f"no job mapped to this lane in the last "
                    f"{contract.host_observation_hours}h, so silence is not "
                    f"evaluated for it. Registration: {registration}.",
                ))
                continue

            last = max((r.completed_at for r in completed), default=None)
            if last is not None and last > silence_cutoff:
                findings.append(Finding(
                    INFO, "host-last-served", lane,
                    f"last served {_stamp(last)} "
                    f"({_age_minutes(now, last)}m ago), "
                    f"{len(completed)} job(s) in the window. "
                    f"Registration: {registration}.",
                ))
                continue

            # A lane mid-job has not stopped serving. A job wedged long enough
            # to matter is a different failure with a different owner (the
            # stale-run reaper cancels in_progress jobs past its own budget),
            # so this rule reports the state and declines the verdict.
            if inflight:
                findings.append(Finding(
                    INFO, "host-serving-inflight", lane,
                    f"{len(inflight)} job(s) still running on this lane "
                    f"({', '.join(sorted(r.runner_name for r in inflight)[:4])}), "
                    f"so it has not stopped serving. Last completion: "
                    f"{_stamp(last) if last else 'none in window'}. "
                    f"Registration: {registration}.",
                ))
                continue

            assert last is not None
            silent_hours = (now - last).total_seconds() / 3600.0
            served_sets = {frozenset(r.labels) for r in completed}
            others = [
                r
                for other_rows in mapped.values()
                for r in other_rows
                if not r.runner_name.startswith(prefix)
            ]

            # Demand asks one question -- did work this lane serves keep
            # flowing while the lane itself was quiet? -- and two independent
            # witnesses can answer it. Neither subsumes the other, so both are
            # counted and the verdict reads their union.
            #
            # By LABEL SET: another declared lane completed a job carrying a
            # label set this lane is observed to serve. This is the witness
            # for work that stayed inside the self-hosted fleet.
            #
            # By JOB NAME: a job definition only this lane is observed to run
            # completed somewhere else, hosted runners included. This is the
            # only witness that survives a reroute, because a reroute changes
            # the label set by definition, and rerouting a broken lane's jobs
            # to a hosted runner is the most common way its silence gets
            # hidden. It is also the only witness a lane with no sibling has
            # at all: m5's preamble lane serves a label set no other lane
            # serves, so the label-set witness scores zero against it however
            # broken it is.
            #
            # Both are read over the silence window only. An earlier shape
            # gated the name witness on the label witness being structurally
            # impossible across the whole observation window, which let one
            # stale sibling completion -- from a lane that had itself since
            # died -- switch the name witness off for the entire sweep.
            sibling_demand = [
                r for r in others
                if r.status == "completed" and r.completed_at
                and r.completed_at > silence_cutoff
                and frozenset(r.labels) in served_sets
            ]

            # A name another declared lane also COMPLETED is not this lane's
            # signature, so its appearance elsewhere proves nothing about this
            # lane -- and a generic name ("build", "test") is exactly the one
            # that would otherwise manufacture displacement out of unrelated
            # work. Only completions disown: a queued or in-flight record on a
            # sibling is not evidence that the sibling owns the name, and
            # letting it disown would hand any concurrent job a veto over this
            # lane's verdict. Ownership is judged among declared self-hosted
            # lanes only, so the hosted runner that just took the work cannot
            # disown the name it took.
            elsewhere = {r.name for r in others if r.status == "completed"}
            owned_names = {r.name for r in completed} - elsewhere

            # Keyed by (name, run) so the threshold counts distinct work
            # rather than rows: five reruns of one job are one job's worth of
            # demand, not five. The key has to be the run rather than the
            # runner, because a hosted runner's name carries a fresh id per
            # job -- and hosted runners are exactly where displaced work
            # lands, so a runner-name key collapses nothing where it matters.
            # The fallback to the runner name keeps a payload with no run ids
            # counting the way it did before rather than counting rows.
            displaced: dict[tuple[str, str], ServiceRecord] = {}
            for r in records:
                if (r.status == "completed" and r.completed_at
                        and r.completed_at > silence_cutoff
                        and r.name in owned_names
                        and not r.runner_name.startswith(prefix)):
                    displaced.setdefault((r.name, r.run_id or r.runner_name), r)

            demand = sibling_demand + list(displaced.values())
            if len(demand) >= contract.host_demand_min_jobs:
                proof = "; ".join(
                    # A runner outside the prefix map is where the work
                    # WENT, so it is the half of the proof that matters
                    # most, and it has no host by construction. Naming it
                    # "off-fleet" rather than guessing "hosted" keeps an
                    # unmapped self-hosted runner -- a partial lane rename
                    # -- from reading as a GitHub-hosted one.
                    f"{_host_of(r.runner_name, hosts) or 'off-fleet'} "
                    f"{r.runner_name} {r.name} "
                    f"{_stamp(r.completed_at)} [{' '.join(sorted(r.labels))}]"
                    for r in sorted(
                        demand, key=lambda r: r.completed_at, reverse=True
                    )[:8]
                )
                findings.append(Finding(
                    level, "host-silent", lane,
                    f"served no jobs for {silent_hours:.1f}h while {len(demand)} "
                    f"job(s) it serves completed elsewhere "
                    f"({len(sibling_demand)} carrying a label set it serves, "
                    f"{len(displaced)} a job only it is observed to run). "
                    f"Last served {_stamp(last)} (episode key). "
                    f"Registration: {registration}. "
                    f"Demand that proves the work was still flowing: {proof}",
                ))
                continue

            # No demand, no verdict -- but WHICH of those two sentences is
            # true matters to whoever reads the line. A lane with no sibling
            # and no name of its own is one this rule cannot measure at all,
            # and saying that in the same words as "the fleet was quiet" is
            # how a structural blind spot gets read as a clean bill of health.
            has_sibling = any(
                frozenset(r.labels) in served_sets
                for r in others if r.status == "completed"
            )
            if not has_sibling and not owned_names:
                findings.append(Finding(
                    INFO, "host-unmeasurable", lane,
                    f"silent for {silent_hours:.1f}h. No other declared lane "
                    f"serves a label set it serves, and every job name it ran "
                    f"was also run by a declared lane, so neither demand "
                    f"witness exists for it. Not idle -- unmeasurable.",
                ))
                continue

            findings.append(Finding(
                INFO, "host-idle", lane,
                f"silent for {silent_hours:.1f}h but only {len(demand)} job(s) "
                f"it serves completed elsewhere in the last "
                f"{contract.host_silence_hours}h (needs "
                f"{contract.host_demand_min_jobs}). No demand, no verdict.",
            ))

    return findings



# ── Matching ────────────────────────────────────────────────────────────


SELF_HOSTED_KIND = "self-hosted"
HOSTED_KIND = "github-hosted"
SENTINEL_KIND = "sentinel"
UNKNOWN_KIND = "unknown"


def classify_target(target: Any, contract: Contract) -> str:
    """What kind of `runs-on` value is this?

    GitHub's own discriminator is the literal `self-hosted` label, so an array
    carrying it is a self-hosted label set. Everything else must be named in an
    allowlist rather than assumed: `runs-on: [macos-15]` is a perfectly legal
    hosted array, and `runs-on: [macos-15x]` is a typo that queues forever, and
    nothing structural distinguishes them.
    """
    if isinstance(target, str):
        if target in contract.sentinels:
            return SENTINEL_KIND
        if target in contract.github_hosted_labels:
            return HOSTED_KIND
        return UNKNOWN_KIND
    if isinstance(target, list):
        if SELF_HOSTED in target:
            return SELF_HOSTED_KIND
        if target and all(item in contract.github_hosted_labels for item in target):
            return HOSTED_KIND
        return UNKNOWN_KIND
    return UNKNOWN_KIND


def matching_runners(labels: list[str], runners: list[Runner]) -> list[Runner]:
    """Runners that satisfy EVERY requested label (GitHub's own rule)."""
    want = set(labels)
    return [r for r in runners if want <= r.labels]


def has_service_evidence(labels: list[str], served: list[set[str]]) -> bool:
    """Did any dispatched job request exactly this lane's label set?

    Exact equality, not containment: a job served with a superset was routed
    by a different lane and says nothing about whether THIS lane's labels have
    a provisioner.
    """
    want = set(labels)
    return any(want == s for s in served)


# ── Event-class-v2 profile evidence ──


def _fleet_finding(kind: str, subject: str, detail: str) -> Finding:
    return Finding(ERROR, kind, subject, detail)


def _profile_lane(data: dict[str, Any], spec: dict[str, Any]) -> dict[str, Any] | None:
    lanes = data.get("lane", [])
    if not isinstance(lanes, list):
        return None
    matches = [row for row in lanes if isinstance(row, dict)
               and row.get("id") == spec["lane_id"]
               and row.get("repo") == spec["repo"]]
    return matches[0] if len(matches) == 1 else None


def _event_projection(contract: Contract) -> tuple[dict[str, Any] | None, str | None]:
    """Canonical shared shape for code, TartCI profile, and fleet manifest."""
    spec = contract.event_class_v2
    if spec is None:
        return None, None
    if not isinstance(spec, dict):
        return None, "event_class_v2 must be an object"
    classes = spec.get("classes", [])
    omit_labels = spec.get("omit_labels", [])
    profiles = spec.get("profiles", [])
    if (not isinstance(classes, list)
            or not all(isinstance(row, dict)
                       and all(isinstance(row.get(key), str) and row[key]
                               for key in ("event", "label", "workflow"))
                       and type(row.get("runner_group_id")) is int
                       and type(row.get("lease_priority")) is int
                       for row in classes)
            or not isinstance(omit_labels, list)
            or not all(isinstance(label, str) and label for label in omit_labels)
            or not isinstance(profiles, list) or not profiles
            or not all(isinstance(row, dict)
                       and all(isinstance(row.get(key), str) and row[key]
                               for key in ("name", "manifest_host", "source_path"))
                       for row in profiles)
            or not all(isinstance(spec.get(key), str) and spec[key]
                       for key in ("variable", "lane_id", "repo",
                                   "assignment_mode"))):
        return None, "event_class_v2 has invalid typed fields"
    matching = [lane for lane in contract.lanes
                if lane.variable == spec.get("variable")]
    labels = [row.get("label") for row in classes]
    events = [row.get("event") for row in classes]
    group_ids = {row.get("runner_group_id") for row in classes}
    profile_names = [row["name"] for row in profiles]
    profile_hosts = [row["manifest_host"] for row in profiles]
    profile_sources = [row["source_path"] for row in profiles]
    if (len(matching) != 1 or not isinstance(matching[0].expect, list)
            or not all(isinstance(label, str) for label in matching[0].expect)):
        return None, "event_class_v2 must name one array-valued lane"
    if (len(events) != 2 or set(events) != {"merge_group", "pull_request"}
            or len(labels) != len(set(labels)) or len(group_ids) != 1
            or spec["assignment_mode"] != "event-class-v2"):
        return None, "event-class-v2 needs both events, unique labels, and one group"
    if any(len(values) != len(set(values)) for values in (
            profile_names, profile_hosts, profile_sources)):
        return None, "event-class-v2 profile declarations must be unique"
    if len(omit_labels) != 1:
        return None, "event-class-v2 requires exactly one legacy omit label"
    # build.yml rewrites a selector only when it lacks the event's own class. A
    # selector that carries one therefore reaches that event as written, so it
    # may hold neither an omit label nor a second class label.
    carried = [label for label in labels if label in matching[0].expect]
    if carried and (len(carried) > 1
                    or any(label in matching[0].expect for label in omit_labels)):
        return None, ("pre-dispatch selector carries an event-class label together "
                      "with an omit label or a second class label")
    # Otherwise the rewrite drops both kinds before appending this event's class,
    # so neither is part of the base.
    base = [label for label in matching[0].expect
            if label not in omit_labels and label not in labels]
    tiers = [{key: row[key] for key in ("label", "workflow", "runner_group_id")}
             for row in classes]
    return {
        "dynamic_selector": {
            "base_labels": matching[0].expect,
            "event_labels": {row["event"]: row["label"] for row in classes},
            "legacy_label_removed_before_dispatch": omit_labels[0],
        },
        "lease_priority": {row["event"]: row["lease_priority"] for row in classes},
        "pulp_lane": {
            "assignment_mode": spec["assignment_mode"],
            "base_labels": base,
            "omit_labels": omit_labels,
            "repo": spec["repo"],
            "runner_group_id": tiers[0]["runner_group_id"],
            "tiers": tiers,
        },
    }, None


def _project(data: Any, shape: dict[str, Any]) -> dict[str, Any]:
    """Select only typed fields Pulp owns; ignore provider-private additions."""
    if not isinstance(data, dict):
        return {}
    return {key: (_project(data.get(key, {}), value)
                  if isinstance(value, dict) else data.get(key))
            for key, value in shape.items()}


def _diff_paths(expected: Any, actual: Any, prefix: str = "") -> list[str]:
    if type(expected) is not type(actual):
        return [prefix]
    if isinstance(expected, dict):
        return [path for key, value in expected.items()
                for path in _diff_paths(value, actual.get(key),
                                        f"{prefix}.{key}" if prefix else key)]
    if isinstance(expected, list):
        if len(expected) != len(actual):
            return [prefix]
        return [path for index, value in enumerate(expected)
                for path in _diff_paths(value, actual[index],
                                        f"{prefix}[{index}]")]
    return [] if expected == actual else [prefix]


def _profile_projection(data: dict[str, Any], spec: dict[str, Any]) -> dict[str, Any] | None:
    lane = _profile_lane(data, spec)
    if lane is None:
        return None
    tiers = lane.get("tier")
    return {
        "assignment_mode": lane.get("assignment_mode"),
        "base_labels": lane.get("labels"),
        "omit_labels": lane.get("assignment_omit_labels", []),
        "repo": lane.get("repo"),
        "runner_group_id": lane.get("runner_group_id"),
        "tiers": tiers,
    }


def check_event_class_evidence(
    contract: Contract,
    profile_inputs: list[tuple[Path, dict[str, Any]]] | None = None,
    receipt_inputs: list[tuple[Path, dict[str, Any]]] | None = None,
    source_manifest: tuple[Path, dict[str, Any]] | None = None,
) -> list[Finding]:
    """Reconcile optional, read-only TartCI fleet evidence.

    Inputs are fixtures: this never discovers hosts, reads launchd, or invokes
    TartCI. Pulp owns its repo-specific labels; TartCI remains a generic source
    of profile and install-receipt evidence.
    """
    spec = contract.event_class_v2
    if spec is None:
        return []
    expected, contract_error = _event_projection(contract)
    if contract_error:
        subject = (spec.get("variable", "event_class_v2")
                   if isinstance(spec, dict) else "event_class_v2")
        return [_fleet_finding(
            "event-class-contract", str(subject), contract_error)]
    assert expected is not None
    findings: list[Finding] = []
    declared_profiles = {row["name"]: row for row in spec.get("profiles", [])}
    profiles: dict[str, tuple[Path, dict[str, Any]]] = {}
    for path, data in profile_inputs or []:
        name = data.get("name") if isinstance(data, dict) else None
        subject = str(name or path)
        declared = declared_profiles.get(name) if isinstance(name, str) else None
        lane = _profile_lane(data, spec) if isinstance(data, dict) else None
        profile_view = _profile_projection(data, spec) if lane else None
        tiers = lane.get("tier", []) if lane else []
        fixed_priority = bool(lane and ("priority" in lane or (
            isinstance(tiers, list) and any(
            isinstance(row, dict) and "priority" in row
            for row in tiers))))
        paths = (_diff_paths(expected["pulp_lane"], profile_view)
                 if profile_view is not None else ["pulp_lane"])
        if (not isinstance(data, dict) or type(data.get("schema")) is not int
                or data.get("schema") != 1):
            paths.append("schema")
        host = data.get("host", {}) if isinstance(data, dict) else {}
        if not isinstance(host, dict):
            host = {}
        for key in ("id", "tart_home"):
            if not isinstance(host.get(key), str) or not host[key].strip():
                paths.append(f"host.{key}")
        if declared is not None:
            declared_parts = Path(declared["source_path"]).parts
            if path.parts[-len(declared_parts):] != declared_parts:
                paths.append("source_path")
        duplicate = isinstance(name, str) and name in profiles
        if declared is None or duplicate or fixed_priority or paths:
            reasons = paths
            if declared is None:
                reasons.append("profile declaration")
            if duplicate:
                reasons.append("duplicate profile")
            if fixed_priority:
                reasons.append("fixed lane priority")
            findings.append(_fleet_finding(
                "profile-contract-drift", subject,
                "TartCI source profile differs at: " + ", ".join(reasons),
            ))
        if isinstance(name, str) and name not in profiles:
            profiles[name] = (path, data)

    seen_receipts: set[str] = set()
    for path, receipt in receipt_inputs or []:
        profile_name = receipt.get("profile") if isinstance(receipt, dict) else None
        subject = str(profile_name or path)
        source = profiles.get(profile_name) if isinstance(profile_name, str) else None
        digest = hashlib.sha256(source[0].read_bytes()).hexdigest() if source else None
        installed_path = receipt.get("config_path") if isinstance(receipt, dict) else None
        # TartCI receipts name the installed host snapshot
        # (~/.config/tartci/macos-fleet-profile.toml), not the checked-in
        # profiles/<host>.toml source. Their exact-byte digest is the portable
        # cross-root binding; comparing those intentionally different paths
        # would reject every genuine installation receipt.
        if (not isinstance(receipt, dict)
                or type(receipt.get("schema")) is not int
                or receipt.get("schema") != 2
                or not isinstance(profile_name, str) or source is None
                or profile_name in seen_receipts
                or not isinstance(installed_path, str)
                or not Path(installed_path).is_absolute()
                or receipt.get("config_sha256") != digest):
            findings.append(_fleet_finding(
                "profile-receipt-drift", subject,
                "receipt schema/profile/digest does not bind one exact supplied "
                f"source profile (source sha256={digest!r}).",
            ))
        if isinstance(profile_name, str):
            seen_receipts.add(profile_name)

    if source_manifest is None:
        return findings

    manifest_path, manifest = source_manifest
    if not isinstance(manifest, dict):
        findings.append(_fleet_finding(
            "source-manifest-drift", str(manifest_path),
            "private fleet source manifest must be a JSON object.",
        ))
        return findings
    mismatches = _diff_paths(expected, _project(manifest, expected))
    source_paths = manifest.get("source_paths", {})
    if not isinstance(source_paths, dict):
        mismatches.append("source_paths")
        source_paths = {}
    if type(manifest.get("schema")) is not int or manifest.get("schema") != 1:
        mismatches.append("schema")
    topology_source = source_paths.get("pulp_topology")
    if topology_source != "tools/scripts/runner_topology.json":
        mismatches.append("source_paths.pulp_topology")

    manifest_profiles = source_paths.get("tartci_profiles", [])
    if not isinstance(manifest_profiles, list):
        manifest_profiles = []
        mismatches.append("source_paths.tartci_profiles")
    hosts = manifest.get("hosts", {})
    if not isinstance(hosts, dict):
        mismatches.append("hosts")
        hosts = {}
    for name, declared in declared_profiles.items():
        if declared["source_path"] not in manifest_profiles:
            mismatches.append("source_paths.tartci_profiles")
        manifest_host = hosts.get(declared["manifest_host"], {})
        if not isinstance(manifest_host, dict):
            mismatches.append(f"hosts.{declared['manifest_host']}")
            manifest_host = {}
        for key in ("host_id", "tart_home"):
            if (not isinstance(manifest_host.get(key), str)
                    or not manifest_host[key].strip()):
                mismatches.append(f"hosts.{declared['manifest_host']}.{key}")
        supplied = profiles.get(name)
        if supplied is None:
            continue
        _profile_path, profile_data = supplied
        profile_host = profile_data.get("host", {})
        if not isinstance(profile_host, dict):
            profile_host = {}
        lane_data = _profile_lane(profile_data, spec)
        host_expected = {"host_id": profile_host.get("id"),
                         "tart_home": profile_host.get("tart_home")}
        for key in ("min_queued_age_seconds", "supervisors", "vm_cores"):
            if lane_data and key in manifest_host:
                host_expected[key] = lane_data.get(key)
        mismatches.extend(_diff_paths(
            host_expected,
            manifest_host,
            f"hosts.{declared['manifest_host']}"))
    if mismatches:
        findings.append(_fleet_finding(
            "source-manifest-drift", str(manifest_path),
            "private fleet source manifest differs at: "
            + ", ".join(sorted(set(mismatches))),
        ))
    return findings


# ── Checks ──────────────────────────────────────────────────────────────


def _level_for(lane: Lane) -> str:
    return ERROR if lane.severity == "required" else WARN


def static_evidence(served: list[set[str]]):
    """An evidence provider backed by a fixed list (fixtures, tests)."""
    return lambda _lane: served


def static_queued_ages(ages: list[int]):
    """A queued-age provider backed by a fixed list (fixtures, tests)."""
    return lambda _lane, _labels: list(ages)


def fetch_queued_job_ages(repo: str, labels: list[str]) -> list[int]:
    """Seconds each currently-QUEUED job has been waiting for this label set.

    Exact label equality, matching `has_service_evidence`: a job requesting a
    superset was routed by a different lane, so its wait says nothing about
    this one.

    This reads the queue rather than history on purpose. Service history is a
    claim about the past and cannot expire, so a lane that served jobs for
    weeks and died an hour ago still satisfies it. The queue is the only
    surface where a dead provisioner is visible while it is happening.
    """
    now = datetime.now(timezone.utc)
    want = set(labels)
    ages: list[int] = []
    try:
        runs = _api([f"repos/{repo}/actions/runs?status=queued&per_page=50"])
    except subprocess.CalledProcessError:
        return []
    for run in runs.get("workflow_runs", []) or []:
        try:
            jobs = _api([f"repos/{repo}/actions/runs/{run['id']}/jobs"])
        except subprocess.CalledProcessError:
            continue
        for job in jobs.get("jobs", []) or []:
            if job.get("status") != "queued":
                continue
            if set(job.get("labels", [])) != want:
                continue
            stamp = job.get("created_at") or run.get("created_at")
            if not stamp:
                continue
            ages.append(int((now - _parse_ts(stamp)).total_seconds()))
    return ages


def check_selector_parsing(
    contract: Contract, workflows_dir: Path
) -> list[Finding]:
    """Would setting a contracted lane's variable actually route, or hang?

    Every other check here asks whether capacity exists. This one asks whether
    the workflow can express the answer at all. A `runs-on` that interpolates a
    lane variable without `fromJSON` collapses the JSON array into ONE literal
    label; no runner carries it, and GitHub queues the job forever rather than
    failing it. Capacity is irrelevant — the live incident on 2026-08-16 used a
    HOSTED value and still hung a required check repo-wide.

    This tool was green throughout that window because attribution is a
    substring search: it answers "which workflows mention this variable", which
    is a different question and cannot distinguish a parsed reference from an
    interpolated one. The gap is narrow and specific, so this is additive — no
    existing adjudication changes.
    """
    findings: list[Finding] = []
    if not workflows_dir.is_dir():
        return findings
    offenders = workflow_runner_selector_audit.audit_directory(workflows_dir)
    if not offenders:
        return findings
    declared = {lane.variable for lane in contract.lanes}
    for offender in offenders:
        # Report undeclared variables too. A lane absent from the contract is
        # exactly the one nobody is watching, so staying silent about it would
        # reproduce the failure this check exists for.
        scope = "" if offender.variable in declared else " (not in the contract)"
        findings.append(Finding(
            ERROR, "unparsed-selector", offender.variable,
            f"{offender.workflow}:{offender.line} interpolates this variable "
            f"into `runs-on` without fromJSON{scope}. Setting it would yield "
            "one literal JSON-array label that no runner carries, and GitHub "
            "queues such a job forever instead of failing it.",
        ))
    return findings


def check(
    contract: Contract,
    runners: list[Runner],
    variables: dict[str, str],
    evidence: Any,
    workflows_dir: Path | None = None,
    unread_scopes: list[str] | None = None,
    queued_ages: Any = None,
    service_records: Any = None,
    now: datetime | None = None,
) -> list[Finding]:
    """`evidence` is a callable lane -> list of served label sets, invoked ONLY
    when an ephemeral lane has no live runner. A list is accepted for
    convenience and wrapped. Laziness matters: the scan costs API calls, and a
    healthy fleet must not pay for them every sweep.

    `workflows_dir` enables the selector-parsing check. It is optional so that
    offline fixture runs, which have no workflow tree, keep working unchanged.

    `unread_scopes` names the runner scopes that refused the census (see
    `RunnerInventory`). It downgrades no verdict — it only replaces the claim
    "nothing serves this lane" with the claim the evidence actually supports.
    `queued_ages` is a callable (lane, labels) -> list of seconds that jobs
    have been queued on the lane, invoked under the same laziness rule as
    `evidence`. It defaults to empty, which reproduces every verdict this
    check made before it existed: no caller that omits it can see a changed
    result.

    `service_records` is a callable (now) -> (records, degraded reasons)
    feeding the per-host silence census, or a plain list of records. It
    defaults to None, which skips the census entirely, so every caller that
    omits it sees exactly the findings it saw before the census existed. It
    takes the clock rather than reading its own so a provider that walks
    history bounds that walk against the instant the verdict is judged at.

    `now` is the clock the census reads. It exists so a test can pin it: a
    fixture anchored on a constant while the code under test reads the wall
    clock passes only for as long as the window it was written in, which is a
    test with an expiry date. Production omits it and gets the real clock.
    """
    if not callable(evidence):
        evidence = static_evidence(evidence)
    if queued_ages is None:
        queued_ages = static_queued_ages([])
    elif not callable(queued_ages):
        queued_ages = static_queued_ages(queued_ages)
    findings = check_event_class_evidence(contract)
    declared = {lane.variable for lane in contract.lanes}

    if workflows_dir is not None:
        findings.extend(check_selector_parsing(contract, workflows_dir))

    # Cost guard: a paid-overflow variable that is set at all.
    for name in contract.must_remain_unset:
        if name in variables:
            findings.append(Finding(
                ERROR, "must-unset", name,
                f"contracted to stay UNSET but is set to {variables[name]!r}. "
                f"{contract.must_remain_unset_why}",
            ))

    # Non-selector controls can still invalidate selector behavior. Keep their
    # exact live values reviewed beside the lanes they influence.
    for name, control in contract.routing_controls.items():
        actual = variables.get(name)
        effective = actual if actual is not None else control.unset_fallback
        if effective != control.expect:
            findings.append(Finding(
                ERROR, "control-drift", name,
                f"live value {actual!r} (effective {effective!r}) != "
                f"contracted {control.expect!r}. "
                "Reconcile the routing control and topology contract together.",
            ))

    # A live routing variable nobody declared — a lane added blind.
    for name in sorted(variables):
        if not name.endswith("_RUNS_ON_JSON"):
            continue
        if name in declared or name in contract.must_remain_unset:
            continue
        findings.append(Finding(
            ERROR, "undeclared", name,
            f"set to {variables[name]!r} but has no lane in runner_topology.json. "
            "Every routing variable must be a reviewed artifact: add a lane "
            "declaring the labels it is intended to route to.",
        ))

    for lane in contract.lanes:
        findings.extend(_check_lane(lane, contract, runners, variables, evidence,
                                    unread_scopes or [], queued_ages))

    if service_records is not None:
        if not callable(service_records):
            service_records = static_service_records(service_records)
        # One clock for the whole census. The provider walks history against
        # the same instant the classifier judges against, so a lane the walk
        # proved non-silent cannot be re-read as silent moments later on the
        # records the walk stopped fetching because of that proof.
        now = now or datetime.now(timezone.utc)
        records, degraded = service_records(now)
        findings.extend(classify_host_silence(
            contract, records, runners, now=now, degraded=degraded))

    return findings


def _check_lane(
    lane: Lane,
    contract: Contract,
    runners: list[Runner],
    variables: dict[str, str],
    evidence: Any,
    unread_scopes: list[str],
    queued_ages: Any = None,
) -> list[Finding]:
    findings: list[Finding] = []
    if queued_ages is None:
        queued_ages = static_queued_ages([])

    if lane.variable not in variables:
        if lane.require_explicit_value:
            findings.append(Finding(
                _level_for(lane), "unset", lane.variable,
                "contract requires an explicit value, but the variable is not "
                f"set. Unset would activate {lane.unset_fallback!r}. "
                f"Purpose: {lane.purpose}",
            ))
            return findings
        # Unset is not automatically broken. A workflow usually supplies its own
        # `|| <default>` when the variable is empty (GitHub treats unset and
        # empty identically), so the lane still routes — to the fallback. The
        # fallback is what actually runs jobs, so it is what gets adjudicated.
        if lane.unset_fallback is None:
            findings.append(Finding(
                _level_for(lane), "unset", lane.variable,
                f"declared as a {lane.severity} lane with no documented "
                "workflow fallback, but the variable is not set. "
                f"Purpose: {lane.purpose}",
            ))
            return findings
        return _check_target(lane, contract, runners, evidence, lane.unset_fallback,
                             origin="workflow fallback (variable unset)",
                             unread_scopes=unread_scopes,
                             queued_ages=queued_ages)

    # ── drift: the variable must match what the contract says it routes to.
    actual_raw = variables[lane.variable]

    # A sentinel is a bare word by design, not a JSON array — `local-only` is
    # the documented off switch for macOS overflow, because emptiness cannot
    # disable a lane whose workflow `||` default would just re-fill it. It has
    # to be recognized BEFORE the parse: json.loads() rejects it, so the lane's
    # deliberate off state was being reported as a malformed value that would
    # "fail at dispatch." A standing error for an intended state is worse than
    # no check, because it teaches everyone to skim past this report.
    if actual_raw in contract.sentinels:
        if actual_raw != lane.expect:
            findings.append(Finding(
                ERROR, "drift", lane.variable,
                f"live sentinel {actual_raw!r} != contracted "
                f"{lane.expect!r}. Reconcile both together.",
            ))
        return findings

    try:
        actual = json.loads(actual_raw)
    except json.JSONDecodeError:
        findings.append(Finding(
            ERROR, "malformed", lane.variable,
            f"value {actual_raw!r} is not valid JSON; `fromJSON()` in the "
            "workflow will fail at dispatch.",
        ))
        return findings

    # Sentinel contracts are representation-sensitive. The workflow compares
    # the raw value before `fromJSON`; JSON-quoted `"local-only"` is therefore
    # a runner selector, not the off switch, even though json.loads produces
    # the same Python string. A different real selector is ordinary drift and
    # must continue through black-hole adjudication below.
    if (
        isinstance(lane.expect, str)
        and lane.expect in contract.sentinels
        and actual == lane.expect
    ):
        findings.append(Finding(
            ERROR, "sentinel-encoding", lane.variable,
            f"contracted sentinel {lane.expect!r} must be stored as that exact "
            f"bare value; live raw value is {actual_raw!r}.",
        ))
        return findings

    # A GitHub-hosted label routes the same whether it is stored as a bare string
    # or a one-element array.
    def routed(value: Any) -> Any:
        if isinstance(value, str) and value in contract.github_hosted_labels:
            return [value]
        return value

    if routed(actual) != routed(lane.expect):
        findings.append(Finding(
            ERROR, "drift", lane.variable,
            f"live value {json.dumps(actual)} != contracted {json.dumps(lane.expect)}. "
            "The variable was edited without updating the contract (or vice "
            "versa). Reconcile both together.",
        ))
        # Adjudicate satisfiability against what is LIVE — that is what is
        # actually routing jobs right now, whatever the contract wishes.
        target = actual
    else:
        target = lane.expect

    findings.extend(_check_target(lane, contract, runners, evidence, target,
                                  origin="variable", unread_scopes=unread_scopes,
                                  queued_ages=queued_ages))
    return findings


def _check_target(
    lane: Lane,
    contract: Contract,
    runners: list[Runner],
    evidence: Any,
    target: Any,
    origin: str,
    unread_scopes: list[str] | None = None,
    queued_ages: Any = None,
) -> list[Finding]:
    """Can anything actually serve this `runs-on` value?"""
    findings: list[Finding] = []
    if queued_ages is None:
        queued_ages = static_queued_ages([])
    kind = classify_target(target, contract)
    shown = json.dumps(target)

    if kind == SENTINEL_KIND:
        return findings  # an explicit off-switch, not a routing target

    if kind == HOSTED_KIND:
        return findings  # GitHub provides the capacity

    if kind == UNKNOWN_KIND:
        findings.append(Finding(
            ERROR, "hosted-unknown", lane.variable,
            f"{shown} ({origin}) carries no {SELF_HOSTED!r} label, so GitHub "
            "reads it as hosted image name(s), but it is not in "
            "`github_hosted_labels` or `sentinels`. Either it is a typo (jobs "
            "queue forever) or the allowlist needs the new image.",
        ))
        return findings

    # ── self-hosted lanes: can anything serve this label set?
    matches = matching_runners(target, runners)
    online = [r for r in matches if r.online]
    labels_str = json.dumps(target)

    if online:
        return findings

    if matches:
        # Registered but all offline: may just be asleep (m1 is intermittent).
        # A different failure from a label nothing owns — do not conflate.
        findings.append(Finding(
            WARN, "degraded", lane.variable,
            f"{labels_str} is satisfied only by OFFLINE runners "
            f"({', '.join(sorted(r.name for r in matches))}). The host may be "
            "asleep; jobs queue until it returns.",
        ))
        return findings

    # A lane with no runner AND work piling up on it is not "idle".
    #
    # Queue AGE is the signal, never queue presence. On a JIT lane the healthy
    # sequence is job-queues-first, then the provisioner notices and boots, so
    # "queued job + no live runner" is the ordinary transient - a check in that
    # shape would fire on every burst and be switched off within a week. What
    # cannot be normal is work still waiting after the provisioning budget.
    #
    # This runs BEFORE the service-history short-circuits below because history
    # cannot expire: a lane served for weeks and dead for hours satisfies it
    # and reports "the provisioner is alive and idle" over a stalled queue.
    stalled = max(queued_ages(lane, target), default=0)
    if stalled and stalled >= contract.queued_stall_seconds:
        findings.append(Finding(
            _level_for(lane), "queue-stalled", lane.variable,
            f"{labels_str} has no live runner and its oldest queued job has "
            f"waited {stalled // 60}m, past the "
            f"{contract.queued_stall_seconds // 60}m provisioning budget. "
            "Work is arriving and nothing is answering it. "
            f"Purpose: {lane.purpose}",
        ))
        return findings

    if lane.dispatch_only:
        if has_service_evidence(target, evidence(lane)):
            findings.append(Finding(
                OK, "dispatch-only-idle", lane.variable,
                f"{labels_str} has no live runner, but a matching manual job "
                "was served within the lookback window.",
            ))
            return findings
        findings.append(Finding(
            _level_for(lane), "dispatch-only-unverified", lane.variable,
            f"{labels_str} has no live runner. This lane is operator-dispatched, "
            f"but no matching job was served in the last "
            f"{contract.lookback_hours}h; verify its provisioner before dispatch.",
        ))
        return findings

    if lane.provisioning == "ephemeral":
        # No live runner proves nothing for a JIT lane — check service history.
        if has_service_evidence(target, evidence(lane)):
            findings.append(Finding(
                OK, "ephemeral-idle", lane.variable,
                f"{labels_str} has no live runner, but jobs were served on it "
                "within the lookback window: the provisioner is alive and idle.",
            ))
            return findings
        if unread_scopes:
            findings.append(_visibility_incomplete(
                lane, labels_str, unread_scopes,
                f"It has also served no job in the last {contract.lookback_hours}h, "
                "which is what an idle provisioner behind an unreadable scope "
                "looks like too.",
            ))
            return findings
        findings.append(Finding(
            _level_for(lane), "black-hole", lane.variable,
            f"{labels_str} is carried by NO registered runner and has served NO "
            f"job in the last {contract.lookback_hours}h. Nothing provisions it. "
            "Jobs routed here queue forever with no error. "
            f"Purpose: {lane.purpose}",
        ))
        return findings

    if unread_scopes:
        findings.append(_visibility_incomplete(
            lane, labels_str, unread_scopes,
            "A runner registered in that scope would carry these labels and "
            "never appear here.",
        ))
        return findings

    findings.append(Finding(
        _level_for(lane), "black-hole", lane.variable,
        f"{labels_str} is carried by NO registered runner (online or offline). "
        "Jobs routed here queue forever with no error. "
        f"Purpose: {lane.purpose}",
    ))
    return findings


def _visibility_incomplete(
    lane: Lane,
    labels_str: str,
    unread_scopes: list[str],
    census_note: str,
) -> Finding:
    """The lane matched nothing, but the census did not read every scope.

    Emitted at the lane's NORMAL level, never below it. Downgrading it would
    make a persistent token-scope regression report green every hour and
    auto-close its own tracking issue, hiding a genuinely dead lane behind a
    permissions bug — the exact substitution of "unobserved" for "healthy"
    that the union of scopes exists to prevent.
    """
    scopes = ", ".join(unread_scopes)
    return Finding(
        _level_for(lane), "visibility-incomplete", lane.variable,
        f"{labels_str} is carried by no runner the census could see — but the "
        f"census is INCOMPLETE: {scopes} refused the query, so runners "
        f"registered there were never read. {census_note} "
        "This is NOT downgraded to a warning, because a genuine black hole on "
        "an org-scoped lane looks exactly like this. Restore the token's "
        f"`Administration: Read` scope for {scopes}, or verify this lane's "
        "provisioner manually, before treating the lane as either healthy or "
        f"dead. Purpose: {lane.purpose}",
    )


# ── Reporting ───────────────────────────────────────────────────────────


def render(findings: list[Finding]) -> str:
    lines: list[str] = []
    errors = [f for f in findings if f.level == ERROR]
    warns = [f for f in findings if f.level == WARN]
    infos = [f for f in findings if f.level == INFO]

    for f in errors:
        lines.append(f"  ERROR [{f.kind}] {f.variable}")
        lines.append(f"         {f.detail}")
    for f in warns:
        lines.append(f"  WARN  [{f.kind}] {f.variable}")
        lines.append(f"         {f.detail}")
    # INFO reaches the step summary and the exit code ignores it, so a census
    # line can report what it saw without opening an issue or failing a run.
    for f in infos:
        lines.append(f"  INFO  [{f.kind}] {f.variable}")
        lines.append(f"         {f.detail}")

    if errors:
        lines.append("")
        lines.append(f"runner-topology: {len(errors)} error(s), {len(warns)} warning(s).")
        lines.append("A lane pointing at labels nothing serves is SILENT: GitHub")
        lines.append("queues the job instead of failing it, so the symptom is")
        lines.append("'jobs pile up while the pool looks busy', never an error.")
        lines.append("Fix by reconciling the repo variable and this contract, or by")
        lines.append("bringing the provisioner for those labels back online.")
        if any(f.kind == "visibility-incomplete" for f in findings):
            # This summary is what the tracking issue shows first, so it must
            # not send an operator to reroute a lane when the actual defect is
            # that the census could not read a runner scope.
            lines.append("")
            lines.append("SOME LANES ABOVE WERE NOT FULLY OBSERVED: a runner scope refused")
            lines.append("the census, so their labels matched nothing that could be read.")
            lines.append("Repair the token scope before rerouting anything — until then")
            lines.append("neither 'healthy' nor 'dead' is established for those lanes.")
    elif warns:
        lines.append("")
        lines.append(f"runner-topology: OK ({len(warns)} warning(s)).")
    else:
        lines.append("runner-topology: OK — every lane resolves to a live runner.")
    return "\n".join(lines)


# ── Overrides + static mode ─────────────────────────────────────────────


def _iso_date(value: str):
    try:
        return datetime.strptime(value, "%Y-%m-%d").date()
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"expected YYYY-MM-DD, got {value!r}") from exc


def override_findings(contract: Contract, today) -> list[Finding]:
    """Override problems as findings, plus one INFO line per active override.

    Every mode reports these, so an override that outlives its expiry turns
    the hourly live sweep red as well as the offline audit.
    """
    statuses, problems = static_audit.check_overrides(contract.raw, contract, today)
    findings = [Finding(ERROR, kind, subject, detail)
                for kind, subject, detail in problems]
    for st in statuses:
        findings.append(Finding(
            INFO, "override", st.subject,
            f"{st.id}: {json.dumps(st.value)} owned by {st.owner}, since "
            f"{st.since} ({st.age_days}d), expires {st.expires} "
            f"({st.days_left}d left)"))
        if st.days_left is not None and 0 <= st.days_left <= 7:
            findings.append(Finding(
                WARN, "override-expiring", st.subject,
                f"{st.id} expires in {st.days_left} day(s); owner {st.owner}; "
                f"revert condition: {st.revert_condition}"))
    return findings


def observed_supply_findings(contract: Contract, contract_path: Path, workflows_dir: Path,
                             repo: str, records: list[ServiceRecord],
                             now: datetime) -> list[Finding]:
    """Declared registrations serving required lanes vs the jobs that ran.

    Advisory by construction (INFO/WARN, never ERROR): the census walk can stop
    early once every host is proven, and it covers one workflow, so an IDLE or
    NOT_OBSERVED here is a prompt to look, not a verdict to page on.
    """
    if not contract.static_snapshot:
        return []
    try:
        snapshot = static_audit.load_snapshot(
            contract_path.resolve().parent / contract.static_snapshot)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        return [Finding(INFO, "observed-supply", "snapshot", f"unreadable: {exc}")]
    in_repo = [reg for reg in snapshot.registrations if reg.repo == repo]
    required = static_audit.required_registrations(contract, snapshot, workflows_dir, repo)
    since = now - timedelta(hours=contract.lookback_hours)
    verdicts, undeclared = static_audit.classify_observed(required, records, since, in_repo)
    findings = []
    for v in verdicts:
        level = WARN if v.verdict == static_audit.NOT_OBSERVED else INFO
        seen = f", last seen {v.last_seen}" if v.last_seen else ""
        findings.append(Finding(level, "observed-supply", v.registration,
                                f"{v.verdict}{seen}: {v.detail}"))
    for v in undeclared:
        findings.append(Finding(WARN, "observed-supply", v.registration,
                                f"{v.verdict}, last seen {v.last_seen}: {v.detail}"))
    return findings


def run_static(contract: Contract, contract_path: Path, snapshot_path: Path | None,
               workflows_dir: Path, repo: str, today, as_json: bool) -> int:
    if snapshot_path is None:
        if not contract.static_snapshot:
            print("runner-topology: --mode=static needs --snapshot or "
                  "static_supply.snapshot in the contract", file=sys.stderr)
            return 2
        snapshot_path = contract_path.resolve().parent / contract.static_snapshot
    try:
        snapshot = static_audit.load_snapshot(snapshot_path)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"runner-topology: snapshot unreadable: {exc}", file=sys.stderr)
        return 2
    rows = static_audit.evaluate(contract, snapshot, workflows_dir, repo)
    statuses, problems = static_audit.check_overrides(contract.raw, contract, today)
    problems.extend(
        ("override-expiring", status.subject,
         f"{status.id} expires in {status.days_left} day(s); owner {status.owner}; "
         f"revert condition: {status.revert_condition}")
        for status in statuses
        if status.days_left is not None and 0 <= status.days_left <= 7
    )
    if as_json:
        print(static_audit.rows_json(rows, statuses, problems))
    else:
        print(static_audit.render_table(rows, snapshot, statuses, problems))
    return static_audit.exit_code(rows, problems)


# ── Entry point ─────────────────────────────────────────────────────────


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=["hint", "report", "static"], default="report",
                    help="report: exit 1 on error. hint: advisory, always exit 0. "
                         "static: offline reachability against the checked-in "
                         "advertised-labels snapshot (declared supply, no network); "
                         "exit 1 when a required lane is UNSERVED or an override "
                         "is expired/invalid.")
    ap.add_argument("--contract", type=Path, default=DEFAULT_CONTRACT)
    ap.add_argument("--repo", default=DEFAULT_REPO)
    ap.add_argument("--runners-json", type=Path,
                    help="Offline fixture instead of a live API call.")
    ap.add_argument("--variables-json", type=Path)
    ap.add_argument("--jobs-json", type=Path,
                    help="Fixture of served label sets (list of label lists).")
    ap.add_argument("--queued-jobs-json", type=Path,
                    help="Fixture of queued-job ages in seconds (list of ints).")
    ap.add_argument("--service-records-json", type=Path,
                    help="Fixture of jobs-API job objects for the per-host "
                         "service-silence census (list of job objects).")
    ap.add_argument("--workflows-dir", type=Path,
                    help="Workflow directory used to find a lane's consumers.")
    ap.add_argument("--fleet-profile", type=Path, action="append", default=[],
                    help="Read-only TartCI source profile fixture (repeatable).")
    ap.add_argument("--fleet-receipt", type=Path, action="append", default=[],
                    help="Read-only installed-profile receipt fixture (repeatable).")
    ap.add_argument("--fleet-source-manifest", type=Path,
                    help="Read-only private desired-fleet manifest fixture.")
    ap.add_argument("--snapshot", type=Path,
                    help="Advertised-labels snapshot for --mode=static (defaults "
                         "to the contract's static_supply.snapshot).")
    ap.add_argument("--today", type=_iso_date,
                    help="Clock for override expiry (YYYY-MM-DD); tests pin it.")
    ap.add_argument("--json", action="store_true", help="Emit findings as JSON.")
    args = ap.parse_args(argv)

    try:
        contract = load_contract(args.contract)
        profile_inputs = [
            (path, load_toml_fixture(path)) for path in args.fleet_profile
        ]
        receipt_inputs = [
            (path, json.loads(path.read_text(encoding="utf-8"))) for path in args.fleet_receipt
        ]
        source_manifest = (
            (args.fleet_source_manifest,
             json.loads(args.fleet_source_manifest.read_text(encoding="utf-8")))
            if args.fleet_source_manifest else None
        )
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"runner-topology: evidence input failed: {exc}", file=sys.stderr)
        return 0 if args.mode == "hint" else 2
    workflows_dir = args.workflows_dir or (
        HERE.parent.parent / ".github" / "workflows"
    )
    today = args.today or datetime.now(timezone.utc).date()

    if args.mode == "static":
        return run_static(contract, args.contract, args.snapshot, workflows_dir,
                          args.repo, today, args.json)

    offline_inputs = bool(args.runners_json and args.variables_json)
    unread_scopes: list[str] = []
    if offline_inputs:
        runners = parse_runners(json.loads(args.runners_json.read_text(encoding="utf-8")))
        variables = parse_variables(json.loads(args.variables_json.read_text(encoding="utf-8")))
        evidence = static_evidence(
            parse_served_label_sets(json.loads(args.jobs_json.read_text(encoding="utf-8")))
            if args.jobs_json else [])
        queued_ages = static_queued_ages(
            [int(v) for v in json.loads(args.queued_jobs_json.read_text(encoding="utf-8"))]
            if args.queued_jobs_json else [])
        service_records = static_service_records(parse_service_records(
            json.loads(args.service_records_json.read_text(encoding="utf-8")))
        ) if args.service_records_json else None
    else:
        try:
            inventory = fetch_runner_inventory(args.repo)
            runners = inventory.runners
            unread_scopes = inventory.unread_scopes
            for warning in inventory.warnings:
                print(f"runner-topology: WARNING: {warning}", file=sys.stderr)
            variables = fetch_variables(args.repo)
        except FileNotFoundError:
            print(f"runner-topology: `{resolve_cli()}` not found; cannot read "
                  "live state.", file=sys.stderr)
            return 0 if args.mode == "hint" else 2
        except subprocess.CalledProcessError as exc:
            print(f"runner-topology: GitHub API call failed: "
                  f"{exc.stderr.strip()[:400]}", file=sys.stderr)
            return 0 if args.mode == "hint" else 2

        def evidence(lane: Lane) -> list[set[str]]:
            # Called only when an ephemeral lane has no live runner, and scoped
            # to the workflows that actually consume the lane — a repo-wide
            # "last N runs" sweep is not a time window on a busy repo.
            consumers = find_consuming_workflows(lane.variable, workflows_dir)
            if not consumers:
                return []
            return fetch_served_label_sets(
                args.repo, contract.lookback_hours, consumers,
                contract.runs_per_workflow, manual_only=lane.dispatch_only)

        def queued_ages(lane: Lane, labels: Any) -> list[int]:
            # Same laziness contract as `evidence`: only reached when a lane
            # has no live runner, so a healthy fleet pays no API calls.
            return fetch_queued_job_ages(args.repo, labels)

        def service_records(now: datetime) -> tuple[list[ServiceRecord], list[str]]:
            # Unlike the lane providers this cannot be lazy: whether a host
            # stopped serving is only answerable from history. The cost is
            # bounded by the early exit and the run cap instead.
            return fetch_service_records(
                args.repo, contract.host_workflow,
                contract.host_observation_hours, contract.host_silence_hours,
                contract.host_max_runs, contract.hosts, now=now)

        if not contract.hosts:
            service_records = None

    # The observed-supply layer reads the records the host census already
    # fetched; wrapping the provider keeps it to one crawl.
    census: dict[str, Any] = {}
    if service_records is not None:
        provider = (service_records if callable(service_records)
                    else static_service_records(service_records))

        def service_records(now: datetime, _provider=provider):  # noqa: F811
            census["now"] = now
            census["result"] = _provider(now)
            return census["result"]

    findings = check(contract, runners, variables, evidence, workflows_dir,
                     unread_scopes, queued_ages, service_records)
    findings.extend(override_findings(contract, today))
    if "result" in census:
        findings.extend(observed_supply_findings(
            contract, args.contract, workflows_dir, args.repo,
            census["result"][0], census["now"]))
    if profile_inputs or receipt_inputs or source_manifest:
        findings.extend(
            finding for finding in check_event_class_evidence(
                contract, profile_inputs, receipt_inputs, source_manifest)
            if finding not in findings
        )

    if args.json:
        print(json.dumps([{
            "level": f.level, "kind": f.kind,
            "variable": f.variable, "detail": f.detail,
        } for f in findings], indent=2))
    else:
        print(render(findings))

    if args.mode == "hint":
        return 0
    return 1 if any(f.level == ERROR for f in findings) else 0


if __name__ == "__main__":
    sys.exit(main())
