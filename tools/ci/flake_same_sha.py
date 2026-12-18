#!/usr/bin/env python3
"""Same-SHA rerun evidence: the base's build identity, ours, and bounded reruns.

`flake_exoneration.py` excuses a failing test when other, unrelated pull
requests hit it too (OCCURS_ON_OTHER_CLS). That corroboration is rare in
practice, because a pull-request head runs the full suite only on admission.
The other proof Chromium uses for a flaky test is the same bytes, rerun,
passing. This module gathers the evidence such a proof needs, and decides
nothing by itself:

- `read_base_record` reads the base's identity from the base's own
  `build.yml` merge_group run: the newest `reuse-record-macos` artifact of its
  attempts, whose job.json must name that run, that commit, a usable identity
  and complete link maps (usable, nothing unrecorded or unreadable, every
  linked module hashed), and whose tests.jsonl records which tests passed in
  the `full` suite and from which executable;
- `our_identity` and `tree_identity` hash our build tree from disk with
  `reuse_record`, the code that wrote the base's record, so keys and digests
  line up; `tree_match` says whether every test executable and linked module
  our selection runs is the base's, byte for byte and closure for closure,
  and whether the selection names a test the base did not run;
  `run_tree_identity` does the hashing in a child process a budget can kill;
- `run_reruns` reruns tests alone with `--repeat until-pass:RERUN_LIMIT`
  inside one budget, with a private TMPDIR and an environment without the
  runner's command files, tokens or any $RUNNER_TEMP path (`rerun_env`). Every
  process a rerun starts is killed when it ends or the budget runs out,
  including one that left the process group (residual: a child orphaned
  between two 0.25 s polls, or a helper launchd or XPC starts). Their JUnit
  goes to the work directory.

A rerun writes wherever its test writes (`Testing/Temporary`, screenshots,
files under $RUNNER_TEMP), so a caller must run it only after every step that
uploads or records what the job produced.
"""
from __future__ import annotations

import io
import json
import os
import signal
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
import zipfile
from dataclasses import dataclass
from pathlib import Path

import base_poison_detector as bpd

RERUN_LIMIT = 5
RECORD_ARTIFACT = "reuse-record-macos"
WORKFLOW_PATH = ".github/workflows/build.yml"
FULL_SUITE = "full"
HEX_DIGEST_LENGTH = 64


def _valid_digest(value: object) -> bool:
    """Whether *value* is one of the SHA-256 digests in a reuse record."""
    return (isinstance(value, str) and len(value) == HEX_DIGEST_LENGTH
            and all(c in "0123456789abcdef" for c in value))


# --------------------------------------------------------------------------
# The base's identity, from its own build.
# --------------------------------------------------------------------------


@dataclass(frozen=True)
class BaseRecord:
    run_id: str
    sha: str
    executables: dict
    passed: dict  # test name -> executable key, for tests the full suite passed
    reason: str = ""
    ran: frozenset = frozenset()  # every test the base's full suite reported

    @property
    def read(self) -> bool:
        return not self.reason


def record_artifact_name(attempt: int) -> str:
    return RECORD_ARTIFACT if attempt <= 1 else f"{RECORD_ARTIFACT}-attempt-{attempt}"


def parse_record(run_id: str, sha: str, members: dict[str, bytes]) -> BaseRecord:
    """A reuse record's identity, checked to be the named run's record for `sha`."""
    def unread(why: str) -> BaseRecord:
        return BaseRecord(run_id, sha, {}, {}, why)
    try:
        job = json.loads(members["job.json"])
        identity = json.loads(members["identity.json"])
        rows = [json.loads(line) for line in members["tests.jsonl"].decode("utf-8").splitlines() if line.strip()]
    except (KeyError, ValueError, UnicodeDecodeError) as exc:
        return unread(f"the base's reuse record is unreadable ({exc.__class__.__name__})")
    if not isinstance(job, dict) or not isinstance(identity, dict) or not all(isinstance(r, dict) for r in rows):
        return unread("the base's reuse record has an unexpected shape")
    if str(job.get("run_id")) != str(run_id) or job.get("merge_sha") != sha or job.get("event") != "merge_group":
        return unread("the base's reuse record names another run, commit or event")
    ident_meta = job.get("identity") if isinstance(job.get("identity"), dict) else {}
    if not ident_meta.get("usable"):
        return unread("the base's reuse record has no usable executable identity")
    # Without link members the record names no module, and a plugin a test
    # opens would go uncompared: every module the build linked must be hashed.
    links = job.get("link_members") if isinstance(job.get("link_members"), dict) else {}
    if links.get("usable") is not True or links.get("unrecorded") != 0 or links.get("unreadable") != 0:
        return unread("the base's link maps are not complete (unusable, or links unrecorded or unreadable)")
    if not links.get("modules") or ident_meta.get("modules") != links.get("modules"):
        return unread("the base's reuse record does not hash every linked module")
    executables = identity.get("executables")
    if not isinstance(executables, dict) or not all(isinstance(v, dict) for v in executables.values()):
        return unread("the base's reuse record has an unexpected identity shape")
    module_count = ident_meta.get("modules")
    if isinstance(module_count, bool) or not isinstance(module_count, int) or module_count < 0:
        return unread("the base's reuse record has an invalid module count")
    module_entries = [entry for entry in executables.values() if entry.get("kind") == "module"]
    if len(module_entries) != module_count:
        return unread("the base's identity module count does not match its module entries")
    for key, entry in executables.items():
        if not isinstance(key, str) or not key or not _valid_digest(entry.get("sha256")):
            return unread("the base's identity has an invalid executable digest")
        if not _valid_digest(entry.get("closure_digest")):
            return unread("the base's identity has an invalid closure digest")
    full = [r for r in rows if r.get("suite") == FULL_SUITE]
    seen: set[str] = set()
    for row in full:
        test_id = row.get("test_id")
        outcome = row.get("outcome")
        executable = row.get("executable")
        if not isinstance(test_id, str) or not test_id or test_id in seen:
            return unread("the base's reuse record has a test row with an unexpected shape")
        seen.add(test_id)
        if outcome not in {"pass", "fail", "timeout", "skipped", "notrun"}:
            return unread("the base's reuse record has a test row with an unexpected shape")
        if executable is not None and (not isinstance(executable, str) or not executable):
            return unread("the base's reuse record has a test row with an unexpected shape")
        if outcome == "pass" and (not isinstance(executable, str) or executable not in executables):
            return unread("the base's reuse record has a passing test without a recorded executable")
    passed = {r["test_id"]: r["executable"] for r in full if r["outcome"] == "pass"}
    return BaseRecord(run_id, sha, executables, passed, ran=frozenset(r["test_id"] for r in full))


def read_base_record(repo: str, run_id: str | None, sha: str, gh=None, gh_bytes=None) -> BaseRecord:
    """The reuse record the base's own gate run wrote, for its latest attempt."""
    gh = gh or bpd.gh
    gh_bytes = gh_bytes or bpd.gh_bytes
    if not run_id or not sha:
        return BaseRecord(str(run_id), sha, {}, {}, "no base gate run to compare with")
    raw = gh(f"repos/{repo}/actions/runs/{run_id}", "[.head_sha,.event,.path,.run_attempt]|@tsv")
    parts = (raw or "").split("\t")
    if len(parts) != 4:
        return BaseRecord(run_id, sha, {}, {}, "the base's gate run could not be read")
    head, event, path, attempt = (p.strip() for p in parts)
    if head != sha or event != "merge_group" or path.split("@", 1)[0] != WORKFLOW_PATH:
        return BaseRecord(run_id, sha, {}, {}, f"run {run_id} is not build.yml's merge_group run for {sha[:12]}")
    # The macos job's newest attempt: "re-run failed jobs" can leave it on an
    # earlier attempt than the run's.
    latest = int(attempt) if attempt.isdigit() else 1
    listing = gh(f"repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100",
                 f'.artifacts[]|select((.name|startswith("{RECORD_ARTIFACT}")) and (.expired|not))'
                 '|[(.id|tostring), .name]|@tsv')
    found = {}
    for line in (listing or "").splitlines():
        aid, _, aname = line.partition("\t")
        for n in range(1, latest + 1):
            if aname.strip() == record_artifact_name(n) and aid.strip().isdigit():
                found[n] = aid.strip()
    if not found:
        return BaseRecord(run_id, sha, {}, {}, f"the base's gate run has no {RECORD_ARTIFACT} artifact")
    name = record_artifact_name(max(found))
    art = found[max(found)]
    blob = gh_bytes(f"repos/{repo}/actions/artifacts/{art.strip()}/zip")
    if not blob:
        return BaseRecord(run_id, sha, {}, {}, f"the base's {name} artifact could not be downloaded")
    try:
        with zipfile.ZipFile(io.BytesIO(blob)) as archive:
            members = {m: archive.read(m) for m in ("job.json", "identity.json", "tests.jsonl")
                       if m in archive.namelist()}
    except zipfile.BadZipFile:
        return BaseRecord(run_id, sha, {}, {}, f"the base's {name} artifact is not a zip")
    return parse_record(run_id, sha, members)


# --------------------------------------------------------------------------
# Our identity, hashed from disk.
# --------------------------------------------------------------------------


def our_identity(build_dir: Path, source_root: Path, test: dict) -> dict:
    """The test's executable entry, computed by the code that wrote the base's record.

    {"key", "sha256", "closure_digest", "args": {key: sha256 | None}} or {"error"}.
    """
    import reuse_record as rr
    import protected_merge_receipt as pmr

    doc, by_test = rr.executable_identity(build_dir, source_root, [test], {})
    key = by_test.get(test.get("name") or "")
    entry = (doc.get("executables") or {}).get(key or "") or {}
    if not key or not key.startswith("<build>/") or not entry.get("sha256"):
        return {"error": f"executable is not a build-tree file ({key or 'unresolved'})"}
    real_build = os.path.realpath(build_dir)
    real_src = os.path.realpath(source_root)
    props = {p.get("name"): p.get("value") for p in test.get("properties") or [] if isinstance(p, dict)}
    cwd = str(props.get("WORKING_DIRECTORY") or "")
    base_dir = Path(cwd) if cwd else build_dir
    args: dict[str, str | None] = {}
    sources: set[str] = set()
    for token in referenced_tokens(test):
        for candidate in [token] + token.split("=", 1)[1:]:
            if not candidate:
                continue
            path = Path(candidate) if os.path.isabs(candidate) else base_dir / candidate
            real = os.path.realpath(path)
            if not os.path.exists(real):
                continue
            if real == real_build or real.startswith(real_build + os.sep):
                akey = "<build>" + real[len(real_build):]
                # A directory (a bundle, a fixture tree) has no recorded
                # identity on the base's side, so it can never be shown equal.
                args[akey] = pmr._sha256_file(Path(real)) if os.path.isfile(real) else None
            elif real.startswith(real_src + os.sep):
                sources.add(real[len(real_src) + 1:])
    # A working directory in the checkout means relative reads from it.
    real_cwd = os.path.realpath(cwd) if cwd else ""
    if real_cwd.startswith(real_src + os.sep) and not real_cwd.startswith(real_build + os.sep):
        sources.add(real_cwd[len(real_src) + 1:])
    return {"key": key, "sha256": entry["sha256"], "closure_digest": entry.get("closure_digest"), "args": args,
            "source_refs": sorted(sources)}


def referenced_tokens(test: dict) -> list[str]:
    """Every string the test's registration hands it that can name a path: its
    arguments and the values in ENVIRONMENT and REQUIRED_FILES."""
    out = [t for t in (test.get("command") or [])[1:] if isinstance(t, str)]
    for prop in test.get("properties") or []:
        if not isinstance(prop, dict):
            continue
        value = prop.get("value")
        values = value if isinstance(value, list) else [value]
        if prop.get("name") in ("ENVIRONMENT", "ENVIRONMENT_MODIFICATION", "REQUIRED_FILES"):
            for v in values:
                if isinstance(v, str):
                    out += [x for x in v.replace(":", ";").split(";") if x]
    return out


def tree_identity(build_dir: Path, source_root: Path, selected: dict, modules: list[str]) -> dict:
    """Every selected test's executable entry plus the named modules, hashed from
    disk by the code that writes a reuse record's identity.json."""
    import reuse_record as rr

    doc, by_test = rr.executable_identity(build_dir, source_root, list(selected.get("tests") or []), {})
    rr.add_modules(doc, modules, build_dir, source_root)
    return {"executables": doc["executables"], "by_test": by_test}


def tree_match(ours: dict, base: BaseRecord, selected_names: set[str]) -> str:
    """Empty when the build tree our selection runs is the base's, byte for byte.

    Bytes only: it compares against every test the base RAN, because a test
    the base never ran has no identity to compare. Whether a test PASSED in
    the base is `BaseRecord.passed`, which the proof checks per failing test."""
    new_tests = sorted(selected_names - base.ran)
    if new_tests:
        return f"the group runs {len(new_tests)} test(s) the base did not, e.g. {new_tests[0]}"
    if ours.get("error"):
        return f"our tree identity is unreadable: {ours['error']}"
    mine = ours.get("executables")
    by_test = ours.get("by_test")
    if not isinstance(mine, dict) or not isinstance(by_test, dict):
        return "our tree identity is missing executable mappings"
    for test_name in sorted(selected_names):
        key = by_test.get(test_name)
        entry = mine.get(key) if isinstance(key, str) else None
        if not isinstance(key, str) or not key.startswith("<build>/") or not isinstance(entry, dict):
            return f"{test_name} has no hashed build executable"
        if not _valid_digest(entry.get("sha256")):
            return f"{test_name}'s executable could not be hashed"
    for key, entry in sorted(mine.items()):
        if not key.startswith("<build>/"):
            return f"non-build executable cannot be compared ({key})"
        theirs = base.executables.get(key)
        if theirs is None:
            return f"{key} is not in the base's build"
        if not isinstance(entry, dict) or not _valid_digest(entry.get("sha256")):
            return f"{key} could not be hashed"
        if not isinstance(theirs, dict) or not _valid_digest(theirs.get("sha256")):
            return f"{key} has no valid base identity"
        if entry.get("sha256") != theirs.get("sha256"):
            return f"{key} differs from the base's"
        if (not _valid_digest(entry.get("closure_digest"))
                or not _valid_digest(theirs.get("closure_digest"))
                or entry.get("closure_digest") != theirs.get("closure_digest")):
            return f"{key}'s runtime closure differs from the base's"
    for key, theirs in sorted(base.executables.items()):
        if theirs.get("kind") == "module" and key not in mine:
            return f"module {key} could not be compared"
    return ""


def run_tree_identity(build_dir: Path, source_root: Path, selected_json: Path, modules: list[str],
                      workdir: Path, budget: float) -> dict | None:
    """tree_identity in a child process the budget can kill; None when it ran out."""
    out = workdir / "same-sha-tree.json"
    mods = workdir / "same-sha-modules.json"
    mods.write_text(json.dumps(modules), encoding="utf-8")
    if out.exists():
        out.unlink()
    cmd = [sys.executable, str(Path(__file__).resolve()), "tree-identity", "--build-dir", str(build_dir),
           "--source-root", str(source_root), "--selected-json", str(selected_json),
           "--modules-json", str(mods), "--out", str(out)]
    if _bounded(cmd, budget) is None:
        return None
    try:
        return json.loads(out.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"executables": {}, "error": "tree identity unreadable"}


def process_table() -> dict[int, tuple[int, str]]:
    """pid -> (ppid, start time) for every process, from ps."""
    try:
        listing = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,lstart="], capture_output=True, text=True,
                                 errors="replace", timeout=30, encoding="utf-8").stdout
    except (OSError, subprocess.TimeoutExpired):
        return {}
    out = {}
    for line in listing.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[0].isdigit() and parts[1].isdigit():
            out[int(parts[0])] = (int(parts[1]), parts[2].strip())
    return out


def descendants(root: int, table: dict[int, tuple[int, str]]) -> dict[int, str]:
    """Every process below root in the parent chain: pid -> start time."""
    children: dict[int, list[int]] = {}
    for pid, (ppid, _) in table.items():
        children.setdefault(ppid, []).append(pid)
    out, queue = {}, [root]
    while queue:
        for pid in children.get(queue.pop(), []):
            if pid not in out and pid != root:
                out[pid] = table[pid][1]
                queue.append(pid)
    return out


def _bounded(cmd: list[str], budget: float, poll: float = 0.25, env: dict[str, str] | None = None) -> int | None:
    """Run cmd in its own process group; past the budget return None. Either
    way, every process it left behind is killed: its group, and every
    descendant seen while it ran, including one that left the group with
    setsid (matched by pid and start time, so a reused pid is never hit).
    Residual: a descendant that detaches and is orphaned between two polls."""
    if budget <= 0:
        return None
    proc = subprocess.Popen(cmd, start_new_session=True, env=env)
    seen: dict[int, str] = {}
    deadline = time.monotonic() + budget
    rc = None
    while True:
        seen.update(descendants(proc.pid, process_table()))
        try:
            rc = proc.wait(timeout=max(min(poll, deadline - time.monotonic()), 0.001))
            break
        except subprocess.TimeoutExpired:
            if time.monotonic() >= deadline:
                break
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    proc.wait()
    table = process_table()
    for pid, started in seen.items():
        if table.get(pid, (0, ""))[1] == started:
            try:
                os.kill(pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
    return rc


# --------------------------------------------------------------------------
# Reruns.
# --------------------------------------------------------------------------


def junit_outcomes(path: Path) -> dict[str, str]:
    out = {}
    for case in ET.parse(path).getroot().iter("testcase"):
        name = case.get("name")
        if name:
            out[name] = "pass" if case.get("status") == "run" and not any(
                x.tag in ("failure", "error") for x in case) else (case.get("status") or "unknown")
    return out


# Files the runner or a later step reads after this one: a rerun must not
# reach them through its environment.
RUNNER_FILE_VARS = ("GITHUB_ENV", "GITHUB_OUTPUT", "GITHUB_PATH", "GITHUB_STATE", "GITHUB_STEP_SUMMARY")
# Credential-shaped variable names: the runner's own (ACTIONS_RUNTIME_TOKEN,
# ACTIONS_ID_TOKEN_REQUEST_*) and any secret a workflow maps into the step.
SECRET_NAME_PARTS = ("TOKEN", "SECRET", "PASSWORD", "PASSWD", "CREDENTIAL", "PRIVATE_KEY", "API_KEY")
SECRET_NAME_PREFIXES = ("ACTIONS_",)


def is_secret_name(key: str) -> bool:
    upper = key.upper()
    return upper.startswith(SECRET_NAME_PREFIXES) or any(p in upper for p in SECRET_NAME_PARTS)


def rerun_env(environ: dict[str, str], workdir: Path) -> dict[str, str]:
    """The reruns' environment: a private temp directory, no RUNNER_TEMP, no
    credential-shaped variable (any name with TOKEN, SECRET, PASSWORD,
    CREDENTIAL, PRIVATE_KEY or API_KEY, and every ACTIONS_* variable), and no
    variable that names a file the runner or a later step reads (the runner's
    command files, any path under RUNNER_TEMP in either its given or its
    resolved spelling, PULP_A2T_HEADROOM_OUT)."""
    temp = environ.get("RUNNER_TEMP") or ""
    spellings = {os.path.normpath(temp), os.path.realpath(temp)} if temp else set()
    private = workdir / "same-sha-tmp"
    private.mkdir(parents=True, exist_ok=True)
    out = {}
    for key, value in environ.items():
        if key in RUNNER_FILE_VARS or key == "PULP_A2T_HEADROOM_OUT" or is_secret_name(key):
            continue
        if key == "RUNNER_TEMP" or any(t in value for t in spellings):
            continue
        out[key] = value
    for key in ("TMPDIR", "TMP", "TEMP"):
        out[key] = str(private)
    return out


def run_reruns(names: list[str], build_dir: Path, workdir: Path, budget: float) -> dict[str, str] | None:
    """Rerun only `names`, each up to RERUN_LIMIT times until it passes. name ->
    outcome; None when the budget ran out (the whole process group is killed)."""
    listing = workdir / "same-sha.txt"
    listing.write_text("".join(n + "\n" for n in names), encoding="utf-8")
    report = workdir / "same-sha.junit.xml"
    if report.exists():
        report.unlink()
    cmd = ["ctest", "--test-dir", str(build_dir), "--output-on-failure", "--repeat", f"until-pass:{RERUN_LIMIT}",
           "-C", "Release", "-j1", "--timeout", "120", "--tests-from-file", str(listing),
           "--output-junit", str(report)]
    print(f"flake-exoneration: rerunning {len(names)} failing test(s) up to {RERUN_LIMIT} times "
          f"(same-SHA proof, budget {int(budget)} s)", flush=True)
    if _bounded(cmd, budget, env=rerun_env(dict(os.environ), workdir)) is None:
        return None
    try:
        return junit_outcomes(report)
    except (OSError, ET.ParseError):
        return {}


def main(argv: list[str]) -> int:
    """`tree-identity`: the child process run_tree_identity bounds."""
    import argparse
    ap = argparse.ArgumentParser(description="same-SHA proof helpers")
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("tree-identity")
    t.add_argument("--build-dir", required=True)
    t.add_argument("--source-root", required=True)
    t.add_argument("--selected-json", required=True)
    t.add_argument("--modules-json", required=True)
    t.add_argument("--out", required=True)
    a = ap.parse_args(argv[1:])
    try:
        selected = json.loads(Path(a.selected_json).read_text(encoding="utf-8"))
        modules = json.loads(Path(a.modules_json).read_text(encoding="utf-8"))
        doc = tree_identity(Path(a.build_dir), Path(a.source_root), selected, modules)
    except Exception as exc:  # noqa: BLE001 - reported as a refusal reason
        doc = {"executables": {}, "error": f"tree identity failed: {exc!r}"}
    Path(a.out).write_text(json.dumps(doc, sort_keys=True), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    sys.exit(main(sys.argv))
