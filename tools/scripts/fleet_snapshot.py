#!/usr/bin/env python3
"""Regenerate or verify the checked-in advertised-labels snapshot.

`tools/scripts/fleet_advertised_labels.json` is what `runner_topology_check.py
--mode=static` judges every lane against. tartci owns it: this script owns no
label rule and no host list. The source, in order:

  1. `--source-url URL`: tartci's published snapshot, fetched directly.
  2. `--tartci DIR` with `DIR/fleet/advertised-labels.json` present: the same
     published file in a checkout.
  3. `--tartci DIR` without it (a tartci that predates the published file):
     run `DIR/scripts/macos_fleet_lanes.py advertised-labels` over every
     `profiles/*-macos-fleet.toml`, discovered by glob.

    python3 tools/scripts/fleet_snapshot.py --tartci ../tartci --write
    python3 tools/scripts/fleet_snapshot.py --tartci ../tartci --check
    python3 tools/scripts/fleet_snapshot.py --source-url "$PUBLISHED_URL" --check

Adding or removing a machine is a new or deleted `profiles/*-macos-fleet.toml`
in tartci; nothing in Pulp names a host. `--check` compares registrations only
(provenance metadata is expected to move) and names every difference. It exits
1 only when a registration that Pulp's own jobs can use was removed or changed:
the static audit then counts supply that is gone. Added supply, and any change
to another repository's registration, cannot turn a lane's REACHABLE into a
false claim, so those are printed as a warning and exit 0. It exits 2 when
either side cannot be read. The hourly runner-topology workflow runs `--check`
against a fresh tartci clone so a stale snapshot surfaces as a tracked finding.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_SNAPSHOT = HERE / "fleet_advertised_labels.json"
PROFILE_GLOB = "profiles/*-macos-fleet.toml"
GENERATOR = "scripts/macos_fleet_lanes.py"
PUBLISHED = "fleet/advertised-labels.json"
PUBLISHED_URL = ("https://raw.githubusercontent.com/danielraffel/tartci/main/"
                 + PUBLISHED)
SCHEMA = "tartci.advertised-labels/v1"
# The static audit ignores registrations of any other repository.
REPO = "Generous-Corp/pulp"
REGENERATE = (f"python3 tools/scripts/fleet_snapshot.py --tartci <tartci checkout> --write "
              f"(source: tartci {PUBLISHED}, else python3 {GENERATOR} "
              f"advertised-labels {PROFILE_GLOB} --json)")


class Unreadable(Exception):
    """The tartci checkout or its generator could not produce a snapshot."""


def discover_profiles(tartci: Path) -> list[Path]:
    profiles = sorted(tartci.glob(PROFILE_GLOB))
    if not profiles:
        raise Unreadable(f"no {PROFILE_GLOB} under {tartci}")
    return profiles


def _validated(snapshot: object, origin: str) -> dict:
    if (not isinstance(snapshot, dict) or snapshot.get("schema") != SCHEMA
            or not isinstance(snapshot.get("registrations"), list)):
        raise Unreadable(f"{origin} is not a {SCHEMA} snapshot")
    snapshot.setdefault("generated_from", {})["regenerate"] = REGENERATE
    return snapshot


def fetch_published(url: str) -> dict:
    import urllib.request
    try:
        with urllib.request.urlopen(url, timeout=60) as response:  # noqa: S310
            data = json.loads(response.read().decode("utf-8"))
    except (OSError, ValueError) as exc:
        raise Unreadable(f"cannot fetch {url}: {exc}") from exc
    return _validated(data, url)


def load_source(tartci: Path | None, url: str | None) -> tuple[dict, str]:
    """(snapshot, human description of where it came from)."""
    if url:
        return fetch_published(url), url
    assert tartci is not None
    published = tartci / PUBLISHED
    if published.is_file():
        try:
            data = json.loads(published.read_text())
        except (OSError, json.JSONDecodeError) as exc:
            raise Unreadable(f"cannot read {published}: {exc}") from exc
        return _validated(data, str(published)), f"published {PUBLISHED}"
    return generate(tartci), f"generated from {PROFILE_GLOB}"


def generate(tartci: Path) -> dict:
    generator = tartci / GENERATOR
    if not generator.is_file():
        raise Unreadable(f"{generator} is missing; this tartci predates advertised-labels")
    profiles = discover_profiles(tartci)
    try:
        proc = subprocess.run(
            [sys.executable, str(generator), "advertised-labels",
             *[str(p) for p in profiles], "--json"],
            capture_output=True, text=True, cwd=tartci, timeout=120)
    except (OSError, subprocess.SubprocessError) as exc:
        raise Unreadable(f"generator failed to run: {exc}") from exc
    if proc.returncode != 0:
        raise Unreadable(f"generator exited {proc.returncode}: {proc.stderr.strip()[:400]}")
    try:
        snapshot = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise Unreadable(f"generator emitted unparseable JSON: {exc}") from exc
    return _validated(snapshot, "generator output")


def _key(reg: dict) -> tuple:
    return (reg.get("host_id"), reg.get("lane"), reg.get("class_label"))


def _name(key: tuple) -> str:
    return f"{key[0]}:{key[1]}" + (f"/{key[2]}" if key[2] else "")


def compare(current: dict, fresh: dict, repo: str) -> tuple[list[str], list[str]]:
    """(problems, notes): differences that make the snapshot wrong for `repo`, and all others."""
    have = {_key(r): r for r in current.get("registrations", [])}
    want = {_key(r): r for r in fresh.get("registrations", [])}
    problems: list[str] = []
    notes: list[str] = []

    def say(text: str, lost: list[dict]) -> None:
        (problems if any(r.get("repo") == repo for r in lost) else notes).append(text)

    old_hosts = {k[0] for k in have}
    new_hosts = {k[0] for k in want}
    for host in sorted(new_hosts - old_hosts, key=str):
        say(f"host added upstream: {host}", [])
    for host in sorted(old_hosts - new_hosts, key=str):
        say(f"host removed upstream: {host}", [r for k, r in have.items() if k[0] == host])
    for key in sorted(want.keys() - have.keys(), key=str):
        if key[0] in old_hosts:
            say(f"lane added upstream: {_name(key)}", [])
    for key in sorted(have.keys() - want.keys(), key=str):
        if key[0] in new_hosts:
            say(f"lane removed upstream: {_name(key)}", [have[key]])
    for key in sorted(have.keys() & want.keys(), key=str):
        if have[key] != want[key]:
            fields = sorted(f for f in set(have[key]) | set(want[key])
                            if have[key].get(f) != want[key].get(f))
            say(f"registration changed: {_name(key)} ({', '.join(fields)})", [have[key]])
    if not problems and not notes and current.get("registrations") != fresh.get("registrations"):
        say("registration order changed", [])
    return problems, notes


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write", action="store_true", help="regenerate the snapshot")
    mode.add_argument("--check", action="store_true",
                      help="exit 1 when the snapshot's registrations are stale")
    source = ap.add_mutually_exclusive_group(required=True)
    source.add_argument("--tartci", type=Path, help="a tartci checkout")
    source.add_argument("--source-url", nargs="?", const=PUBLISHED_URL,
                        help=f"fetch tartci's published snapshot (default {PUBLISHED_URL})")
    ap.add_argument("--snapshot", type=Path, default=DEFAULT_SNAPSHOT)
    args = ap.parse_args(argv)

    try:
        fresh, origin = load_source(args.tartci.resolve() if args.tartci else None,
                                    args.source_url)
    except Unreadable as exc:
        print(f"fleet-snapshot: UNREADABLE: {exc}", file=sys.stderr)
        return 2
    if args.write:
        args.snapshot.write_text(json.dumps(fresh, indent=2) + "\n")
        hosts = sorted({r["host_id"] for r in fresh["registrations"]})
        print(f"fleet-snapshot: wrote {len(fresh['registrations'])} registration(s) "
              f"across {len(hosts)} host(s) ({origin}): {', '.join(hosts)}")
        return 0
    try:
        current = json.loads(args.snapshot.read_text())
    except (OSError, json.JSONDecodeError) as exc:
        print(f"fleet-snapshot: UNREADABLE: {args.snapshot}: {exc}", file=sys.stderr)
        return 2
    # Rows that share a key hide each other in compare(), so a lost Pulp row could read as a new order.
    for name, side in ((str(args.snapshot), current), (origin, fresh)):
        keys = [_key(r) for r in side.get("registrations", [])]
        twice = sorted({_name(k) for k in keys if keys.count(k) > 1})
        if twice:
            print(f"fleet-snapshot: UNREADABLE: {name} registers more than once: "
                  + ", ".join(twice), file=sys.stderr)
            return 2
    # Without this, a wrong REPO would turn every removal into a warning.
    if not any(r.get("repo") == REPO for r in current.get("registrations", [])):
        print(f"fleet-snapshot: UNREADABLE: {args.snapshot} has no registration for {REPO}",
              file=sys.stderr)
        return 2
    problems, notes = compare(current, fresh, REPO)
    commit = (fresh.get("generated_from") or {}).get("commit") or "unknown"
    if problems or notes:
        print(f"fleet-snapshot: {'STALE' if problems else 'WARNING: behind'} "
              f"against tartci {commit} ({origin}):")
        for line in problems:
            print(f"  {line}")
        for line in notes:
            print(f"  (no Pulp lane loses supply) {line}")
        print("Regenerate: " + REGENERATE)
        return 1 if problems else 0
    print(f"fleet-snapshot: OK — registrations match tartci {commit} ({origin})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
