#!/usr/bin/env python3
"""Report an off-gate lane's result as ONE tracking issue per lane.

Lanes that run nightly, postsubmit or by manual dispatch sit off the required
gate, so a red run blocks nobody and is easy to miss. Each such lane calls
.github/workflows/offgate-report.yml from a final ``if: always()`` job, which
runs this script:

* red run (failure, cancelled, startup_failure, timed_out, or a missing run
  found by the heartbeat): find the open ``off-gate red: <lane>`` issue, or
  create it, and append a comment with the run link, head sha and first
  failing step. Never a second open issue for one lane.
* green run: comment on that issue and close it.
* anything else (skipped, neutral, empty): no write. A lane that stops running
  is caught by ``heartbeat``, which reads tools/ci/offgate-lanes.json.

Writes happen only when the caller sets ``report_issue`` and the ref is
``refs/heads/main``, so a fork pull request or a branch dispatch can never open
or close main's issue. Every write is best effort: a failed write is a
warning, and the script always exits 0 so the report can never turn a lane
red or block a pull request.

``plan`` is the dry run: it takes recorded API JSON and prints the writes the
live run would make.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import pathlib
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

RED = {"failure", "cancelled", "startup_failure", "timed_out", "missing"}
GREEN = {"success"}
SEVERITIES = ("main-broken", "release", "advisory")
PARKED_PLATFORMS = {"linux", "windows"}
MAIN_REF = "refs/heads/main"
BASE_LABEL = "ci-offgate"
TITLE_PREFIX = "off-gate red: "
MANIFEST = pathlib.Path(__file__).resolve().parent / "offgate-lanes.json"
LABEL_COLORS = {BASE_LABEL: "b60205"}


def issue_title(lane: str) -> str:
    return f"{TITLE_PREFIX}{lane}"


def issue_labels(severity: str, platform: str, area: str = "") -> list[str]:
    """Exactly four kinds: ci-offgate, severity:*, area:* and PARKED/<platform>."""
    labels = [BASE_LABEL, f"severity:{severity}"]
    if area:
        labels.append(f"area:{area}")
    if platform.lower() in PARKED_PLATFORMS:
        labels.append(f"PARKED/{platform.lower()}")
    return labels


def classify(conclusion: str) -> str:
    """Return ``red``, ``green`` or ``noop`` for a calling run's conclusion."""
    value = (conclusion or "").strip().lower()
    if value in RED:
        return "red"
    if value in GREEN:
        return "green"
    return "noop"


MARKER = "<!-- offgate:{url}:{conclusion} -->"


def _excerpt_block(inp: dict) -> list[str]:
    excerpt = (inp.get("excerpt") or "").strip()
    if not excerpt:
        return []
    return ["", "<details><summary>Log excerpt</summary>", "", "```", excerpt, "```", "", "</details>"]


def comment_body(inp: dict, kind: str) -> str:
    lines = [
        f"**{'Red' if kind == 'red' else 'Green'}:** `{inp['lane']}` finished `{inp['conclusion']}`.",
        "",
        f"- Run: {inp.get('run_url') or '(no run link)'}",
        f"- Head: `{inp.get('sha') or 'unknown'}`",
    ]
    if kind == "red":
        lines.append(f"- First failure: {inp.get('detail') or 'not recorded; open the run'}")
        lines.extend(_excerpt_block(inp))
    else:
        lines.append("- This issue closes; the lane is passing again.")
    lines.append(MARKER.format(url=inp.get("run_url", ""), conclusion=inp.get("conclusion", "")))
    return "\n".join(lines)


def last_green_lines(inp: dict) -> list[str]:
    last = inp.get("last_green_sha") or ""
    if not last:
        return ["- Last green: none found on main"]
    out = [f"- Last green: `{last}` ({inp.get('last_green_url') or 'run link unavailable'})"]
    sha, repo = inp.get("sha") or "", inp.get("repo") or ""
    if sha and repo:
        out.append(f"- Commits since: https://github.com/{repo}/compare/{last}...{sha}")
        out.append(f"  (`git log --oneline {last[:12]}..{sha[:12]}`)")
    return out


def create_body(inp: dict) -> str:
    workflow = inp.get("workflow") or "(see tools/ci/offgate-lanes.json)"
    job = inp.get("job") or inp.get("watch_job") or "(workflow run)"
    lines = [
        f"Off-gate lane `{inp['lane']}` ({inp['severity']}, {inp['platform']}) is red.",
        "",
        "This lane runs off the required gate, so nothing blocks on it. This one issue",
        "tracks it: each further red run adds a comment, and the next green run closes it.",
        "",
        "## Lane",
        "",
        f"- Workflow: `{workflow}`, job `{job}`",
        f"- Area: {inp.get('area') or 'unassigned'}",
        f"- Expected cadence: `tools/ci/offgate-lanes.json`",
        "",
        "## First red",
        "",
        comment_body(inp, "red"),
        "",
        "## History",
        "",
        *last_green_lines(inp),
    ]
    if inp.get("repro"):
        lines += ["", "## Reproduce locally", "", "```", inp["repro"], "```"]
    lines += [
        "",
        "## Pick up",
        "",
        "Post a repair-claim comment on this issue before you start, so nobody else does the same work.",
        "Fix the first failing step above and push. The next green run of this lane closes this issue;",
        "do not close it by hand.",
    ]
    return "\n".join(lines)


def plan(inp: dict, open_issues: list[dict]) -> dict:
    """Pure decision: which issue writes does this run call for."""
    kind = classify(inp.get("conclusion", ""))
    out = {"kind": kind, "writes": False, "reason": "", "actions": []}
    if not inp.get("report_issue", True):
        out["reason"] = "report_issue is false"
        return out
    if inp.get("ref") != MAIN_REF:
        out["reason"] = f"ref {inp.get('ref')!r} is not {MAIN_REF}; issue writes are main-only"
        return out
    if kind == "noop":
        out["reason"] = f"conclusion {inp.get('conclusion')!r} is neither red nor green"
        return out
    title = issue_title(inp["lane"])
    marker = MARKER.format(url=inp.get("run_url", ""), conclusion=inp.get("conclusion", ""))
    if marker in (inp.get("known_text") or ""):
        out["reason"] = "this run is already recorded on the issue"
        return out
    matches = sorted(
        (i for i in open_issues if i.get("title") == title and "pull_request" not in i),
        key=lambda i: i["number"],
    )
    out["writes"] = True
    if kind == "red":
        if matches:
            out["actions"].append({"op": "comment", "number": matches[0]["number"], "body": comment_body(inp, "red")})
        else:
            labels = issue_labels(inp["severity"], inp["platform"], inp.get("area", ""))
            out["actions"].append({"op": "ensure_labels", "labels": labels})
            out["actions"].append({"op": "create", "title": title, "labels": labels, "body": create_body(inp)})
    elif matches:
        out["actions"].append({"op": "comment", "number": matches[0]["number"], "body": comment_body(inp, "green")})
        out["actions"].append({"op": "close", "number": matches[0]["number"]})
    else:
        out["writes"] = False
        out["reason"] = "green and no open issue"
    return out


# --------------------------------------------------------------------- manifest

def validate_manifest(data: object) -> list[str]:
    """Return a list of schema errors; empty means valid."""
    errors: list[str] = []
    if not isinstance(data, dict) or data.get("schema") != 1:
        return ["manifest must be an object with schema 1"]
    lanes = data.get("lanes")
    if not isinstance(lanes, list):
        return ["manifest needs a lanes list"]
    seen: set[str] = set()
    for index, lane in enumerate(lanes):
        where = f"lanes[{index}]"
        if not isinstance(lane, dict):
            errors.append(f"{where} is not an object")
            continue
        extra = set(lane) - {"lane", "workflow", "job", "severity", "platform", "area", "max_hours", "watch_job", "repro"}
        missing = {"lane", "workflow", "job", "severity", "area", "max_hours"} - set(lane)
        if extra:
            errors.append(f"{where} has unknown keys {sorted(extra)}")
        if missing:
            errors.append(f"{where} is missing {sorted(missing)}")
            continue
        name = lane["lane"]
        if not isinstance(name, str) or not name or name != name.strip():
            errors.append(f"{where}.lane must be a non-empty trimmed string")
        elif name in seen:
            errors.append(f"{where}.lane {name!r} is duplicated")
        else:
            seen.add(name)
        if not isinstance(lane["workflow"], str) or not lane["workflow"]:
            errors.append(f"{where}.workflow must be a non-empty string")
        if lane["job"] is not None and (not isinstance(lane["job"], str) or not lane["job"]):
            errors.append(f"{where}.job must be the reporting job's name, or null while the lane is read by the heartbeat")
        if not isinstance(lane["area"], str) or not re.fullmatch(r"[a-z][a-z0-9-]*", lane["area"]):
            errors.append(f"{where}.area must be a lowercase word such as ci, dsp, render, format, release")
        for key in ("watch_job", "repro"):
            if key in lane and (not isinstance(lane[key], str) or not lane[key]):
                errors.append(f"{where}.{key} must be a non-empty string")
        if isinstance(lane["workflow"], str) and (not lane["workflow"].endswith((".yml", ".yaml")) or "/" in lane["workflow"]):
            errors.append(f"{where}.workflow must be a bare workflow file name")
        if lane["severity"] not in SEVERITIES:
            errors.append(f"{where}.severity must be one of {SEVERITIES}")
        mh = lane["max_hours"]
        if mh is not None and (isinstance(mh, bool) or not isinstance(mh, (int, float)) or mh <= 0):
            errors.append(f"{where}.max_hours must be a positive number, or null for a lane run only by hand")
        if "platform" in lane and (not isinstance(lane["platform"], str) or not lane["platform"]):
            errors.append(f"{where}.platform must be a non-empty string")
    return errors


def stale_lanes(lanes: list[dict], latest_run: dict, now: dt.datetime) -> list[dict]:
    """Lanes whose newest main run is older than max_hours, or absent.

    ``latest_run`` maps workflow file to an ISO ``created_at`` or ``None``.
    """
    stale = []
    for lane in lanes:
        if lane["max_hours"] is None:  # run only by hand: no cadence to hold it to
            continue
        created = latest_run.get(lane["workflow"])
        if created is None:
            detail = f"no run of {lane['workflow']} on main"
        else:
            age = (now - dt.datetime.fromisoformat(created.replace("Z", "+00:00"))).total_seconds() / 3600
            if age <= lane["max_hours"]:
                continue
            detail = f"last run of {lane['workflow']} on main was {age:.0f}h ago (expected every {lane['max_hours']}h)"
        stale.append({"lane": lane, "detail": detail})
    return stale


# ------------------------------------------------------------------- live API

class Api:
    def __init__(self, repo: str, token: str, root: str = "https://api.github.com"):
        self.repo, self.token, self.root = repo, token, root

    def call(self, method: str, path: str, body: dict | None = None, query: dict | None = None):
        url = f"{self.root}/repos/{self.repo}{path}"
        if query:
            url += "?" + urllib.parse.urlencode(query)
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(url, data=data, method=method)
        req.add_header("Authorization", f"Bearer {self.token}")
        req.add_header("Accept", "application/vnd.github+json")
        req.add_header("X-GitHub-Api-Version", "2022-11-28")
        with urllib.request.urlopen(req, timeout=30) as resp:  # noqa: S310 (fixed https host)
            raw = resp.read()
        return json.loads(raw) if raw else None

    def open_offgate_issues(self) -> list[dict]:
        found: list[dict] = []
        for page in range(1, 6):
            batch = self.call("GET", "/issues", query={"state": "open", "labels": BASE_LABEL, "per_page": 100, "page": page})
            found.extend(batch)
            if len(batch) < 100:
                break
        return found

    def failure_context(self, run_id: str, watch_job: str = "") -> dict:
        """Best effort (needs actions: read): first failing step and a log excerpt."""
        try:
            jobs = self.call("GET", f"/actions/runs/{run_id}/jobs", query={"per_page": 100})["jobs"]
        except Exception:  # noqa: BLE001 - detail is optional
            return {}
        return self._context_from_jobs(jobs, watch_job)

    def _context_from_jobs(self, jobs: list[dict], watch_job: str = "") -> dict:
        for job in pick_jobs(jobs, watch_job):
            if job.get("conclusion") in ("failure", "cancelled", "timed_out"):
                step = next((st for st in job.get("steps", []) if st.get("conclusion") == "failure"), None)
                detail = f"job `{job['name']}`" + (f", step `{step['name']}`" if step else "")
                return {"detail": detail, "excerpt": self.job_excerpt(job.get("id"))}
        return {}

    def job_excerpt(self, job_id) -> str:
        if not job_id:
            return ""
        try:
            return excerpt_from_log(self.raw_log(f"{self.root}/repos/{self.repo}/actions/jobs/{job_id}/logs"))
        except Exception:  # noqa: BLE001
            return ""

    def raw_log(self, url: str) -> str:
        """The log endpoint redirects to blob storage, which must not see our token."""

        class NoRedirect(urllib.request.HTTPRedirectHandler):
            def redirect_request(self, *args, **kwargs):  # noqa: ANN002, ANN003
                return None

        req = urllib.request.Request(url)
        req.add_header("Authorization", f"Bearer {self.token}")
        req.add_header("Accept", "application/vnd.github+json")
        fetch = urllib.request.build_opener(NoRedirect).open  # a URL opener, not a file
        try:
            with fetch(req, timeout=30) as resp:
                return resp.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as err:
            if err.code not in (301, 302, 303, 307, 308) or not err.headers.get("Location"):
                raise
            with urllib.request.urlopen(err.headers["Location"], timeout=60) as resp:  # noqa: S310
                return resp.read().decode("utf-8", "replace")

    def last_green(self, workflow: str) -> dict:
        try:
            runs = self.call("GET", f"/actions/workflows/{workflow}/runs",
                             query={"branch": "main", "status": "success", "per_page": 1})["workflow_runs"]
        except Exception:  # noqa: BLE001
            return {}
        return {"last_green_sha": runs[0]["head_sha"], "last_green_url": runs[0]["html_url"]} if runs else {}


def pick_jobs(jobs: list[dict], watch_job: str = "") -> list[dict]:
    return [j for j in jobs if watch_job.lower() in j.get("name", "").lower()] if watch_job else jobs


def conclusion_for(run_conclusion: str, jobs: list[dict], watch_job: str = "") -> str:
    """A lane's result from its newest completed run; with watch_job, from that job alone."""
    if not watch_job:
        return run_conclusion or ""
    picked = [j.get("conclusion") or "" for j in pick_jobs(jobs, watch_job)]
    if not picked:
        return ""
    for bad in ("failure", "timed_out", "cancelled"):
        if bad in picked:
            return bad
    return "success" if all(c == "success" for c in picked) else "skipped"


SECRET = re.compile(r"(gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|(?i:bearer)\s+[A-Za-z0-9._~+/=-]{16,}|(?i:authorization:).*)")
STAMP = re.compile(r"^\d{4}-\d\d-\d\dT[\d:.]+Z ")


def excerpt_from_log(text: str, lines: int = 30) -> str:
    """The last ``lines`` log lines up to and including the first error, secrets masked."""
    rows = [STAMP.sub("", row) for row in text.splitlines()]
    end = next((i for i, row in enumerate(rows) if "##[error]" in row), len(rows) - 1)
    chunk = rows[max(0, end - lines + 1): end + 1]
    return "\n".join(SECRET.sub("***", row) for row in chunk)[:6000]


def lane_meta(lane: str, manifest_path: pathlib.Path = MANIFEST) -> dict:
    try:
        for entry in json.loads(manifest_path.read_text(encoding="utf-8"))["lanes"]:
            if entry["lane"] == lane:
                return entry
    except (OSError, ValueError, KeyError):
        pass
    return {}


def apply(actions: list[dict], api: Api) -> list[str]:
    """Run each write; a failed write is returned as a warning, never raised."""
    warnings = []
    for act in actions:
        try:
            if act["op"] == "ensure_labels":
                for label in act["labels"]:
                    try:
                        api.call("POST", "/labels", {"name": label, "color": LABEL_COLORS.get(label, "ededed")})
                    except urllib.error.HTTPError as err:
                        if err.code != 422:  # 422: label already exists
                            raise
            elif act["op"] == "create":
                api.call("POST", "/issues", {"title": act["title"], "body": act["body"], "labels": act["labels"]})
            elif act["op"] == "comment":
                api.call("POST", f"/issues/{act['number']}/comments", {"body": act["body"]})
            elif act["op"] == "close":
                api.call("PATCH", f"/issues/{act['number']}", {"state": "closed", "state_reason": "completed"})
        except Exception as err:  # noqa: BLE001 - best effort by contract
            warnings.append(f"{act['op']} failed: {err}")
    return warnings


def open_issues_has(open_issues: list[dict], lane: str) -> bool:
    return any(i.get("title") == issue_title(lane) for i in open_issues)


def _truthy(value: str | None, default: bool = True) -> bool:
    return default if value in (None, "") else value.strip().lower() in {"1", "true", "yes"}


def input_from_env(env: dict) -> dict:
    run_url = env.get("OFFGATE_RUN_URL") or (
        f"{env.get('GITHUB_SERVER_URL', 'https://github.com')}/{env.get('GITHUB_REPOSITORY', '')}"
        f"/actions/runs/{env.get('GITHUB_RUN_ID', '')}"
    )
    return {
        "lane": env.get("OFFGATE_LANE", ""),
        "severity": env.get("OFFGATE_SEVERITY", "advisory"),
        "platform": env.get("OFFGATE_PLATFORM", "macos"),
        "conclusion": env.get("OFFGATE_CONCLUSION", ""),
        "run_url": run_url,
        "detail": env.get("OFFGATE_DETAIL", ""),
        "report_issue": _truthy(env.get("OFFGATE_REPORT_ISSUE")),
        "sha": env.get("GITHUB_SHA", ""),
        "ref": env.get("GITHUB_REF", ""),
    }


def write_output(env: dict, result: dict) -> None:
    path = env.get("GITHUB_OUTPUT")
    if path:
        with open(path, "a", encoding="utf-8") as handle:
            handle.write(f"result={result['kind']}\nwrites={'true' if result['writes'] else 'false'}\n")


def cmd_run(env: dict) -> int:
    inp = input_from_env(env)
    problems = []
    if not inp["lane"]:
        problems.append("lane is empty")
    if inp["severity"] not in SEVERITIES:
        problems.append(f"severity {inp['severity']!r} is not one of {SEVERITIES}")
    if problems:
        print(f"::warning::off-gate report skipped: {'; '.join(problems)}")
        return 0
    api = Api(env.get("GITHUB_REPOSITORY", ""), env.get("GITHUB_TOKEN", ""), env.get("GITHUB_API_URL", "https://api.github.com"))
    try:
        open_issues = api.open_offgate_issues() if inp["ref"] == MAIN_REF and inp["report_issue"] else []
    except Exception as err:  # noqa: BLE001
        print(f"::warning::off-gate report could not list issues: {err}")
        return 0
    meta = lane_meta(inp["lane"])
    inp.update(repo=env.get("GITHUB_REPOSITORY", ""), area=meta.get("area", ""), workflow=meta.get("workflow", ""),
               job=meta.get("job") or "", repro=meta.get("repro", ""))
    if classify(inp["conclusion"]) == "red" and inp["ref"] == MAIN_REF and inp["report_issue"]:
        ctx = api.failure_context(env["GITHUB_RUN_ID"], meta.get("watch_job", "")) if env.get("GITHUB_RUN_ID") else {}
        inp["detail"] = inp["detail"] or ctx.get("detail", "")
        inp["excerpt"] = ctx.get("excerpt", "")
        if meta.get("workflow") and not open_issues_has(open_issues, inp["lane"]):
            inp.update(api.last_green(meta["workflow"]))
    result = plan(inp, open_issues)
    write_output(env, result)
    print(json.dumps({"kind": result["kind"], "reason": result["reason"], "ops": [a["op"] for a in result["actions"]]}))
    for warning in apply(result["actions"], api):
        print(f"::warning::off-gate report {warning}")
    return 0


def cmd_plan(path: str) -> int:
    fixture = json.loads(pathlib.Path(path).read_text(encoding="utf-8"))
    print(json.dumps(plan(fixture["input"], fixture.get("open_issues", [])), indent=2, sort_keys=True))
    return 0


def heartbeat_input(lane: dict, env: dict, fixture: bool, **fields) -> dict:
    repo = env.get("GITHUB_REPOSITORY", "")
    inp = {
        "lane": lane["lane"], "severity": lane["severity"], "platform": lane.get("platform", "macos"),
        "area": lane["area"], "workflow": lane["workflow"], "job": lane["job"] or "",
        "watch_job": lane.get("watch_job", ""), "repro": lane.get("repro", ""), "repo": repo,
        "report_issue": True, "sha": env.get("GITHUB_SHA", ""),
        "ref": MAIN_REF if fixture else env.get("GITHUB_REF", ""),
        "run_url": f"{env.get('GITHUB_SERVER_URL', 'https://github.com')}/{repo}/actions/workflows/{lane['workflow']}",
    }
    inp.update(fields)
    return inp


def cmd_heartbeat(env: dict, manifest_path: pathlib.Path, fixture: str | None) -> int:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    errors = validate_manifest(data)
    if errors:
        print("::warning::offgate-lanes.json is invalid: " + "; ".join(errors))
        return 0
    now = dt.datetime.now(dt.timezone.utc)
    api = Api(env.get("GITHUB_REPOSITORY", ""), env.get("GITHUB_TOKEN", ""), env.get("GITHUB_API_URL", "https://api.github.com"))
    latest: dict = {}
    completed: dict = {}
    known: dict = {}
    if fixture:
        recorded = json.loads(pathlib.Path(fixture).read_text(encoding="utf-8"))
        latest, open_issues = recorded["latest_run"], recorded.get("open_issues", [])
        completed, known = recorded.get("completed", {}), recorded.get("known_text", {})
        now = dt.datetime.fromisoformat(recorded["now"].replace("Z", "+00:00"))
    else:
        for wf in {lane["workflow"] for lane in data["lanes"]}:
            try:
                runs = api.call("GET", f"/actions/workflows/{wf}/runs", query={"branch": "main", "per_page": 1})["workflow_runs"]
                latest[wf] = runs[0]["created_at"] if runs else None
            except Exception as err:  # noqa: BLE001
                print(f"::warning::heartbeat could not read runs of {wf}: {err}")
                latest[wf] = "unreadable"
        open_issues = api.open_offgate_issues()
    for wf, created in list(latest.items()):
        if created == "unreadable":  # an unreadable API is not a missing run
            latest.pop(wf)
    lanes = [lane for lane in data["lanes"] if lane["workflow"] in latest]
    results = []

    def run_plan(inp: dict, why: str) -> None:
        nonlocal open_issues
        existing = next((i for i in open_issues if i.get("title") == issue_title(inp["lane"])), None)
        if existing and not fixture:
            try:
                comments = api.call("GET", f"/issues/{existing['number']}/comments", query={"per_page": 100})
                known[inp["lane"]] = (existing.get("body") or "") + "\n".join(c.get("body", "") for c in comments)
            except Exception:  # noqa: BLE001
                pass
        inp["known_text"] = known.get(inp["lane"], "")
        result = plan(inp, open_issues)
        results.append({"lane": inp["lane"], "why": why, "ops": [a["op"] for a in result["actions"]]})
        if not fixture:
            for warning in apply(result["actions"], api):
                print(f"::warning::heartbeat {warning}")
        if any(a["op"] == "create" for a in result["actions"]):
            open_issues = open_issues + [{"number": -1, "title": issue_title(inp["lane"])}]

    stale_names = set()
    for item in stale_lanes(lanes, latest, now):
        lane = item["lane"]
        stale_names.add(lane["lane"])
        run_plan(heartbeat_input(lane, env, bool(fixture), conclusion="missing", detail=item["detail"]), item["detail"])

    # A lane whose workflow has no report job is read from its newest completed run.
    for lane in lanes:
        if lane["job"] is not None:
            continue
        # A stale lane has no new run: its newest completed run is the one that
        # is already too old, so it must not close the missing-run issue.
        if lane["lane"] in stale_names:
            continue
        watch = lane.get("watch_job", "")
        if fixture:
            run = completed.get(lane["workflow"])
            if not run:
                continue
            jobs = run.get("jobs", [])
        else:
            try:
                runs = api.call("GET", f"/actions/workflows/{lane['workflow']}/runs",
                                query={"branch": "main", "status": "completed", "per_page": 1})["workflow_runs"]
                if not runs:
                    continue
                run = {"conclusion": runs[0]["conclusion"], "run_url": runs[0]["html_url"],
                       "sha": runs[0]["head_sha"], "id": runs[0]["id"]}
                jobs = api.call("GET", f"/actions/runs/{run['id']}/jobs", query={"per_page": 100})["jobs"] if watch or run["conclusion"] != "success" else []
            except Exception as err:  # noqa: BLE001
                print(f"::warning::heartbeat could not read the newest run of {lane['workflow']}: {err}")
                continue
        conclusion = conclusion_for(run.get("conclusion", ""), jobs, watch)
        fields = {"conclusion": conclusion, "run_url": run.get("run_url", ""), "sha": run.get("sha", "")}
        if classify(conclusion) == "red":
            ctx = {"detail": run.get("detail", ""), "excerpt": run.get("excerpt", "")} if fixture else api._context_from_jobs(jobs, watch)
            fields["detail"] = ctx.get("detail", "")
            fields["excerpt"] = ctx.get("excerpt", "")
            if not fixture and lane["workflow"]:
                fields.update(api.last_green(lane["workflow"]))
            if fixture:
                fields.update({k: run[k] for k in ("last_green_sha", "last_green_url") if k in run})
        run_plan(heartbeat_input(lane, env, bool(fixture), **fields), f"newest run {conclusion}")
    print(json.dumps({"stale": [r for r in results if r["why"] != "" and not r["why"].startswith("newest")],
                      "observed": [r for r in results if r["why"].startswith("newest")]}, indent=2, sort_keys=True))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("run")
    p = sub.add_parser("plan")
    p.add_argument("fixture")
    h = sub.add_parser("heartbeat")
    h.add_argument("--manifest", default=str(MANIFEST))
    h.add_argument("--fixture")
    sub.add_parser("validate")
    args = parser.parse_args(argv)
    if args.cmd == "run":
        return cmd_run(dict(os.environ))
    if args.cmd == "plan":
        return cmd_plan(args.fixture)
    if args.cmd == "heartbeat":
        return cmd_heartbeat(dict(os.environ), pathlib.Path(args.manifest), args.fixture)
    errors = validate_manifest(json.loads(MANIFEST.read_text(encoding="utf-8")))
    for error in errors:
        print(f"error: {error}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
