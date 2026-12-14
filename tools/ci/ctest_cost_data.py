#!/usr/bin/env python3
"""Restore and validate CTest's timing history from trusted workflow runs."""

from __future__ import annotations

import argparse
import io
import json
import os
from pathlib import Path
import urllib.error
import urllib.request
import zipfile

COST_FILE = "CTestCostData.txt"
ARTIFACT_PREFIX = "ctest-cost-data-"
TRUSTED_EVENTS = frozenset({"merge_group", "push"})


class ApiError(RuntimeError):
    """A GitHub API request failed."""


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


def _api(api_url: str, token: str, path: str, *, raw: bool = False):
    url = f"{api_url.rstrip('/')}/{path.lstrip('/')}"
    headers = {"Accept": "application/vnd.github+json", "Authorization": f"Bearer {token}"}
    try:
        if raw:
            # An artifact download answers with a redirect to signed storage.
            # Follow it by hand so the token is never sent to that host.
            opener = urllib.request.build_opener(_NoRedirect)
            try:
                with opener.open(urllib.request.Request(url, headers=headers), timeout=20) as response:
                    return response.read()
            except urllib.error.HTTPError as exc:
                location = exc.headers.get("Location") if exc.code in (301, 302, 303, 307, 308) else None
                if not location:
                    raise
            with urllib.request.urlopen(urllib.request.Request(location), timeout=60) as response:
                return response.read()
        with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=20) as response:
            return json.loads(response.read())
    except (urllib.error.HTTPError, urllib.error.URLError) as exc:
        raise ApiError(str(exc)) from exc


def _valid_cost_data(payload: bytes) -> bool:
    """Accept CTest's format: `<name> <runs> <cost>` rows, then `---` and failed names."""
    if not payload or b"\x00" in payload:
        return False
    try:
        lines = payload.decode("utf-8").splitlines()
    except UnicodeDecodeError:
        return False
    rows = []
    for line in lines:
        text = line.strip()
        if text == "---":
            break
        if text and not text.startswith("#"):
            rows.append(text)
    if not rows:
        return False
    for row in rows:
        fields = row.split()
        if len(fields) < 3:
            return False
        try:
            float(fields[-2])
            float(fields[-1])
        except ValueError:
            return False
    return True


def _trusted_runs(api_url: str, token: str, repository: str, event: str) -> list[dict]:
    if event == "merge_group":
        path = f"repos/{repository}/actions/runs?event=merge_group&status=completed&per_page=100"
    else:
        path = f"repos/{repository}/actions/runs?branch=main&event=push&status=completed&per_page=100"
    data = _api(api_url, token, path)
    return sorted(
        [run for run in data.get("workflow_runs", [])
         if run.get("name") == "Build and Test"
         and run.get("event") in TRUSTED_EVENTS
         and run.get("conclusion") == "success"],
        key=lambda run: (run.get("run_started_at") or run.get("created_at") or "", run.get("id", 0)),
        reverse=True,
    )


def restore(*, build_dir: Path, repository: str, event: str, target: str,
            token: str, api_url: str = "https://api.github.com") -> bool:
    """Restore the newest trusted cost file. Missing or bad data is ignored."""
    destination = build_dir / "Testing" / "Temporary" / COST_FILE
    destination.unlink(missing_ok=True)
    if event not in TRUSTED_EVENTS or not token:
        return False
    artifact_name = f"{ARTIFACT_PREFIX}{target}"
    for run in _trusted_runs(api_url, token, repository, event):
        try:
            listing = _api(api_url, token, f"repos/{repository}/actions/runs/{run['id']}/artifacts?per_page=100")
            artifacts = [item for item in listing.get("artifacts", [])
                         if item.get("name") == artifact_name and not item.get("expired")]
            if not artifacts:
                continue
            blob = _api(api_url, token, f"repos/{repository}/actions/artifacts/{artifacts[0]['id']}/zip", raw=True)
            with zipfile.ZipFile(io.BytesIO(blob)) as archive:
                members = [name for name in archive.namelist() if Path(name).name == COST_FILE]
                if len(members) != 1:
                    continue
                payload = archive.read(members[0])
            if not _valid_cost_data(payload):
                continue
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(payload)
            return True
        except (ApiError, KeyError, ValueError, zipfile.BadZipFile):
            continue
    return False


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--event", default=os.environ.get("GITHUB_EVENT_NAME", ""))
    parser.add_argument("--target", required=True)
    parser.add_argument("--token", default=os.environ.get("GITHUB_TOKEN", ""))
    parser.add_argument("--api-url", default=os.environ.get("GITHUB_API_URL", "https://api.github.com"))
    args = parser.parse_args()
    restored = restore(build_dir=args.build_dir, repository=args.repository, event=args.event,
                       target=args.target, token=args.token, api_url=args.api_url)
    print("ctest cost data: restored" if restored else "ctest cost data: default order")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
