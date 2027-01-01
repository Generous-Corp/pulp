#!/usr/bin/env python3
"""Daily upstream drift report for ``tools/deps/manifest.json``.

``collect`` asks upstream about every pinned dependency and writes JSON and
markdown. It writes nothing to GitHub.

``publish`` takes that JSON and maintains ONE tracking issue. The state of the
previous run is kept in a hidden comment in the issue body, and one comment is
posted only when something changed that somebody should act on:

* a dependency became behind;
* a dependency that was already behind got a newer release in its pinned line
  (the release most likely to be a drop-in bump);
* a lookup started failing.

Movement of a branch tip and newer releases outside the pinned line update the
body without a comment.

A lookup that failed is reported as ``lookup_failed``, never as current or
missing, and the last answer it did give is carried forward so that a failure
followed by the same answer raises no second alert. When every lookup fails the
issue is left alone and ``publish`` exits non-zero, so the off-gate report
notices the lane.

The report is advisory and needs the network, so no required check runs it.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import datetime
import json
import os
import re
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "ci"))

import audit  # noqa: E402
import offgate_report  # noqa: E402

STATES = ("behind", "lookup_failed", "current", "not_checked")

# The tracker is found by this exact title; changing it orphans the open issue.
ISSUE_TITLE = "Dependency drift: weekly audit"
STATE_OPEN = "<!-- deps-drift-state:"
STATE_CLOSE = "-->"
STATE_LINE = re.compile(r"^<!-- deps-drift-state:(.*)-->$", re.MULTILINE)

# How many leading version numbers name a release line. The default is
# major.minor; Node.js maintains a whole major.
LINE_DEPTH = {"Node.js runtime": 1}

VERSION_START = re.compile(r"\d+\.\d+")
REVISION_TAG = re.compile(r"r(\d+)")
COMMIT_ID = re.compile(r"[0-9a-f]{7,40}")

ATTEMPTS = 3
RETRY_SECONDS = 2.0


def version_key(tag: str) -> tuple[int, ...] | None:
    """Every number of a release tag, so build and fourth parts still count.

    ``audit.semver_key`` stops at three, which makes ``v24.0.3.1`` and a later
    ``v24.0.3.2`` equal.
    """
    revision = REVISION_TAG.fullmatch(tag)
    if revision:
        return (int(revision.group(1)),)
    start = VERSION_START.search(tag)
    if not start:
        return None
    return tuple(int(part) for part in re.findall(r"\d+", tag[start.start():]))


def newer(left: tuple[int, ...], right: tuple[int, ...]) -> bool:
    width = max(len(left), len(right))
    return left + (0,) * (width - len(left)) > right + (0,) * (width - len(right))


def is_calendar(key: tuple[int, ...]) -> bool:
    return key[0] >= 1000


def tag_prefix(tag: str) -> str:
    """The text in front of the version, which names one project's tag series."""
    if REVISION_TAG.fullmatch(tag):
        return "r"
    start = VERSION_START.search(tag)
    return tag[:start.start()] if start else tag


def release_tags(tags: list[str], pin: tuple[int, ...], tag_pattern: str | None) -> list[tuple[tuple[int, ...], str]]:
    pattern = re.compile(tag_pattern) if tag_pattern else None
    found = []
    for tag in tags:
        if pattern is not None and not pattern.fullmatch(tag):
            continue
        # A slash marks a sub-module's tag (``go/v1.0.0``).
        if "/" in tag or audit.PRERELEASE_RE.search(tag):
            continue
        key = version_key(tag)
        if key is None:
            continue
        # Date-shaped tags outrank every real release of a project that does not
        # version by date.
        if pattern is None and is_calendar(key) and not is_calendar(pin):
            continue
        found.append((key, tag))
    return found


def highest(candidates: list[tuple[tuple[int, ...], str]]) -> tuple[tuple[int, ...], str] | None:
    best = None
    for candidate in candidates:
        if best is None or newer(candidate[0], best[0]):
            best = candidate
    return best


def retrying(call, sleep=time.sleep):
    for attempt in range(1, ATTEMPTS + 1):
        try:
            return call()
        except (audit.GitLookupFailed, audit.ReleaseLookupUnavailable):
            if attempt == ATTEMPTS:
                raise
            sleep(RETRY_SECONDS * attempt)


def row(name: str, pinned: str, state: str, detail: str, *, attempted: bool,
        latest_in_line: str | None = None, latest_overall: str | None = None) -> dict:
    return {"name": name, "pinned": pinned, "state": state, "latest_in_line": latest_in_line,
            "latest_overall": latest_overall, "detail": detail, "attempted": attempted}


def pinned_commit(dep: dict) -> str | None:
    commit, version = dep["upstream"].get("commit"), dep.get("version")
    if isinstance(commit, str) and COMMIT_ID.fullmatch(commit.lower()):
        return commit.lower()
    if isinstance(version, str) and COMMIT_ID.fullmatch(version.lower()):
        # ``version`` can also hold a date such as 20260101. An abbreviated
        # commit made only of digits is not told apart from one.
        if len(version) == 40 or not version.isdigit():
            return version.lower()
    return None


def ref_tip(repo: str, ref: str, sleep) -> str | None:
    output = retrying(lambda: audit.run_git_ls_remote(repo, ref), sleep)
    return output.split()[0].lower() if output else None


def check_branch(dep: dict, sleep) -> dict:
    upstream = dep["upstream"]
    name, repo = dep["name"], dep.get("repository", "")
    pin = pinned_commit(dep)
    if pin is None:
        return row(name, dep.get("version", ""), "not_checked",
                   "follows a branch but records no commit to compare", attempted=False)
    branch = upstream.get("ref")
    ref = "HEAD" if upstream["kind"] == "git-head" else f"refs/heads/{branch}"
    label = "HEAD" if ref == "HEAD" else branch
    tip = ref_tip(repo, ref, sleep)
    if tip is None:
        return row(name, pin[:12], "lookup_failed", f"{label} not found upstream", attempted=True)
    if tip.startswith(pin):
        return row(name, pin[:12], "current", f"pin is the tip of {label}", attempted=True,
                   latest_overall=tip[:12])
    return row(name, pin[:12], "behind", f"tip of {label} differs from the pin", attempted=True,
               latest_overall=tip[:12])


def check_commit(dep: dict, sleep) -> dict:
    name = dep["name"]
    pin = dep["upstream"]["ref"].lower()
    tip = ref_tip(dep.get("repository", ""), "HEAD", sleep)
    if tip is None:
        return row(name, pin[:12], "lookup_failed", "HEAD not found upstream", attempted=True)
    if tip.startswith(pin):
        return row(name, pin[:12], "current", "pin is the tip of HEAD", attempted=True,
                   latest_overall=tip[:12])
    return row(name, pin[:12], "not_checked", "commit pin; age not compared", attempted=True)


def check_release(dep: dict, sleep) -> dict:
    upstream = dep["upstream"]
    name, repo = dep["name"], dep.get("repository", "")
    ref = upstream.get("ref") or upstream.get("tag") or ""
    key = version_key(ref)
    if key is None:
        return row(name, ref or dep.get("version", ""), "not_checked",
                   "pinned ref is not a version", attempted=False)
    tag_pattern = upstream.get("tag_pattern")
    output = retrying(lambda: audit.run_git_ls_remote(repo, options=("--tags", "--refs")), sleep)
    tags = [line.split("\t", 1)[1].removeprefix("refs/tags/") for line in output.splitlines() if "\t" in line]
    if ref not in tags:
        return row(name, ref, "lookup_failed", "pinned tag not found upstream", attempted=True)
    candidates = release_tags(tags, key, tag_pattern)
    depth = LINE_DEPTH.get(name, 1 if is_calendar(key) else 2)
    in_line = highest([c for c in candidates if c[0][:depth] == key[:depth]])
    in_line_newer = in_line is not None and newer(in_line[0], key)
    in_line_tag = in_line[1] if in_line else ref

    note = ""
    try:
        released = retrying(lambda: audit.github_latest_release(repo), sleep)
    except audit.ReleaseLookupUnavailable as unavailable:
        # A newer tag in the pinned line proves the pin is behind. Nothing here
        # can prove it is current, and tag order across lines is a guess.
        reason = f"releases API unavailable: {unavailable}"
        if in_line_newer:
            return row(name, ref, "behind", f"newer tag in the pinned line; {reason}",
                       attempted=True, latest_in_line=in_line_tag)
        return row(name, ref, "lookup_failed", reason, attempted=True, latest_in_line=in_line_tag)

    # A project can publish a pre-release as its "latest" release.
    if released and (audit.PRERELEASE_RE.search(released)
                     or (tag_pattern and not re.fullmatch(tag_pattern, released))):
        released = None
    released_key = version_key(released) if released else None
    if released_key is not None:
        overall = highest([(released_key, released)] + ([in_line] if in_line else []))
    else:
        # Tag order alone cannot tell a release from a stray tag of another
        # series, so stay with the pinned tag's own prefix.
        series = tag_prefix(ref)
        overall = highest([c for c in candidates if tag_prefix(c[1]) == series])
        note = "newest release taken from tag order"
        # A project can rename its series, so say what was left out.
        other = highest([c for c in candidates if tag_prefix(c[1]) != series])
        if other is not None and newer(other[0], overall[0] if overall else key):
            note += f"; higher tag in another series: {other[1]}, not compared"
    overall_tag = overall[1] if overall else ref
    behind = in_line_newer or (overall is not None and newer(overall[0], key))
    if behind:
        where = "in the pinned line" if in_line_newer else "outside the pinned line only"
        detail = f"newer release {where}"
    else:
        detail = "no newer release"
    return row(name, ref, "behind" if behind else "current", "; ".join(filter(None, [detail, note])),
               attempted=True, latest_in_line=in_line_tag, latest_overall=overall_tag)


def check_dependency(dep: dict, sleep=time.sleep) -> dict:
    kind = dep["upstream"]["kind"]
    name, version = dep["name"], dep.get("version", "")
    try:
        if kind in ("git-tag", "github_release"):
            return check_release(dep, sleep)
        if kind in ("git-branch", "git-head"):
            return check_branch(dep, sleep)
        if kind == "git-commit":
            return check_commit(dep, sleep)
    except (audit.GitLookupFailed, audit.ReleaseLookupUnavailable) as failed:
        return row(name, version, "lookup_failed", str(failed), attempted=True)
    except Exception as error:  # noqa: BLE001 - one bad row must not stop the rest
        return row(name, version, "lookup_failed", f"{type(error).__name__}: {error}", attempted=True)
    reason = {
        "none": "no upstream lookup declared",
        "url-snapshot": "URL snapshot; no release feed to compare",
    }.get(kind, f"unsupported upstream kind {kind}")
    return row(name, version, "not_checked", reason, attempted=False)


def collect(manifest: list[dict], workers: int = 8, sleep=time.sleep) -> list[dict]:
    # Resolved once here so the pool does not race to run the token command.
    audit.github_token()
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        return list(pool.map(lambda dep: check_dependency(dep, sleep), manifest))


def all_lookups_failed(rows: list[dict]) -> bool:
    attempted = [r for r in rows if r["attempted"]]
    return bool(attempted) and all(r["state"] == "lookup_failed" for r in attempted)


# ------------------------------------------------------------------- comparison

def advanced(before: str | None, after: str | None) -> bool:
    """A newer release in the line, for projects whose lines mean something.

    Date-versioned projects release too often for each one to be news.
    """
    if not before or not after:
        return False
    old, new = version_key(before), version_key(after)
    return bool(old and new and not is_calendar(new) and newer(new, old))


def compare(previous: dict | None, rows: list[dict]) -> tuple[dict, list[str]]:
    """The state to store, and one line for each change worth a comment.

    ``previous`` is None when no run has stored a state; that run records a
    baseline and reports no change.
    """
    state: dict = {}
    news: list[str] = []
    for item in rows:
        if not item["attempted"]:
            continue
        name = item["name"]
        before = (previous or {}).get(name, {})
        if item["state"] == "lookup_failed":
            state[name] = {**before, "failing": True}
            if not before.get("failing"):
                news.append(f"lookup started failing: {plain(name)} ({plain(item['detail'])})")
            continue
        latest = item["latest_in_line"]
        # A partial answer (releases API down) keeps the last known value.
        state[name] = {"state": item["state"], "latest_in_line": latest or before.get("latest_in_line")}
        if item["state"] != "behind":
            continue
        newest = latest if latest and latest != item["pinned"] else item["latest_overall"] or latest
        if before.get("state") != "behind":
            news.append(f"newly behind: {plain(name)} {plain(item['pinned'])} -> {plain(newest or '?')}")
        elif advanced(before.get("latest_in_line"), latest):
            news.append(f"newer in the pinned line: {plain(name)} {plain(before['latest_in_line'])} -> {plain(latest)}")
    return state, [] if previous is None else news


# -------------------------------------------------------------------- rendering

def plain(value: object) -> str:
    """Upstream names are untrusted: keep them from forming markdown or mentions."""
    text = " ".join(str(value).split())
    text = text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    text = text.replace("|", "\\|").replace("`", "'").replace("[", "\\[")
    return offgate_report.MENTION.sub("@\u200b", text)


def render_markdown(rows: list[dict], generated: str) -> str:
    counts = {s: sum(1 for r in rows if r["state"] == s) for s in STATES}
    lines = [
        f"_Generated {generated} from `tools/deps/manifest.json` by `tools/deps/drift_report.py`._",
        "",
        f"**{len(rows)} dependencies:** {counts['behind']} behind, {counts['lookup_failed']} lookup failed, "
        f"{counts['current']} current, {counts['not_checked']} not checked.",
        "",
        "Bump on a branch, following the Dependency Update Workflow in CLAUDE.md.",
    ]
    titles = {"behind": "Behind", "lookup_failed": "Lookup failed", "current": "Current",
              "not_checked": "Not checked"}
    for state in STATES:
        chosen = [r for r in rows if r["state"] == state]
        if not chosen:
            continue
        lines += ["", f"## {titles[state]} ({len(chosen)})", "",
                  "| Name | Pinned | Newest in line | Newest overall | Detail |",
                  "|------|--------|----------------|----------------|--------|"]
        for item in sorted(chosen, key=lambda r: r["name"].lower()):
            cells = [item["name"], item["pinned"], item["latest_in_line"] or "-",
                     item["latest_overall"] or "-", item["detail"]]
            lines.append("| " + " | ".join(plain(c) for c in cells) + " |")
    return "\n".join(lines) + "\n"


def state_comment(state: dict) -> str:
    # Escaped so no upstream name can close the HTML comment early.
    encoded = json.dumps(state, sort_keys=True, separators=(",", ":"))
    encoded = encoded.replace("<", "\\u003c").replace(">", "\\u003e")
    return f"{STATE_OPEN}{encoded}{STATE_CLOSE}"


def read_state(body: str | None) -> dict | None:
    found = STATE_LINE.findall((body or "").replace("\r\n", "\n"))
    if not found:
        return None
    try:
        state = json.loads(found[-1])
    except json.JSONDecodeError:
        return None
    if not isinstance(state, dict) or not all(isinstance(v, dict) for v in state.values()):
        return None
    return state


# ---------------------------------------------------------------- tracking issue

def find_tracker(issues: list[dict]) -> dict | None:
    """The tracker this workflow filed. A same-title issue from anyone else is ignored."""
    mine = [i for i in issues if offgate_report.is_trusted_tracker(i, ISSUE_TITLE)]
    if not mine:
        return None
    # An open one wins; otherwise the newest closed one carries the last state.
    return max(mine, key=lambda i: (i.get("state") == "open", i["number"]))


def plan(report: dict, tracker: dict | None) -> list[dict]:
    """Pure decision: the issue writes this report calls for, in order."""
    rows = report["rows"]
    if all_lookups_failed(rows):
        return []
    previous = read_state(tracker.get("body")) if tracker else None
    state, news = compare(previous, rows)
    body = render_markdown(rows, report["generated"]) + "\n" + state_comment(state) + "\n"
    drift = any(r["state"] in ("behind", "lookup_failed") for r in rows)
    is_open = bool(tracker) and tracker.get("state") == "open"
    if tracker is None:
        return [{"op": "create", "body": body}] if drift else []
    number = tracker["number"]
    actions: list[dict] = []
    # The comment goes first: if the body write then fails, the next run repeats
    # the alert, which is better than recording it as delivered.
    if news:
        text = "\n".join(f"- {line}" for line in news)
        actions.append({"op": "comment", "number": number, "body": f"Dependency drift changed:\n\n{text}"})
    if drift:
        actions.append({"op": "update", "number": number, "body": body, "reopen": not is_open})
    elif is_open:
        actions.append({"op": "update", "number": number, "body": body, "reopen": False})
        actions.append({"op": "comment", "number": number,
                        "body": "Every checked dependency is current. Closing."})
        actions.append({"op": "close", "number": number})
    return actions


class IssueApi(offgate_report.Api):
    def search_issues(self, query: str) -> list[dict]:
        """One page of issue search; the endpoint sits outside ``/repos/{repo}``."""
        url = f"{self.root}/search/issues?" + urllib.parse.urlencode({"q": query, "per_page": 100})
        request = urllib.request.Request(url, headers={
            "Authorization": f"Bearer {self.token}", "Accept": "application/vnd.github+json",
            "User-Agent": "pulp-deps-audit"})
        with urllib.request.urlopen(request, timeout=30) as response:  # noqa: S310 (fixed https host)
            found = json.load(response)
        # A partial page can omit the tracker, which would file a second one.
        if found.get("incomplete_results"):
            raise RuntimeError("issue search returned incomplete results")
        return found["items"]


def list_trackers(api) -> list[dict]:
    # Search, not the issue list: the list's creator filter returns nothing for a
    # bot account, and the repository has too many issues to walk.
    return api.search_issues(
        f'repo:{api.repo} is:issue in:title "{ISSUE_TITLE}" author:app/github-actions')


def apply(actions: list[dict], api) -> None:
    """Run each write in order. A failure raises: a silent one would hide drift."""
    for action in actions:
        if action["op"] == "create":
            api.call("POST", "/issues", {"title": ISSUE_TITLE, "body": action["body"]})
        elif action["op"] == "comment":
            api.call("POST", f"/issues/{action['number']}/comments", {"body": action["body"]})
        elif action["op"] == "update":
            change = {"body": action["body"]}
            if action["reopen"]:
                change["state"] = "open"
            api.call("PATCH", f"/issues/{action['number']}", change)
        elif action["op"] == "close":
            api.call("PATCH", f"/issues/{action['number']}", {"state": "closed", "state_reason": "completed"})


def publish(report: dict, env: dict, dry_run: bool, api=None) -> int:
    if all_lookups_failed(report["rows"]):
        print("::error::every upstream lookup failed; the tracking issue was left unchanged")
        return 1
    if env.get("GITHUB_REF") != offgate_report.MAIN_REF:
        dry_run = True
    if api is None:
        api = IssueApi(env.get("GITHUB_REPOSITORY", ""), env.get("GITHUB_TOKEN", ""),
                                 env.get("GITHUB_API_URL", "https://api.github.com"))
    actions = plan(report, find_tracker(list_trackers(api)))
    print(json.dumps({"dry_run": dry_run, "ops": [a["op"] for a in actions]}))
    for action in actions:
        if action["op"] == "comment":
            print(action["body"])
    if not dry_run:
        apply(actions, api)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    gather = sub.add_parser("collect", help="query upstream and write the report")
    gather.add_argument("--json", required=True, type=Path)
    gather.add_argument("--markdown", required=True, type=Path)
    post = sub.add_parser("publish", help="maintain the tracking issue from a report")
    post.add_argument("--report", required=True, type=Path)
    post.add_argument("--dry-run-value", default="false",
                      help="the workflow's dry_run input; only 'false' writes")
    args = parser.parse_args(argv)

    if args.command == "collect":
        generated = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
        rows = collect(audit.load_manifest())
        args.json.write_text(json.dumps({"generated": generated, "rows": rows}, indent=2) + "\n",
                             encoding="utf-8")
        markdown = render_markdown(rows, generated)
        args.markdown.write_text(markdown, encoding="utf-8")
        sys.stdout.write(markdown)
        return 0
    return publish(json.loads(args.report.read_text(encoding="utf-8")), dict(os.environ),
                   args.dry_run_value.strip().lower() != "false")


if __name__ == "__main__":
    raise SystemExit(main())
