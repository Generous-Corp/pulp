#!/usr/bin/env python3
"""Binary-identity facts for the reuse replay: what a merge-group test's
verdict depends on, read off the job's own reuse record.

`reuse_policy_replay.py identities` writes one `identity` object onto each
merge-group test row of a corpus; the `binary-identity-manifest` policy
compares those objects across groups and knows nothing about Pulp. A
component is a digest, or None when it cannot be established, and None
always runs the test:

  exe           sha256 of the executable bytes the job ran (identity.json).
  products      the bytes of everything the executable runs or loads at run
                time: its codemodel spawn closure (EXECUTABLE and
                MODULE_LIBRARY targets reached through `dependencies`) plus
                the `runtime_targets` its script-input manifest declares.
                None when the manifest says it spawns something undeclared,
                when the walk reaches a UTILITY target (its product, a cargo
                binary say, has no recorded bytes), when any product has
                no recorded sha256, or when the executable is a known
                undeclared reader: the read audit caught it opening checkout
                files its manifest does not declare, so its real inputs are
                unknown (UNDECLARED_READ_EXECUTABLES, plus every executable
                with findings in a read-audit report given to `identities`).
  data          the blob ids of every checkout path its manifest declares it
                reads, at the group's own tree; a constant for a scanned
                executable that reads nothing; None for whole-checkout,
                undeclared or unknown reads, or an unreadable tree.
  registration  the ctest command and properties the job registered.
  env_bound     True when the verdict depends on the machine rather than the
                bytes: a RESOURCE_LOCK, an environment label
                (executable_keys.ENVIRONMENT_LABELS), or an executable that
                drives the window server (ENV_BOUND_EXECUTABLES). None when
                the registration is unknown.
"""
from __future__ import annotations

import concurrent.futures
import fnmatch
import hashlib
import json
import os
import subprocess
import sys
import urllib.error
from pathlib import Path
from typing import Any, Iterable

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "ci"))
from executable_keys import data_paths, data_status, environment_bound, spawn_scan_of, spawn_status  # noqa: E402
from spawn_closure import BUILD_TOKEN, SpawnIndex  # noqa: E402

SCHEMA = "pulp-reuse-identity/v1"
# Test executables whose verdicts depend on the window server, key focus and
# event delivery of the machine that runs them, whatever their bytes. Their
# registrations carry no lock or label that says so.
ENV_BOUND_EXECUTABLES = ("pulp-test-platform-*", "pulp-test-group-native-platform")
NO_DATA = "reads-nothing"
# Test executables the nightly read audit caught opening, listing or probing
# checkout files they do not declare. Their inputs are not fully known, so
# their products are unknown and they always run. A name leaves this list once
# its declarations land and the audit reports it clean.
UNDECLARED_READ_EXECUTABLES = frozenset({
    "pulp-test-browser-capture-import",
    "pulp-test-cli-create-shellout",
    "pulp-test-cli-graph-code-parity",
    "pulp-test-cli-import-emit",
    "pulp-test-group-script-format",
    "pulp-test-import-design-tool",
    "pulp-wgsl-validate",
})
READ_AUDIT_SCHEMA = "pulp-read-audit/v1"


def digest(value: Any) -> str:
    body = json.dumps(value, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(body).hexdigest()[:32]


def _rel(artifact: str) -> str:
    return artifact[len(BUILD_TOKEN):] if artifact.startswith(BUILD_TOKEN) else artifact


def _as_list(value: Any) -> list:
    if value is None:
        return []
    return list(value) if isinstance(value, (list, tuple)) else [value]


def registration_digest(row: dict | None) -> str | None:
    if row is None:
        return None
    return digest({"command": row.get("command") or [], "properties": row.get("properties") or {}})


def env_bound(executable: str, row: dict | None) -> bool | None:
    if row is None:
        return None
    props = row.get("properties") or {}
    mapped = {"labels": _as_list(props.get("LABELS")), "resource_locks": _as_list(props.get("RESOURCE_LOCK"))}
    name = os.path.basename(executable)
    return environment_bound(mapped) or any(fnmatch.fnmatchcase(name, p) for p in ENV_BOUND_EXECUTABLES)


class Products:
    """Run-time products of each executable over one recorded codemodel."""

    def __init__(self, targets: dict[str, dict]) -> None:
        self.targets = targets
        self.spawns = SpawnIndex(targets)
        self.by_artifact = {_rel(a): name for name, t in targets.items() for a in t.get("artifacts") or []}

    def reaches_utility(self, executable: str) -> bool:
        start = self.by_artifact.get(executable)
        seen, stack = {start}, [start] if start else []
        while stack:
            for dep in self.targets.get(stack.pop(), {}).get("dependencies") or []:
                target = self.targets.get(dep)
                if dep in seen or target is None or target.get("type") not in ("EXECUTABLE", "MODULE_LIBRARY", "UTILITY"):
                    continue
                if target["type"] == "UTILITY":
                    return True
                seen.add(dep)
                stack.append(dep)
        return False

    def artifacts(self, executable: str, runtime_targets: Iterable[str]) -> set[str] | None:
        found = set(self.spawns.closure(executable))
        for name in runtime_targets:
            target = self.targets.get(name)
            if target is None or not target.get("artifacts"):
                return None
            found.update(_rel(a) for a in target["artifacts"])
        found.discard(executable)
        return found


def undeclared_readers(report: dict) -> set[str]:
    """Executables with at least one finding in a read_audit.py report."""
    if report.get("schema") != READ_AUDIT_SCHEMA:
        raise ValueError(f"not a {READ_AUDIT_SCHEMA} report: {report.get('schema')!r}")
    return {name for name, row in (report.get("executables") or {}).items() if row.get("findings")}


def products_digest(executable: str, products: Products | None, binaries: dict[str, str | None],
                    spawn_scan: dict | None, entry: dict | None,
                    undeclared: Iterable[str] = UNDECLARED_READ_EXECUTABLES) -> str | None:
    if os.path.basename(executable) in undeclared:
        return None
    if (products is None or executable not in products.by_artifact
            or spawn_status(executable, spawn_scan) != "clean" or products.reaches_utility(executable)):
        return None
    artifacts = products.artifacts(executable, (entry or {}).get("runtime_targets") or [])
    if artifacts is None:
        return None
    shas = {a: binaries.get(a) for a in artifacts}
    if any(v is None for v in shas.values()):
        return None
    return digest(sorted(shas.items()))


def data_digest(executable: str, data_scan: dict | None, blobs: dict[str, str] | None) -> str | None:
    state, inputs = data_status(executable, data_scan)
    if state == "none":
        return digest(NO_DATA)
    if state != "declared" or blobs is None:
        return None
    return digest([[p, blobs.get(p, "absent")] for p in sorted(data_paths(inputs, blobs))])


def test_identities(record: dict, registrations: dict[str, dict] | None, inputs_doc: dict | None,
                    blobs: dict[str, str] | None,
                    undeclared: Iterable[str] = UNDECLARED_READ_EXECUTABLES) -> dict[str, dict]:
    """test id -> identity for every test the record maps to an executable.
    `record` is reuse_replay_collect.Collector.reuse_record's shape."""
    executables = record.get("executables") or {}
    binaries = record.get("binaries") or {}
    targets = record.get("targets")
    products = Products(targets) if targets is not None else None
    spawn_scan = spawn_scan_of(inputs_doc, "spawns")
    data_scan = spawn_scan_of(inputs_doc, "data")
    entries = (inputs_doc or {}).get("executables") or {}
    undeclared = frozenset(undeclared)
    per_exe: dict[str, tuple] = {}
    out = {}
    for test_id, exe in executables.items():
        if exe not in per_exe:
            entry = entries.get(os.path.basename(exe))
            per_exe[exe] = (binaries.get(exe), products_digest(exe, products, binaries, spawn_scan, entry, undeclared),
                            data_digest(exe, data_scan, blobs))
        exe_sha, prod, data = per_exe[exe]
        row = (registrations or {}).get(test_id)
        out[test_id] = {"exe": exe_sha, "products": prod, "data": data,
                        "registration": registration_digest(row), "env_bound": env_bound(exe, row)}
    return out


def tree_blobs(collector, tree: str | None) -> dict[str, str] | None:
    """path -> blob id for `tree`: the local clone, then the API (a group that
    never landed is often missing locally); None when neither has all of it."""
    if not tree:
        return None
    res = subprocess.run(["git", "-C", str(collector.repo), "ls-tree", "-r", "-z", "--full-tree", tree],
                         capture_output=True)
    if res.returncode == 0:
        blobs = {}
        for item in res.stdout.decode("utf-8", "surrogateescape").split("\0"):
            if item:
                meta, path = item.split("\t", 1)
                blobs[path] = meta.split()[2]
        return blobs

    def fetch() -> dict | None:
        doc = collector.gh.json(f"repos/{collector.gh.repository}/git/trees/{tree}?recursive=1")
        if doc.get("truncated"):
            return None
        return {e["path"]: e["sha"] for e in doc.get("tree") or [] if e.get("type") == "blob"}
    try:
        return collector._cached(f"trees/{tree}.json.gz", fetch)
    except (urllib.error.URLError, RuntimeError, OSError, ValueError):
        return None


def annotate(corpus_dir: Path, repo: Path, gh, workers: int = 4,
             undeclared: Iterable[str] = UNDECLARED_READ_EXECUTABLES) -> dict:
    """Write `identity` onto every merge-group test row of the corpus whose
    job published a macOS reuse record; a group without one gets null.

    The control `registration_repeat_rate` is the share of tests whose
    registration digest equals the previous group's: near 0 means something
    per-run (a path, a time) leaks into it and nothing would ever match."""
    import reuse_policy_replay as rpr
    import reuse_replay_collect as rrc
    corpus = rpr.Corpus.load(corpus_dir)
    collector = rrc.Collector(gh, corpus_dir, repo, workers)
    groups = sorted((r for r in corpus.runs.values()
                     if r.get("run_kind") == "merge_group" and not rpr.validate_run(r)
                     and (corpus_dir / "tests" / f"{r['run_id']}.jsonl.gz").exists()),
                    key=lambda r: str(r.get("created_at")))
    components = ("exe", "products", "data", "registration")

    def one(run: dict) -> tuple[dict, dict[str, str] | None]:
        path = corpus_dir / "tests" / f"{run['run_id']}.jsonl.gz"
        rows = list(rpr.read_jsonl(path))
        record = collector.reuse_record(run["run_id"])
        ids = None
        if record.get("executables") is not None and record.get("binaries") is not None:
            ids = test_identities(record, collector.registration_rows(run["run_id"]),
                                  collector.script_inputs_at(run["checkout_sha"]),
                                  tree_blobs(collector, run.get("merge_tree")), undeclared)
        tally = {"rows": len(rows), "with_identity": 0, "keyed": 0, "env_bound": 0,
                 "unknown": {c: 0 for c in (*components, "env_bound")}}
        for row in rows:
            ident = None if ids is None else ids.get(row["test_id"])
            row["identity"] = ident
            if ident is None:
                continue
            tally["with_identity"] += 1
            tally["keyed"] += int(all(ident.get(c) is not None for c in components))
            tally["env_bound"] += int(ident.get("env_bound") is True)
            for c in tally["unknown"]:
                tally["unknown"][c] += int(ident.get(c) is None)
        rpr.write_jsonl(path, rows)
        regs = None if ids is None else {t: i["registration"] for t, i in ids.items() if i.get("registration")}
        return {"annotated": ids is not None, **tally}, regs

    undeclared = frozenset(undeclared)
    counts = {"schema": SCHEMA, "undeclared_readers": sorted(undeclared), "groups": len(groups), "groups_annotated": 0, "groups_without_record": 0,
              "test_rows": 0, "tests_with_identity": 0, "tests_keyed": 0, "tests_env_bound": 0,
              "unknown": {c: 0 for c in (*components, "env_bound")}}
    same = compared = 0
    prev: dict[str, str] | None = None
    with concurrent.futures.ThreadPoolExecutor(max(1, workers)) as pool:
        for tally, regs in pool.map(one, groups):
            counts["groups_annotated" if tally["annotated"] else "groups_without_record"] += 1
            counts["test_rows"] += tally["rows"]
            counts["tests_with_identity"] += tally["with_identity"]
            counts["tests_keyed"] += tally["keyed"]
            counts["tests_env_bound"] += tally["env_bound"]
            for c, n in tally["unknown"].items():
                counts["unknown"][c] += n
            if regs is None:
                continue
            if prev is not None:
                both = set(prev) & set(regs)
                compared += len(both)
                same += sum(1 for t in both if prev[t] == regs[t])
            prev = regs
    counts["registration_repeat_rate"] = same / compared if compared else None
    return counts
