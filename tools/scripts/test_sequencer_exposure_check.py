#!/usr/bin/env python3
"""Calibrated positive and negative controls for sequencer_exposure_check."""

from __future__ import annotations

import copy
import io
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from contextlib import contextmanager, redirect_stderr, redirect_stdout
from unittest import TestCase, mock
from pathlib import Path

from sequencer_exposure_check import (
    LEDGER_HEADER_PATH,
    LEDGER_PATH,
    LEDGER_ROWS_DIR,
    LEDGER_TOMBSTONES_DIR,
    SHARED_REGISTRY_PATHS,
    _ancestry_problem,
    _declared_owners,
    _exclusively_owned_paths,
    _load_base_transition,
    _load_base_transition_with_receipt,
    _load_sequencer_trailers,
    _read_ledger_at_anchor,
    _mechanical_version_paths,
    _mechanical_workflow_paths,
    _semantic_added_paths,
    assemble_ledger,
    config_doc_targets,
    is_ledger_path,
    is_sequencer_owned_path,
    load_ledger_from_worktree,
    resolve_git_comparison,
    validate_document,
    validate_dependency_references,
    validate_git_provenance,
    validate_release_evidence,
    validate_schema_contract,
    validate_tombstone_provenance,
    validate_transition,
    sequencer_paths_after_dependabot_exemption,
    _configured_provenance_timeout,
)
import sequencer_exposure_check
import gate_common


SHA_A = "1" * 40
SHA_B = "2" * 40

_CHECK_TALLY = {"clean": 0, "calibrated": 0}


def _tallied(checker):
    """Count every check this selftest runs, so its summary is a measurement.

    A hand-written tally in the closing line goes stale the first time somebody
    adds a control, and nothing in the suite can notice: the number is prose.
    Counting the real calls makes the summary as falsifiable as the controls it
    describes.
    """

    def tallied(*args, **kwargs):
        errors = checker(*args, **kwargs)
        _CHECK_TALLY["calibrated" if errors else "clean"] += 1
        return errors

    return tallied


validate_document = _tallied(validate_document)
validate_git_provenance = _tallied(validate_git_provenance)
validate_release_evidence = _tallied(validate_release_evidence)
validate_schema_contract = _tallied(validate_schema_contract)
validate_tombstone_provenance = _tallied(validate_tombstone_provenance)
validate_transition = _tallied(validate_transition)


def write(root: Path, path: str, text: str) -> None:
    destination = root / path
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(text, encoding="utf-8")


def evidence(kind: str, path: str, *needles: str) -> dict:
    return {"kind": kind, "path": path, "needles": list(needles)}


def row_evidence(path: str, *needles: str) -> dict:
    return {"path": path, "needles": list(needles)}


def authority(admission: str, *, profile: str | None = None,
              bounds: dict | None = None, codes: list[str] | None = None) -> dict:
    return {
        "admission": admission,
        "writer_profile": profile,
        "bounds": bounds,
        "refusal_codes": codes or [],
    }


EDITOR_BOUNDS = {
    "max_transaction_retained_bytes": 16 * 1024 * 1024,
    "max_session_retained_bytes": 256 * 1024 * 1024,
}


def surface(disposition: str, rationale: str, items: list[dict] | None = None,
            *, owner: str | None = None, dependencies: list[str] | None = None,
            admits: dict | None = None) -> dict:
    result = {
        "disposition": disposition,
        "rationale": rationale,
        "dependencies": dependencies or [],
        "evidence": items or [],
    }
    if owner is not None:
        result["owner"] = owner
    if disposition == "exposed":
        result["authority"] = admits or authority("read_only")
    elif admits is not None:
        result["authority"] = admits
    return result


def fixture(root: Path, accepted_head: str, merge_sha: str) -> dict:
    files = {
        "docs/release.txt": "protected merge evidence",
        "core/timeline/schema/timeline_cli_verbs.json": "timeline.open definition",
        "tools/cli/cmd_seq.cpp": "int cmd_seq timeline.open handler",
        "core/timeline/schema/timeline_mcp_tools.json": "pulp_timeline_project_open definition",
        "tools/mcp/mcp_timeline_tools.cpp": (
            "handle_timeline_project_open ToolBinding pulp_timeline_project_open"
        ),
        "inspect/include/pulp/inspect/capability_definitions.inc": (
            "PULP_INSPECT_CAPABILITY SequencerControl dev.pulp.sequencer/control@1"
        ),
        "inspect/src/control_manifest.cpp": (
            "kControlOperations sequencer.control ControlOperationDescriptor"
        ),
        "inspect/src/control_installed_host.cpp": (
            "executor binding slot.install sequencer.control"
        ),
        "inspect/src/capabilities.cpp": "profile policy SequencerControl develop",
        "tools/cli/cmd_control.cpp": "sequencer.control CLI projection",
        "tools/mcp/mcp_control_tools.cpp": "sequencer.control MCP projection",
        "test/test_control.cpp": "sequencer.control executor acceptance test",
        # The checker reads the authority vocabulary out of this pair rather than
        # carrying its own copy, so the fixture must ship a readable one.
        "tools/timeline/include/pulp/tools/timeline/writer_profile.hpp": (
            "inline constexpr std::size_t kProposalMaxTransactionRetainedBytes = 1024ull * 1024ull;\n"
            "inline constexpr std::size_t kProposalMaxSessionRetainedBytes = 32ull * 1024ull * 1024ull;\n"
            "inline constexpr std::size_t kEditorMaxTransactionRetainedBytes = 16ull * 1024ull * 1024ull;\n"
            "inline constexpr std::size_t kEditorMaxSessionRetainedBytes = 256ull * 1024ull * 1024ull;\n"
        ),
        "tools/timeline/src/writer_profile.cpp": (
            "WriterProfile writer_profile_by_name(std::string_view name) {\n"
            "  if (name == \"proposal\") { return proposal_writer_profile(); }\n"
            "  if (name == \"editor\") { return editor_writer_profile(); }\n"
            "  if (name == \"trusted\") { return trusted_writer_profile(); }\n"
            "  return {};\n"
            "}\n"
            "\n"
            "const char* conflict_code_name(ConflictCode code) {\n"
            "  switch (code) {\n"
            "    case ConflictCode::CapabilityDenied: return \"capability_denied\";\n"
            "    case ConflictCode::WriterQuotaExhausted: return \"writer_quota_exhausted\";\n"
            "    case ConflictCode::StaleRevision: return \"stale_revision\";\n"
            "  }\n"
            "  return \"capability_denied\";\n"
            "}\n"
        ),
    }
    for path, text in files.items():
        write(root, path, text)

    na = lambda why: surface("not_applicable", why)  # noqa: E731
    return {
        "schema_version": 2,
        "ledger_id": "dev.pulp.sequencer-exposure@2",
        "audit": {
            "status": "complete",
            "scope": "Calibrated checker fixture.",
            "owner": "checker-selftest",
            "dependencies": [],
            "gaps": [],
        },
        "rows": [
            {
                "id": "SEQ-OFFLINE",
                "title": "Offline Timeline operations",
                "delivery_state": "released",
                "claim_id": "fixture-offline-claim",
                "owned_paths": ["tools/cli/cmd_seq.cpp", "tools/mcp/mcp_timeline_tools.cpp"],
                "classification": "offline_cli_mcp",
                "release": {
                    "pr": 101,
                    "accepted_head": accepted_head,
                    "merge_sha": merge_sha,
                    "integration_mode": "merge",
                },
                "evidence": [row_evidence("docs/release.txt", "protected merge")],
                "surfaces": {
                    "installed_sdk": na("Tool integration, not a new installed SDK surface."),
                    "offline_timeline_cli": surface("exposed", "Real CLI definition and handler.", [
                        evidence("cli_definition", "core/timeline/schema/timeline_cli_verbs.json", "timeline.open"),
                        evidence("cli_handler", "tools/cli/cmd_seq.cpp", "cmd_seq", "timeline.open"),
                    ], admits=authority(
                        "registered_writer", profile="editor", bounds=dict(EDITOR_BOUNDS),
                        codes=["capability_denied", "writer_quota_exhausted", "stale_revision"],
                    )),
                    "offline_timeline_mcp": surface("exposed", "Real MCP definition and handler.", [
                        evidence("mcp_definition", "core/timeline/schema/timeline_mcp_tools.json", "pulp_timeline_project_open"),
                        evidence("mcp_handler", "tools/mcp/mcp_timeline_tools.cpp", "handle_timeline_project_open", "ToolBinding"),
                    ]),
                    "live_product_control": na("Offline project operation; no live instance authority."),
                    "design_time_agent_manifest": na("Runtime tool operation, not generator SDK discovery."),
                },
            },
            {
                "id": "SEQ-LIVE",
                "title": "Live Product-A sequencer control",
                "delivery_state": "released",
                "claim_id": "fixture-live-claim",
                "owned_paths": ["inspect/src/control_installed_host.cpp"],
                "classification": "live_product_control",
                "release": {
                    "pr": 101,
                    "accepted_head": accepted_head,
                    "merge_sha": merge_sha,
                    "integration_mode": "merge",
                },
                "evidence": [row_evidence("docs/release.txt", "merge evidence")],
                "surfaces": {
                    "installed_sdk": na("Control protocol operation, not a public engine SDK primitive."),
                    "offline_timeline_cli": na("Live exact-instance operation, not offline project editing."),
                    "offline_timeline_mcp": na("Live exact-instance operation, not offline project editing."),
                    "live_product_control": surface("exposed", "Canonical typed Product-A operation.", [
                        evidence("capability_definition", "inspect/include/pulp/inspect/capability_definitions.inc", "SequencerControl", "dev.pulp.sequencer/control@1"),
                        evidence("operation_definition", "inspect/src/control_manifest.cpp", "kControlOperations", "sequencer.control"),
                        evidence("executor_binding", "inspect/src/control_installed_host.cpp", "slot.install", "sequencer.control"),
                        evidence("profile_policy", "inspect/src/capabilities.cpp", "profile", "SequencerControl"),
                        evidence("cli_projection", "tools/cli/cmd_control.cpp", "sequencer.control"),
                        evidence("mcp_projection", "tools/mcp/mcp_control_tools.cpp", "sequencer.control"),
                        evidence("test", "test/test_control.cpp", "sequencer.control", "acceptance"),
                    ]),
                    "design_time_agent_manifest": na("Live authority is separate from design-time capability discovery."),
                },
            },
        ],
        "tombstones": [],
    }


def same_ledger(left: dict | None, right: dict | None) -> bool:
    """Compare two ledgers by identity rather than by row position.

    A directory of row files has no inherent order, so the assembled row list is
    sorted by ID while a single document keeps the order it was written in. That
    difference is not a difference in what the ledger says.
    """
    if not isinstance(left, dict) or not isinstance(right, dict):
        return False

    def keyed(document: dict) -> dict:
        normalised = {
            key: value for key, value in document.items()
            if key not in {"rows", "tombstones"}
        }
        for key in ("rows", "tombstones"):
            normalised[key] = {
                item.get("id"): item for item in document.get(key, [])
                if isinstance(item, dict)
            }
        return normalised

    return keyed(left) == keyed(right)


def expect_red(name: str, document: dict, root: Path, expected: str) -> None:
    errors = validate_document(document, root)
    if not errors:
        raise AssertionError(f"{name}: mutation unexpectedly passed")
    rendered = "\n".join(errors)
    if expected not in rendered:
        raise AssertionError(f"{name}: expected {expected!r}, got:\n{rendered}")


def git(root: Path, *args: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(root), *args], check=True, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    return result.stdout.strip()


def initialize_history(root: Path) -> tuple[str, str, str, str]:
    git(root, "init", "-q", "-b", "main")
    git(root, "config", "user.name", "Pulp Checker")
    git(root, "config", "user.email", "checker@pulp.invalid")
    git(root, "add", ".")
    git(root, "commit", "-q", "-m", "fixture base")
    git(root, "checkout", "-q", "-b", "accepted")
    write(root, "feature.txt", "accepted feature head")
    git(root, "add", "feature.txt")
    git(root, "commit", "-q", "-m", "fixture feature")
    accepted = git(root, "rev-parse", "HEAD")
    git(root, "checkout", "-q", "main")
    write(root, "main.txt", "concurrent protected main")
    git(root, "add", "main.txt")
    git(root, "commit", "-q", "-m", "fixture main movement")
    git(
        root,
        "merge",
        "-q",
        "--no-ff",
        "accepted",
        "-m",
        "Merge pull request #101 from fixture/accepted",
    )
    merge = git(root, "rev-parse", "HEAD")
    git(root, "checkout", "-q", "-b", "squash-source")
    write(root, "squash.txt", "content-stable squash")
    git(root, "add", "squash.txt")
    git(root, "commit", "-q", "-m", "fixture squash source")
    squash_source = git(root, "rev-parse", "HEAD")
    git(root, "checkout", "-q", "main")
    git(root, "merge", "-q", "--squash", "squash-source")
    git(root, "commit", "-q", "-m", "fixture squash result (#103)")
    return accepted, merge, squash_source, git(root, "rev-parse", "HEAD")


def commit_batch_controls(root: Path, document: dict) -> None:
    release = document["rows"][0]["release"]
    revisions = sorted({release["accepted_head"], release["merge_sha"]})
    requests = ("\n".join(revisions) + "\n").encode("ascii")
    original = sequencer_exposure_check._git_bytes(root, "cat-file", "--batch-check", input_bytes=requests)
    rows = original.stdout.splitlines(keepends=True)
    if original.returncode or len(rows) != 2:
        raise AssertionError(f"could not capture two commit replies: {original}")
    first, second = rows
    for reply, diagnostic in (
        (first, "incomplete commit object batch"),
        (original.stdout.removesuffix(b"\n"), "incomplete commit object batch"),
        (second + first, "invalid commit object batch row"),
        (f"{revisions[0]} blob\n".encode("ascii") + second, "invalid commit object batch row"),
        (f"{revisions[0]} blob 1\n".encode("ascii") + second, "invalid commit object batch row"),
        (f"{revisions[0]} commit unknown\n".encode("ascii") + second, "invalid commit object batch row"),
        (f"{revisions[1]} missing\n".encode("ascii") + second, "invalid commit object batch row"),
    ):
        def batch_only(_root, *arguments, **kwargs):
            if arguments != ("cat-file", "--batch-check") or kwargs["input_bytes"] != requests:
                raise AssertionError(f"invalid commit batch caused another Git command: {arguments}")
            return subprocess.CompletedProcess(original.args, 0, stdout=reply, stderr=b"")

        with mock.patch.object(sequencer_exposure_check, "_git_bytes", side_effect=batch_only):
            errors = validate_git_provenance(document, root)
        if not errors or diagnostic not in errors[0]:
            raise AssertionError(f"invalid commit batch lost its diagnostic: {errors}")
        _CHECK_TALLY["calibrated"] += 1

    wrong_type = copy.deepcopy(document)
    wrong_type["rows"][0]["release"]["accepted_head"] = git(root, "rev-parse", "HEAD:squash.txt")
    real_git = sequencer_exposure_check._git

    def no_fetch(repo, *arguments, **kwargs):
        if arguments[0] == "fetch":
            raise AssertionError("a present non-commit object triggered the missing-object fetch")
        return real_git(repo, *arguments, **kwargs)

    with mock.patch.object(sequencer_exposure_check, "_git", side_effect=no_fetch):
        errors = validate_git_provenance(wrong_type, root)
    if not errors or "invalid commit object batch row" not in errors[0]:
        raise AssertionError(f"present non-commit object was not refused: {errors}")
    _CHECK_TALLY["calibrated"] += 1

    with mock.patch.object(sequencer_exposure_check, "git_batch_stdin",
                           side_effect=OSError("fixture spool allocation failed")), \
         mock.patch.object(subprocess, "run") as launched:
        errors = validate_git_provenance(document, root)
    if launched.called or not errors or "fixture spool allocation failed" not in errors[0]:
        raise AssertionError(f"spool failure lost its diagnostic or launched Git: {errors}")
    _CHECK_TALLY["calibrated"] += 1


def commit_missing_reply_controls(root: Path, document: dict) -> None:
    probe = copy.deepcopy(document)
    release = probe["rows"][0]["release"]
    absent = "0" * len(release["merge_sha"])
    release["accepted_head"] = absent
    request = f"{absent}\n{release['merge_sha']}\n".encode("ascii")
    command = ["git", "-C", str(root), "cat-file", "--batch-check"]
    normal = subprocess.run(command, input=request, capture_output=True, check=True)
    if normal.stderr or not normal.stdout.startswith(f"{absent} missing\n".encode("ascii")):
        raise AssertionError(f"could not capture a healthy missing object response: {normal}")
    broken = {"GIT_ALTERNATE_OBJECT_DIRECTORIES": str(root / "absent-object-directory")}
    damaged = subprocess.run(command, input=request, capture_output=True,
                             env={**os.environ, **broken}, check=True)
    if damaged.stdout != normal.stdout or b"alternate" not in damaged.stderr:
        raise AssertionError(f"could not reproduce a degraded object store: {damaged}")

    real_run = subprocess.run
    failures = []
    for name, extra_env, reply, diagnostic in (
        ("broken alternate", broken, None, "alternate"),
        ("bare carriage return", {}, normal.stdout.replace(b" missing\n", b" missing\r"),
         "incomplete commit object batch"),
    ):
        fetches = []

        def run_without_fetch(command, **kwargs):
            if command[3:4] == ["fetch"]:
                fetches.append(command)
                return subprocess.CompletedProcess(command, 1, stdout="", stderr="fixture refuses fetch")
            if command[-2:] == ["cat-file", "--batch-check"] and reply is not None:
                return real_run([sys.executable, "-c", f"import sys; sys.stdout.buffer.write({reply!r})"],
                                **kwargs)
            return real_run(command, **kwargs)

        with mock.patch.dict(os.environ, extra_env), \
             mock.patch.object(subprocess, "run", side_effect=run_without_fetch):
            errors = validate_git_provenance(probe, root)
        if fetches or not errors or diagnostic not in errors[0]:
            failures.append(f"{name}: fetch attempted={bool(fetches)}, errors={errors}")
    if failures:
        raise AssertionError("\n".join(failures))


def spool_deadline_controls(root: Path) -> None:
    for wrapper, kwargs, output in (
        (sequencer_exposure_check._git, {"input_text": "HEAD\n"}, ""),
        (sequencer_exposure_check._git_bytes, {"input_bytes": b"HEAD\n"}, b""),
    ):
        for limit, deadline in ((0.04, None), (1.0, 0.04), (0.08, None)):
            clock = 0.0

            @contextmanager
            def spool(_requests):
                nonlocal clock
                clock += 0.06
                yield None

            with mock.patch.object(sequencer_exposure_check, "_GIT_DEADLINE", deadline), \
                 mock.patch.object(sequencer_exposure_check.time, "monotonic", side_effect=lambda: clock), \
                 mock.patch.object(sequencer_exposure_check, "git_batch_stdin", side_effect=spool), \
                 mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess(
                     ["git"], 0, stdout=output, stderr=output,
                 )) as launched:
                if limit < 0.06 or (deadline is not None and deadline < 0.06):
                    with TestCase().assertRaises(subprocess.TimeoutExpired):
                        wrapper(root, "cat-file", "--batch-check", timeout_seconds=limit, **kwargs)
                    if launched.called:
                        raise AssertionError(f"{wrapper.__name__} launched Git after its spool deadline")
                    _CHECK_TALLY["calibrated"] += 1
                else:
                    result = wrapper(root, "cat-file", "--batch-check", timeout_seconds=limit, **kwargs)
                    if result.returncode or not launched.called or not (
                        0.019 <= launched.call_args.kwargs["timeout"] <= 0.021
                    ):
                        raise AssertionError(f"{wrapper.__name__} did not pass the remaining timeout to Git")
                    _CHECK_TALLY["clean"] += 1


def git_timeout_controls(root: Path, valid: dict) -> None:
    schema = Path(__file__).resolve().parents[2] / "docs/status/sequencer-exposure.schema.json"
    ledger = root / LEDGER_PATH
    write(root, LEDGER_PATH, json.dumps(valid))
    git(root, "add", LEDGER_PATH)
    git(root, "commit", "-qm", "Record fixture ledger")
    args = ["--repo-root", str(root), "--schema", str(schema), "--base", "HEAD"]
    real_run = subprocess.run
    for probe in (("rev-parse", "--verify", "HEAD^{commit}"), ("cat-file", "--batch-check")):
        for timeouts, expected in ((1, 0), (2, 3)):
            attempts = 0

            def run(command, **kwargs):
                nonlocal attempts
                if tuple(command[1:1 + len(probe)]) == probe or tuple(
                    command[3:3 + len(probe)]
                ) == probe:
                    attempts += 1
                    if attempts <= timeouts:
                        if (stream := kwargs.get("stdin")) is not None:
                            stream.read()
                        raise subprocess.TimeoutExpired(command, kwargs["timeout"])
                return real_run(command, **kwargs)

            out = io.StringIO()
            with mock.patch.object(subprocess, "run", side_effect=run), \
                 redirect_stdout(out), redirect_stderr(out):
                rc = sequencer_exposure_check.main(args)
            message = out.getvalue()
            assert rc == expected, (probe, timeouts, rc, message)
            assert attempts >= 2, (probe, attempts)
            if expected == 3:
                assert attempts == 2 and "NOT CHECKED (timeout)" in message, message
                assert "FAILED" not in message and "check: OK" not in message, message
            else:
                assert "check: OK" in message, message

    out = io.StringIO()
    with redirect_stdout(out), redirect_stderr(out):
        rc = sequencer_exposure_check.main([*args, "--base", "missing-base-ref"])
    assert rc == 1 and "history unavailable" in out.getvalue(), out.getvalue()

    invalid = copy.deepcopy(valid)
    del invalid["rows"][0]["classification"]
    ledger.write_text(json.dumps(invalid), encoding="utf-8")
    with mock.patch.object(subprocess, "run", side_effect=subprocess.TimeoutExpired(["git"], 30)), \
         redirect_stdout(out), redirect_stderr(out):
        rc = sequencer_exposure_check.main(args)
    assert rc == 1 and "missing fields: classification" in out.getvalue(), out.getvalue()
    ledger.write_text(json.dumps(valid), encoding="utf-8")


def staged_failure_control(root: Path, valid: dict) -> None:
    """A failure found before a later Git probe times out still exits 1."""
    schema = Path(__file__).resolve().parents[2] / "docs/status/sequencer-exposure.schema.json"
    args = ["--repo-root", str(root), "--schema", str(schema), "--base", "HEAD"]
    real = _load_base_transition_with_receipt

    def with_known_failure(*call_args, **call_kwargs):
        base_document, paths, errors, comparison = real(*call_args, **call_kwargs)
        return base_document, paths, [*errors, "known transition failure"], comparison

    out = io.StringIO()
    with mock.patch.object(sequencer_exposure_check, "_load_base_transition_with_receipt", side_effect=with_known_failure), \
         mock.patch.object(sequencer_exposure_check, "_load_sequencer_trailers",
                           side_effect=subprocess.TimeoutExpired(["git"], 30)), \
         redirect_stdout(out), redirect_stderr(out):
        rc = sequencer_exposure_check.main(args)
    assert rc == 1 and "known transition failure" in out.getvalue(), (rc, out.getvalue())
    _CHECK_TALLY["clean"] += 1


def validator_failure_survives_timeout_control(root: Path) -> None:
    """A failure a validator collected but had not returned yet is not lost to a later timeout."""
    schema = Path(__file__).resolve().parents[2] / "docs/status/sequencer-exposure.schema.json"
    args = ["--repo-root", str(root), "--schema", str(schema), "--base", "HEAD"]

    def collects_then_times_out(*_args, **_kwargs):
        errors = sequencer_exposure_check._tracked_errors()
        errors.append("known provenance failure")
        raise subprocess.TimeoutExpired(["git"], 30)

    out = io.StringIO()
    with mock.patch.object(sequencer_exposure_check, "validate_git_provenance", side_effect=collects_then_times_out), \
         redirect_stdout(out), redirect_stderr(out):
        rc = sequencer_exposure_check.main(args)
    assert rc == 1 and "known provenance failure" in out.getvalue(), (rc, out.getvalue())
    _CHECK_TALLY["clean"] += 1


def shell_exit_controls() -> None:
    """Both shell callers map checker exit 3 to NOT CHECKED and any other nonzero to a failure."""
    repo = Path(__file__).resolve().parents[2]
    gates = (repo / "tools/scripts/gates.sh").read_text(encoding="utf-8")
    hook = (repo / ".githooks/pre-push").read_text(encoding="utf-8")
    gates_block = re.search(r'(?ms)^if \[ -f "\$SEQ_EXPOSURE" \]; then\n.*?^fi\n', gates)
    hook_block = re.search(
        r'(?ms)^_prepush_seq_exposure_not_checked=0\nif \[ -f "\$SEQ_EXPOSURE" \]; then\n.*?^fi\n', hook
    )
    assert gates_block and hook_block, "sequencer-exposure caller blocks moved"
    prelude = (
        'failures=; noted=; couldnt=; nc_log=$(mktemp)\n'
        'gate_fail() { failures="$failures $1"; }\n'
        'prepush_fail() { failures="$failures prepush"; }\n'
        'prepush_receipt_note() { noted="$noted $*"; }\n'
        'gate_could_not_run() { couldnt="$couldnt $2"; }\n'
        'run_gate_captured() { "$@"; }\n'
        'not_checked_log=$nc_log; PYTHON=sh; BASE=main\n'
    )
    for code, failed in ((0, False), (1, True), (3, False), (7, True)):
        with tempfile.TemporaryDirectory() as tmp:
            stub = Path(tmp) / "checker.sh"
            stub.write_text(f"exit {code}\n", encoding="utf-8")
            for name, block in (("gates.sh", gates_block.group(0)), ("pre-push", hook_block.group(0))):
                script = (
                    prelude + f"SEQ_EXPOSURE={stub}\n" + block
                    + 'echo "failures=[$failures] noted=[$noted] couldnt=[$couldnt] nc=[$(cat $nc_log)]'
                    + ' flag=[${_prepush_seq_exposure_not_checked:-}]"\n'
                )
                out = subprocess.run(["bash", "-c", script], capture_output=True, text=True, encoding="utf-8", check=True)
                line = out.stdout.strip().splitlines()[-1]
                assert ("failures=[]" not in line) == failed, (name, code, line)
                if code == 3:
                    if name == "gates.sh":
                        assert "NOT CHECKED" in line, line
                    else:
                        assert "noted=[ skipped" in line and "flag=[1]" in line, line
                else:
                    assert "NOT CHECKED" not in line and "flag=[1]" not in line, (name, code, line)
                if name == "pre-push" and code == 7:
                    assert "couldnt=[ 7]" in line, line
    _CHECK_TALLY["clean"] += 1


def retry_deadline_control() -> None:
    clock = 0.0
    limits = []

    def timeout(command, *, timeout, **kwargs):
        nonlocal clock
        limits.append(timeout)
        clock += timeout
        raise subprocess.TimeoutExpired(command, timeout)

    with mock.patch.object(sequencer_exposure_check.time, "monotonic", side_effect=lambda: clock), \
         mock.patch.object(subprocess, "run", side_effect=timeout):
        with TestCase().assertRaises(subprocess.TimeoutExpired):
            sequencer_exposure_check._run_git_with_retry(["git"], deadline=35)
    assert limits == [30, 5], limits


def main() -> int:
    mixed_paths = [".github/workflows/timeline-fuzz.yml", "core/timeline/x.cpp"]
    with mock.patch.object(
        sequencer_exposure_check, "dependabot_uses_only_diff", return_value=False
    ):
        retained = sequencer_paths_after_dependabot_exemption(
            "origin/main", "HEAD", mixed_paths
        )
    if retained != mixed_paths:
        raise AssertionError(
            "mixed workflow plus core/timeline diff was incorrectly exempted"
        )
    _CHECK_TALLY["clean"] += 1

    negative = _ancestry_problem(
        subprocess.CompletedProcess([], 1, stdout="", stderr=""),
        "not ancestor", "history unavailable",
    )
    unavailable = _ancestry_problem(
        subprocess.CompletedProcess([], 128, stdout="", stderr="x" * 900),
        "not ancestor", "history unavailable",
    )
    if negative != "not ancestor":
        raise AssertionError(f"ancestry exit-1 control misclassified: {negative}")
    if unavailable is None or "history unavailable (git exit 128)" not in unavailable:
        raise AssertionError(f"ancestry execution-failure control escaped: {unavailable}")
    if len(unavailable) > 570:
        raise AssertionError("ancestry stderr was not bounded")
    with tempfile.TemporaryDirectory(prefix="pulp-sequencer-exposure-") as directory:
        root = Path(directory)
        # Materialize evidence before committing a real two-parent merge graph.
        fixture(root, SHA_A, SHA_B)
        accepted_head, merge_sha, squash_source, squash_merge = initialize_history(root)
        valid = fixture(root, accepted_head, merge_sha)
        errors = validate_document(valid, root)
        if errors:
            raise AssertionError("valid fixture failed:\n" + "\n".join(errors))
        strict_valid = copy.deepcopy(valid)
        strict_valid["rows"][0]["delivery_state"] = "pending"
        strict_valid["rows"][0].pop("release", None)
        strict_valid["rows"][0]["surfaces"]["installed_sdk"]["dependencies"] = [
            "missing-owner"
        ]
        strict_errors = validate_dependency_references(strict_valid)
        if not any("missing-owner" in error for error in strict_errors):
            raise AssertionError("strict dependency mode accepted an unresolved active dependency")
        strict_valid["rows"][0]["surfaces"]["installed_sdk"]["dependencies"] = []
        if validate_dependency_references(strict_valid):
            raise AssertionError("strict dependency mode rejected a dependency-free active row")

        # An exposed surface must declare the authority it admits a caller under.
        # The rejection is the assertion that matters, so it is stated first and
        # both of its controls are stated beside it: without the pair, a checker
        # that accepted everything and a checker that rejected everything would
        # look identical here.
        missing_authority = copy.deepcopy(valid)
        del missing_authority["rows"][0]["surfaces"]["offline_timeline_cli"]["authority"]
        expect_red(
            "exposed surface without an authority descriptor",
            missing_authority, root,
            "authority: required for an exposed surface",
        )
        if validate_document(copy.deepcopy(valid), root):
            raise AssertionError(
                "control: the same surface WITH its authority descriptor was rejected"
            )
        na_surface = copy.deepcopy(valid)
        if "authority" in na_surface["rows"][0]["surfaces"]["live_product_control"]:
            raise AssertionError("control fixture is not a bare not_applicable surface")
        if validate_document(na_surface, root):
            raise AssertionError(
                "control: a not_applicable surface without an authority descriptor was rejected"
            )

        # The descriptor is checked against the shipped C++ vocabulary, not against
        # a transcription of it, so a row cannot name a profile, quota, or refusal
        # code the boundaries do not implement.
        wrong_quota = copy.deepcopy(valid)
        wrong_quota["rows"][0]["surfaces"]["offline_timeline_cli"]["authority"]["bounds"][
            "max_session_retained_bytes"
        ] = 1
        expect_red(
            "writer bounds disagreeing with the shipped ceiling",
            wrong_quota, root, "disagrees with the 'editor' profile",
        )
        unknown_profile = copy.deepcopy(valid)
        unknown_profile["rows"][0]["surfaces"]["offline_timeline_cli"]["authority"][
            "writer_profile"
        ] = "supervisor"
        expect_red(
            "writer profile absent from writer_profile_by_name",
            unknown_profile, root, "supervisor",
        )
        unknown_code = copy.deepcopy(valid)
        unknown_code["rows"][0]["surfaces"]["offline_timeline_cli"]["authority"][
            "refusal_codes"
        ].append("not_a_real_code")
        expect_red(
            "refusal code absent from conflict_code_name",
            unknown_code, root, "not_a_real_code",
        )

        # A vocabulary this cannot read is an error, never a skip.
        unreadable = Path(directory) / "no-vocabulary"
        unreadable.mkdir()
        if not any(
            "authority vocabulary" in error
            for error in validate_document(copy.deepcopy(valid), unreadable)
        ):
            raise AssertionError("an unreadable authority vocabulary was skipped, not refused")
        real_run = subprocess.run
        batch_failures = []

        def run_with_batch_control(command, **kwargs):
            if tuple(command[-2:]) in {("cat-file", "--batch-check"), ("cat-file", "--batch")}:
                stream = kwargs.get("stdin")
                if ("input" in kwargs or stream is None
                        or not stat.S_ISREG(os.fstat(stream.fileno()).st_mode)):
                    batch_failures.append(command[-1])
            return real_run(command, **kwargs)

        with mock.patch.object(subprocess, "run", side_effect=run_with_batch_control):
            provenance_errors = validate_git_provenance(valid, root)
            release_errors = validate_release_evidence(valid, root)
        if batch_failures:
            raise AssertionError(f"sequencer Git batches did not receive regular request files: {batch_failures}")
        if provenance_errors:
            raise AssertionError("valid provenance failed:\n" + "\n".join(provenance_errors))
        if release_errors:
            raise AssertionError("valid release evidence failed:\n" + "\n".join(release_errors))
        # The provenance pass must reuse immutable facts instead of spawning one
        # cat-file/rev-list/log/merge-base process per ledger row.
        calls: list[tuple[str, ...]] = []
        def count_calls(run):
            def counted(repo: Path, *arguments: str, **kwargs):
                calls.append(arguments)
                return run(repo, *arguments, **kwargs)
            return counted

        with mock.patch.object(sequencer_exposure_check, "_git", count_calls(sequencer_exposure_check._git)), \
             mock.patch.object(sequencer_exposure_check, "_git_bytes",
                               count_calls(sequencer_exposure_check._git_bytes)):
            if validate_git_provenance(valid, root):
                raise AssertionError("cached provenance control failed")
        if len(calls) > 4 or not any(
            command[:2] == ("cat-file", "--batch-check") for command in calls
        ):
            raise AssertionError(f"provenance facts were not batched: {calls}")
        with TestCase().assertRaises(subprocess.TimeoutExpired):
            validate_git_provenance(valid, root, timeout_seconds=0.0)
        release_calls: list[tuple[str, ...]] = []
        real_git_bytes = sequencer_exposure_check._git_bytes

        def counting_git_bytes(repo: Path, *arguments: str, **kwargs):
            release_calls.append(arguments)
            return real_git_bytes(repo, *arguments, **kwargs)

        with mock.patch.object(sequencer_exposure_check, "_git_bytes", counting_git_bytes):
            if validate_release_evidence(valid, root):
                raise AssertionError("batched release evidence control failed")
        if release_calls != [("cat-file", "--batch-check"), ("cat-file", "--batch")]:
            raise AssertionError(f"release evidence was not batched: {release_calls}")
        def truncate_git_batch(repo: Path, *arguments: str, **kwargs):
            result = real_git_bytes(repo, *arguments, **kwargs)
            if arguments == ("cat-file", "--batch"):
                result.stdout = result.stdout[:-1]
            return result

        with mock.patch.object(sequencer_exposure_check, "_git_bytes", truncate_git_batch):
            if not validate_release_evidence(valid, root):
                raise AssertionError("release evidence accepted a truncated Git batch")
        def malformed_commit_batch(repo: Path, *arguments: str, **kwargs):
            result = real_git_bytes(repo, *arguments, **kwargs)
            if arguments == ("cat-file", "--batch-check"):
                result.stdout = result.stdout[:-1]
            return result

        with mock.patch.object(sequencer_exposure_check, "_git_bytes", malformed_commit_batch):
            batch_errors = validate_release_evidence(valid, root)
        if not batch_errors or "release evidence validation failed" not in batch_errors[0]:
            raise AssertionError(f"malformed commit batch was not a structured failure: {batch_errors}")
        with TestCase().assertRaises(subprocess.TimeoutExpired):
            validate_release_evidence(valid, root, timeout_seconds=0.0)
        with mock.patch.dict(
            sequencer_exposure_check.os.environ,
            {"PULP_SEQUENCER_PROVENANCE_TIMEOUT_SECONDS": "abc"},
        ):
            configured, config_error = _configured_provenance_timeout()
        if configured != 120.0 or not config_error or "positive number" not in config_error:
            raise AssertionError(f"malformed timeout was not fail-closed: {configured}, {config_error}")
        with mock.patch.object(
            gate_common.subprocess,
            "run",
            side_effect=subprocess.TimeoutExpired(["git"], 0.01),
        ):
            timed_comparison = gate_common.resolve_git_comparison(root, "HEAD", "HEAD")
        if timed_comparison.status != "history_unavailable":
            raise AssertionError(f"shared git timeout escaped as {timed_comparison}")
        _, _, unavailable_errors = _load_base_transition(root, "missing-base-ref")
        if not any("git history unavailable" in error for error in unavailable_errors):
            raise AssertionError(
                f"missing history mutation unexpectedly passed: {unavailable_errors}"
            )
        squash_valid = copy.deepcopy(valid)
        squash_valid["rows"] = [copy.deepcopy(valid["rows"][0])]
        squash_valid["rows"][0]["owned_paths"] = ["squash.txt"]
        squash_valid["rows"][0]["release"] = {
            "pr": 103,
            "accepted_head": squash_source,
            "merge_sha": squash_merge,
            "integration_mode": "squash",
        }
        provenance_errors = validate_git_provenance(squash_valid, root)
        if provenance_errors:
            raise AssertionError("valid squash provenance failed:\n" + "\n".join(provenance_errors))
        commit_batch_controls(root, squash_valid)
        commit_missing_reply_controls(root, squash_valid)
        spool_deadline_controls(root)
        retry_deadline_control()
        shell_exit_controls()
        frozen_provenance_errors = validate_git_provenance(
            squash_valid, root, merge_sha
        )
        if not any("not an ancestor" in error for error in frozen_provenance_errors):
            raise AssertionError(
                "provenance escaped frozen head: " +
                "\n".join(frozen_provenance_errors)
            )
        frozen_tombstone = {
            "tombstones": [{
                "id": "SEQ-FUTURE-REMOVAL",
                "delivery_state": "released",
                "removed_in_merge": squash_merge,
            }]
        }
        frozen_tombstone_errors = validate_tombstone_provenance(
            frozen_tombstone, root, merge_sha
        )
        if not any("not an ancestor" in error for error in frozen_tombstone_errors):
            raise AssertionError(
                "tombstone provenance escaped frozen head: " +
                "\n".join(frozen_tombstone_errors)
            )
        # A fresh checkout must prove each squash row against the FETCH_HEAD
        # produced by its own pull-ref fetch.  The ref is mutable, so caching
        # its first value would make the second row fail (or validate against
        # the wrong accepted head).
        git(root, "checkout", "-q", "main")
        git(root, "checkout", "-q", "-b", "squash-source-two")
        write(root, "squash-two.txt", "content-stable second squash")
        git(root, "add", "squash-two.txt")
        git(root, "commit", "-q", "-m", "fixture second squash source")
        squash_source_two = git(root, "rev-parse", "HEAD")
        git(root, "checkout", "-q", "main")
        git(root, "merge", "-q", "--squash", "squash-source-two")
        git(root, "commit", "-q", "-m", "fixture second squash result (#104)")
        squash_merge_two = git(root, "rev-parse", "HEAD")
        squash_valid_two = copy.deepcopy(squash_valid)
        second_row = copy.deepcopy(squash_valid["rows"][0])
        second_row["owned_paths"] = ["squash-two.txt"]
        second_row["release"] = {
            "pr": 104,
            "accepted_head": squash_source_two,
            "merge_sha": squash_merge_two,
            "integration_mode": "squash",
        }
        squash_valid_two["rows"] = [squash_valid["rows"][0], second_row]
        remote = root.parent / f"{root.name}-remote.git"
        fresh = root.parent / f"{root.name}-fresh"
        subprocess.run(
            ["git", "clone", "-q", "--bare", str(root), str(remote)], check=True
        )
        git(remote, "update-ref", "refs/pull/103/head", squash_source)
        git(remote, "update-ref", "refs/pull/104/head", squash_source_two)
        subprocess.run(
            [
                "git", "clone", "-q", "--no-local", "--single-branch",
                "--branch", "main", str(remote), str(fresh)
            ],
            check=True,
        )
        missing_before_fetch = subprocess.run(
            ["git", "-C", str(fresh), "cat-file", "-e", f"{squash_source}^{{commit}}"],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if missing_before_fetch.returncode == 0:
            raise AssertionError("fresh-clone control unexpectedly contained squash PR head")
        provenance_errors = validate_git_provenance(squash_valid_two, fresh)
        if provenance_errors:
            raise AssertionError(
                "fresh-clone multi-row squash fetch proof failed:\n"
                + "\n".join(provenance_errors)
            )
        shutil.rmtree(fresh)
        shutil.rmtree(remote)

        schema_path = Path(__file__).resolve().parents[2] / "docs/status/sequencer-exposure.schema.json"
        git_timeout_controls(root, valid)
        staged_failure_control(root, valid)
        validator_failure_survives_timeout_control(root)
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        schema_errors = validate_schema_contract(schema)
        if schema_errors:
            raise AssertionError("schema/checker drift:\n" + "\n".join(schema_errors))
        schema_mutation = copy.deepcopy(schema)
        schema_mutation["$defs"]["row"]["properties"]["classification"]["enum"].pop()
        if not validate_schema_contract(schema_mutation):
            raise AssertionError("schema drift mutation unexpectedly passed")
        schema_mutation = copy.deepcopy(schema)
        gap_rule = schema_mutation["$defs"]["surface"]["allOf"][0]
        gap_rule["then"]["required"] = ["owner"]
        if not any("gap/deferred" in error
                   for error in validate_schema_contract(schema_mutation)):
            raise AssertionError("gap/deferred schema drift mutation unexpectedly passed")
        schema_mutation = copy.deepcopy(schema)
        schema_mutation["$defs"]["tombstone"]["required"].remove("claim_id")
        if not any("tombstone" in error
                   for error in validate_schema_contract(schema_mutation)):
            raise AssertionError("tombstone schema drift mutation unexpectedly passed")

        mutation = copy.deepcopy(valid)
        del mutation["rows"][0]["classification"]
        expect_red("missing classification", mutation, root, "missing fields: classification")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["delivery_state"] = "pending"
        mutation["rows"][0].pop("release")
        mutation["rows"][0]["evidence"][0]["needles"] = ["not in the file"]
        expect_red("stale evidence", mutation, root, "stale evidence")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["surfaces"]["installed_sdk"] = surface(
            "gap", "Known SDK projection gap.", dependencies=["SEQ-LIVE"]
        )
        expect_red("ownerless gap", mutation, root, "owner: required for gap")

        mutation = copy.deepcopy(valid)
        mutation["rows"].append(copy.deepcopy(mutation["rows"][0]))
        expect_red("duplicate ID", mutation, root, "duplicate live row ID")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["surfaces"]["offline_timeline_mcp"]["evidence"] = [
            evidence("mcp_definition", "core/timeline/schema/timeline_mcp_tools.json", "pulp_timeline_project_open")
        ]
        expect_red("generated definition without handler", mutation, root, "missing mcp_handler")

        mutation = copy.deepcopy(valid)
        mutation["rows"][1]["surfaces"]["live_product_control"]["evidence"] = [
            evidence("capability_definition", "inspect/include/pulp/inspect/capability_definitions.inc", "SequencerControl")
        ]
        expect_red("live claim without operation/executor", mutation, root, "live control claim missing")

        mutation = copy.deepcopy(valid)
        mutation["tombstones"] = [{
            "id": "SEQ-OFFLINE",
            "delivery_state": "pending",
            "claim_id": "remove-seq-offline",
            "owned_paths": valid["rows"][0]["owned_paths"],
            "rationale": "Removed after replacement.",
        }]
        expect_red("tombstone reuse", mutation, root, "tombstoned IDs reused")

        mutation = copy.deepcopy(valid)
        mutation["tombstones"] = [{
            "id": "SEQ-REMOVED",
            "delivery_state": "pending",
            "claim_id": "remove-seq-removed",
            "owned_paths": ["docs/removed-sequencer-surface.md"],
            "rationale": "Pending protected removal.",
            "removed_in_merge": merge_sha,
        }]
        expect_red(
            "pending tombstone false merge", mutation, root,
            "pending tombstone cannot claim"
        )

        mutation = copy.deepcopy(valid)
        mutation["tombstones"] = [{
            "id": "SEQ-REMOVED",
            "delivery_state": "released",
            "claim_id": "remove-seq-removed",
            "owned_paths": ["docs/removed-sequencer-surface.md"],
            "rationale": "Released protected removal.",
        }]
        expect_red(
            "released tombstone missing merge", mutation, root,
            "released tombstone requires merge proof"
        )
        mutation["tombstones"][0]["removed_in_merge"] = SHA_A
        tombstone_errors = validate_tombstone_provenance(mutation, root)
        if not any("commit object is unavailable" in error for error in tombstone_errors):
            raise AssertionError(
                f"false tombstone provenance unexpectedly passed: {tombstone_errors}"
            )

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["release"]["accepted_head"] = SHA_A
        provenance_errors = validate_git_provenance(mutation, root)
        if not any("commit object is unavailable" in error for error in provenance_errors):
            raise AssertionError(f"false provenance unexpectedly passed: {provenance_errors}")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["release"]["integration_mode"] = "squash"
        provenance_errors = validate_git_provenance(mutation, root)
        if not any("squash mode requires exactly one parent" in error
                   for error in provenance_errors):
            raise AssertionError(f"false integration mode unexpectedly passed: {provenance_errors}")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["release"]["pr"] = 999
        provenance_errors = validate_git_provenance(mutation, root)
        if not any("does not bind PR #999" in error for error in provenance_errors):
            raise AssertionError(f"wrong merge PR unexpectedly passed: {provenance_errors}")

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["evidence"][0]["needles"] = ["future-only historical claim"]
        historical_errors = validate_release_evidence(mutation, root)
        if not any("historical evidence" in error for error in historical_errors):
            raise AssertionError(
                f"false historical evidence unexpectedly passed: {historical_errors}"
            )
        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["evidence"][0]["path"] = "docs/absent-at-merge.txt"
        absent_errors = validate_release_evidence(mutation, root)
        if not any("path was absent from released snapshot" in error
                   for error in absent_errors):
            raise AssertionError(f"absent evidence path escaped: {absent_errors}")
        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["release"]["merge_sha"] = SHA_A
        unavailable_errors = validate_release_evidence(mutation, root)
        if not any("evidence history unavailable" in error
                   for error in unavailable_errors):
            raise AssertionError(
                f"unavailable evidence history misclassified: {unavailable_errors}"
            )
        absent_tombstone_errors = validate_tombstone_provenance(
            frozen_tombstone, root
        )
        if not any("removal snapshot does not contain" in error
                   for error in absent_tombstone_errors):
            raise AssertionError(
                f"absent tombstone snapshot misclassified: {absent_tombstone_errors}"
            )

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["delivery_state"] = "pending"
        expect_red("pending false release", mutation, root, "pending row cannot claim")

        transition_errors = validate_transition(
            valid, valid, ["core/timeline/src/command.cpp"]
        )
        if not any("not covered" in error for error in transition_errors):
            raise AssertionError(f"uncovered-path mutation unexpectedly passed: {transition_errors}")

        p3_paths = [
            "core/midi/include/pulp/midi/midi_clock.hpp",
            "core/midi/src/clock_chaser.cpp",
            "test/test_midi-clock-chaser.cpp",
        ]
        transition_errors = validate_transition(valid, valid, p3_paths)
        missed_p3_paths = [
            path for path in p3_paths
            if not any(path in error for error in transition_errors)
        ]
        if missed_p3_paths:
            raise AssertionError(
                f"P3-style MIDI-clock paths escaped watcher: {missed_p3_paths}"
            )

        transition_errors = validate_transition(
            valid, valid, ["docs/status/sequencer-exposure.schema.json"]
        )
        if not any("not covered" in error for error in transition_errors):
            raise AssertionError(
                f"unguarded E0 infrastructure change unexpectedly passed: {transition_errors}"
            )
        for infrastructure_path in (
            "tools/scripts/sequencer_exposure_check.py",
            "tools/scripts/test_sequencer_exposure_check.py",
        ):
            transition_errors = validate_transition(
                valid, valid, [infrastructure_path]
            )
            if transition_errors:
                raise AssertionError(
                    f"checker infrastructure path was governed: "
                    f"{infrastructure_path}: {transition_errors}"
                )
        shared_control_doc = "docs/reference/capability-control.md"
        transition_errors = validate_transition(valid, valid, [shared_control_doc])
        if transition_errors:
            raise AssertionError(
                f"non-sequencer shared control documentation was governed: "
                f"{transition_errors}"
            )
        transition_errors = validate_transition(
            valid,
            valid,
            [shared_control_doc],
            semantic_added_paths={shared_control_doc},
        )
        if not any(shared_control_doc in error for error in transition_errors):
            raise AssertionError(
                f"sequencer semantics in shared control documentation escaped governance: "
                f"{transition_errors}"
            )
        adjacent_checker = "tools/scripts/sequencer_release_check.py"
        transition_errors = validate_transition(valid, valid, [adjacent_checker])
        if not any(adjacent_checker in error for error in transition_errors):
            raise AssertionError(
                f"adjacent sequencer checker escaped governance: {transition_errors}"
            )
        e0_current = copy.deepcopy(valid)
        e0_pending = copy.deepcopy(valid["rows"][0])
        e0_pending.update({
            "id": "E0-PENDING",
            "title": "Pending E0 governance change",
            "delivery_state": "pending",
            "claim_id": "e0-governance-claim",
            "owned_paths": [
                "docs/status/sequencer-exposure.json",
                "docs/status/sequencer-exposure.schema.json",
                "tools/scripts/sequencer_exposure_check.py",
                "tools/scripts/test_sequencer_exposure_check.py",
                ".github/workflows/version-skill-check.yml",
                "docs/reference/capability-control.md",
            ],
        })
        e0_pending.pop("release")
        e0_current["rows"].append(e0_pending)
        e0_changed_paths = [
            "docs/status/sequencer-exposure.json",
            "docs/status/sequencer-exposure.schema.json",
            "tools/scripts/sequencer_exposure_check.py",
            "tools/scripts/test_sequencer_exposure_check.py",
            ".github/workflows/version-skill-check.yml",
            "docs/reference/capability-control.md",
        ]
        transition_errors = validate_transition(
            valid,
            e0_current,
            e0_changed_paths,
        )
        if transition_errors:
            raise AssertionError(f"covered E0 governance change failed: {transition_errors}")
        bootstrap_errors = validate_transition(None, e0_current, e0_changed_paths)
        if bootstrap_errors:
            raise AssertionError(f"base-less E0 bootstrap failed: {bootstrap_errors}")
        bootstrap_errors = validate_transition(
            None,
            valid,
            ["core/timeline/src/uncovered_bootstrap.cpp"],
        )
        if not any("not covered" in error for error in bootstrap_errors):
            raise AssertionError(
                f"base-less uncovered path unexpectedly passed: {bootstrap_errors}"
            )

        mutation = copy.deepcopy(valid)
        mutation["rows"][0]["title"] = "Unrelated prose edit"
        transition_errors = validate_transition(
            valid, mutation, ["core/timeline/src/command.cpp", "docs/status/sequencer-exposure.json"]
        )
        if not any("not covered" in error for error in transition_errors):
            raise AssertionError(f"unrelated-row bypass unexpectedly passed: {transition_errors}")

        mutation = copy.deepcopy(valid)
        pending = copy.deepcopy(valid["rows"][0])
        pending.update({
            "id": "SEQ-PENDING",
            "title": "Pending source transaction",
            "delivery_state": "pending",
            "claim_id": "pending-claim",
            "owned_paths": ["core/timeline/src/command.cpp"],
        })
        pending.pop("release")
        mutation["rows"].append(pending)
        pending_errors = validate_document(mutation, root)
        if pending_errors:
            raise AssertionError(f"valid pending row failed: {pending_errors}")
        transition_errors = validate_transition(
            valid, mutation, ["core/timeline/src/command.cpp", "docs/status/sequencer-exposure.json"]
        )
        if transition_errors:
            raise AssertionError(f"covered pending transition failed: {transition_errors}")

        # A registration manifest is never owned whole. The row that registered
        # a target there owns a line, so another slice appending to the same
        # manifest is not a sequencer change; the row's whole-file ownership and
        # a manifest named for the sequencer stay watched.
        manifest_base = copy.deepcopy(valid)
        manifest_owner = copy.deepcopy(pending)
        manifest_owner.update({
            "id": "SEQ-MANIFEST-OWNER",
            "claim_id": "manifest-owner-claim",
            "owned_paths": [
                "inspect/src/control_generic_host.cpp",
                "test/cmake/view_widget_bridge_tests.cmake",
                "inspect/CMakeLists.txt",
                "test/cmake/timeline_tests.cmake",
            ],
        })
        manifest_base["rows"].append(manifest_owner)
        for shared_manifest in (
            "test/cmake/view_widget_bridge_tests.cmake",
            "inspect/CMakeLists.txt",
        ):
            transition_errors = validate_transition(
                manifest_base, manifest_base, [shared_manifest]
            )
            if transition_errors:
                raise AssertionError(
                    f"registration manifest was governed as an owned path: {transition_errors}"
                )
        for exclusive_path in (
            "inspect/src/control_generic_host.cpp",
            "test/cmake/timeline_tests.cmake",
        ):
            transition_errors = validate_transition(
                manifest_base, manifest_base, [exclusive_path]
            )
            if not any(exclusive_path in error and "not covered" in error
                       for error in transition_errors):
                raise AssertionError(
                    f"exclusively owned path escaped the watch: {exclusive_path}: "
                    f"{transition_errors}"
                )

        # A path two rows declare is shared by construction and not watched;
        # with one declaring row gone it is exclusively owned again.
        shared_registry = "tools/scripts/negative_capability_allowlist.json"
        shared_base = copy.deepcopy(valid)
        for index in (1, 2):
            shared_owner = copy.deepcopy(pending)
            shared_owner.update({
                "id": f"SEQ-SHARED-{index}",
                "claim_id": f"shared-claim-{index}",
                "owned_paths": [shared_registry, f"inspect/src/shared_owner_{index}.cpp"],
            })
            shared_base["rows"].append(shared_owner)
        transition_errors = validate_transition(shared_base, shared_base, [shared_registry])
        if transition_errors:
            raise AssertionError(
                f"path declared by two rows was governed: {transition_errors}"
            )
        sole_base = copy.deepcopy(shared_base)
        sole_base["rows"] = [
            row for row in sole_base["rows"] if row["id"] != "SEQ-SHARED-2"
        ]
        transition_errors = validate_transition(sole_base, sole_base, [shared_registry])
        if not any("not covered" in error for error in transition_errors):
            raise AssertionError(
                f"exclusively owned registry escaped the watch: {transition_errors}"
            )

        # Dropping a path from its only owner does not free it in the same
        # transition: the de-annexation is its own ledger-only change, and the
        # path is free once that change is the base.
        annexed = "inspect/src/control_generic_host.cpp"
        deannexed = copy.deepcopy(manifest_base)
        for row in deannexed["rows"]:
            if row["id"] == "SEQ-MANIFEST-OWNER":
                row["owned_paths"].remove(annexed)
        transition_errors = validate_transition(
            manifest_base, deannexed, [annexed, "docs/status/sequencer-exposure.json"]
        )
        if not any(annexed in error and "not covered" in error
                   for error in transition_errors):
            raise AssertionError(
                f"same-transition de-annexation freed a changed path: {transition_errors}"
            )
        transition_errors = validate_transition(
            manifest_base, deannexed, ["docs/status/sequencer-exposure.json"]
        )
        if transition_errors:
            raise AssertionError(f"ledger-only de-annexation failed: {transition_errors}")
        transition_errors = validate_transition(deannexed, deannexed, [annexed])
        if transition_errors:
            raise AssertionError(
                f"de-annexed path stayed watched after landing: {transition_errors}"
            )

        # Moving a path between two sole owners is not sharing: the receiving
        # row must be a pending row that covers the change.
        transferred = copy.deepcopy(deannexed)
        receiver = copy.deepcopy(valid["rows"][1])
        receiver.update({
            "id": "SEQ-RECEIVER",
            "claim_id": "receiver-claim",
            "owned_paths": [annexed],
        })
        transferred["rows"].append(receiver)
        transition_errors = validate_transition(
            manifest_base, transferred, [annexed, "docs/status/sequencer-exposure.json"]
        )
        if not any(annexed in error and "not covered" in error
                   for error in transition_errors):
            raise AssertionError(
                f"transfer to a released row freed a changed path: {transition_errors}"
            )
        receiver["delivery_state"] = "pending"
        receiver.pop("release")
        transition_errors = validate_transition(
            manifest_base, transferred, [annexed, "docs/status/sequencer-exposure.json"]
        )
        if transition_errors:
            raise AssertionError(
                f"transfer to a covering pending row failed: {transition_errors}"
            )

        # A removed row's tombstone keeps its paths watched.
        entombed = copy.deepcopy(manifest_base)
        entombed["rows"] = [
            row for row in entombed["rows"] if row["id"] != "SEQ-MANIFEST-OWNER"
        ]
        entombed["tombstones"].append({
            "id": "SEQ-MANIFEST-OWNER",
            "delivery_state": "pending",
            "claim_id": "manifest-owner-claim",
            "owned_paths": list(manifest_owner["owned_paths"]),
            "rationale": "Removed by the fixture.",
        })
        transition_errors = validate_transition(
            manifest_base, entombed, [annexed, "docs/status/sequencer-exposure.json"]
        )
        if transition_errors:
            raise AssertionError(
                f"tombstoned removal of an owned path failed: {transition_errors}"
            )
        transition_errors = validate_transition(entombed, entombed, [annexed])
        if not any(annexed in error and "not covered" in error
                   for error in transition_errors):
            raise AssertionError(
                f"tombstone stopped watching its owned path: {transition_errors}"
            )

        # A file a row only proves a line in is protected by that row's
        # needles, not watched whole, whether the proof is row or surface
        # evidence. The catalog is row evidence of one row here; the CLI
        # projection is surface evidence of one row in the fixture.
        evidence_only = copy.deepcopy(valid)
        evidence_only["rows"][1]["evidence"].append(
            row_evidence("tools/mcp/mcp_control_tool_catalog.cpp", "sequencer.control")
        )
        for evidence_only_path in (
            "tools/mcp/mcp_control_tool_catalog.cpp",
            "tools/cli/cmd_control.cpp",
        ):
            transition_errors = validate_transition(
                evidence_only, evidence_only, [evidence_only_path]
            )
            if transition_errors:
                raise AssertionError(
                    f"evidence-only file was governed whole: {evidence_only_path}: "
                    f"{transition_errors}"
                )

        # A wholesale-regenerated artifact is never watched whole. Another
        # required gate compels its refresh whenever a pinned path changes, so
        # watching it would leave the author no way to satisfy both gates at
        # once. A sibling path the same row owns exclusively stays watched, so
        # the exemption cannot pass by unwatching everything.
        generated_base = copy.deepcopy(valid)
        generated_owner = copy.deepcopy(pending)
        generated_owner.update({
            "id": "SEQ-GENERATED-OWNER",
            "claim_id": "generated-owner-claim",
            "owned_paths": [
                "docs/status/gpu-vellum-handoff.yaml",
                "docs/validation/gpu-handoff-provenance/receipt.json",
                "tools/agent-capabilities/contract-history.json",
                "inspect/src/control_generated_sibling.cpp",
            ],
        })
        generated_base["rows"].append(generated_owner)
        for regenerated_path in (
            "docs/status/gpu-vellum-handoff.yaml",
            "docs/validation/gpu-handoff-provenance/receipt.json",
            "tools/agent-capabilities/contract-history.json",
        ):
            transition_errors = validate_transition(
                generated_base, generated_base, [regenerated_path]
            )
            if transition_errors:
                raise AssertionError(
                    f"regenerated artifact was governed as an owned path: "
                    f"{regenerated_path}: {transition_errors}"
                )
        transition_errors = validate_transition(
            generated_base, generated_base, ["inspect/src/control_generated_sibling.cpp"]
        )
        if not any("not covered" in error for error in transition_errors):
            raise AssertionError(
                f"sibling of a regenerated artifact escaped the watch: "
                f"{transition_errors}"
            )

        mutation = copy.deepcopy(valid)
        rename_pending = copy.deepcopy(pending)
        rename_pending["id"] = "SEQ-RENAME-PENDING"
        rename_pending["owned_paths"] = ["docs/moved-command.cpp"]
        mutation["rows"].append(rename_pending)
        transition_errors = validate_transition(
            valid,
            mutation,
            ["core/timeline/src/command.cpp", "docs/moved-command.cpp"],
        )
        if not any("core/timeline/src/command.cpp" in error
                   for error in transition_errors):
            raise AssertionError(
                f"cross-boundary rename unexpectedly passed: {transition_errors}"
            )

        rename_root = root / "rename-diff-fixture"
        rename_root.mkdir()
        git(rename_root, "init", "-q", "-b", "main")
        git(rename_root, "config", "user.name", "Pulp Checker")
        git(rename_root, "config", "user.email", "checker@pulp.invalid")
        write(rename_root, "core/timeline/src/rename_me.cpp", "watched endpoint")
        git(rename_root, "add", ".")
        git(rename_root, "commit", "-q", "-m", "rename base")
        rename_base = git(rename_root, "rev-parse", "HEAD")
        (rename_root / "docs").mkdir()
        git(
            rename_root,
            "mv",
            "core/timeline/src/rename_me.cpp",
            "docs/renamed_out.cpp",
        )
        git(rename_root, "commit", "-q", "-m", "cross-boundary rename")
        _, changed_paths, _ = _load_base_transition(rename_root, rename_base)
        if set(changed_paths) != {
            "core/timeline/src/rename_me.cpp",
            "docs/renamed_out.cpp",
        }:
            raise AssertionError(f"rename endpoints were coalesced: {changed_paths}")
        for watched_path in (
            "examples/timeline-step-editor/main.cpp",
            ".agents/skills/timeline/references/commands.md",
            "core/view/src/custom_step_grid_adapter.cpp",
        ):
            if not is_sequencer_owned_path(watched_path):
                raise AssertionError(f"semantic watcher missed {watched_path}")
        # A generated input fragment named after a timeline test is accounting,
        # not a surface; the registration and the test source still are.
        if is_sequencer_owned_path("test/ctest_script_inputs/executables/pulp-test-timeline-journal.json"):
            raise AssertionError("a generated script-input fragment was treated as a sequencer surface")
        if not is_sequencer_owned_path("test/test_timeline_journal.cpp"):
            raise AssertionError("control: a timeline test source must stay sequencer-owned")
        # The same holds for an agent-capability record named after a timeline
        # or playback header: the header itself stays watched.
        for record in (
            "docs/status/agent-capability-surface/headers/pulp/timeline/model.hpp.json",
            "tools/agent-capabilities/fingerprints/pulp/playback/program.hpp.json",
        ):
            if is_sequencer_owned_path(record):
                raise AssertionError(f"a capability record was treated as a sequencer surface: {record}")
        if not is_sequencer_owned_path("core/timeline/include/pulp/timeline/model.hpp"):
            raise AssertionError("control: a timeline header must stay sequencer-owned")
        semantic_base = git(rename_root, "rev-parse", "HEAD")
        semantic_path = "core/state/include/pulp/state/new_control.hpp"
        write(rename_root, semantic_path, "class SequencerStateChannelAdapter {};")
        write(rename_root, "docs/status/sequencer-exposure.json", "{}\n")
        git(rename_root, "add", semantic_path, "docs/status/sequencer-exposure.json")
        git(rename_root, "commit", "-q", "-m", "cross-module sequencer semantics")
        semantic_head = git(rename_root, "rev-parse", "HEAD")
        (
            bootstrap_document,
            bootstrap_paths,
            bootstrap_load_errors,
            bootstrap_receipt,
        ) = _load_base_transition_with_receipt(rename_root, semantic_base)
        if bootstrap_document is not None or bootstrap_load_errors:
            raise AssertionError(
                f"proven absent-ledger bootstrap failed: {bootstrap_load_errors}"
            )
        if bootstrap_receipt.status != "available":
            raise AssertionError(
                f"bootstrap lost available comparison: {bootstrap_receipt}"
            )
        semantic_paths, semantic_errors = _semantic_added_paths(
            rename_root, semantic_base, bootstrap_paths, semantic_head
        )
        if semantic_errors or semantic_path not in semantic_paths:
            raise AssertionError(
                f"added-line semantic scan failed: {semantic_paths}, {semantic_errors}"
            )
        semantic_current = copy.deepcopy(valid)
        semantic_pending = copy.deepcopy(pending)
        semantic_pending["id"] = "SEQ-SEMANTIC-PENDING"
        semantic_pending["claim_id"] = "semantic-pending-claim"
        semantic_pending["owned_paths"] = [semantic_path]
        semantic_current["rows"].append(semantic_pending)
        transition_errors = validate_transition(
            valid,
            semantic_current,
            [semantic_path, "docs/status/sequencer-exposure.json"],
            semantic_added_paths={semantic_path},
        )
        if not any("requires a Sequencer-Exposure trailer" in error
                   for error in transition_errors):
            raise AssertionError(
                f"cross-module semantic change without trailer passed: {transition_errors}"
            )
        transition_errors = validate_transition(
            valid,
            semantic_current,
            [semantic_path, "docs/status/sequencer-exposure.json"],
            trailer_ids=["SEQ-SEMANTIC-PENDING"],
            semantic_added_paths={semantic_path},
        )
        if transition_errors:
            raise AssertionError(
                f"covered semantic change with trailer failed: {transition_errors}"
            )
        late_path = "core/state/include/pulp/state/late_control.hpp"
        write(rename_root, late_path, "class LateSequencerControl {};")
        git(rename_root, "add", late_path)
        git(
            rename_root, "commit", "-q", "-m",
            "late semantic\n\nSequencer-Exposure: SEQ-LATE",
        )
        _, frozen_paths, frozen_errors, frozen_receipt = (
            _load_base_transition_with_receipt(
                rename_root, semantic_base, bootstrap_receipt
            )
        )
        if frozen_errors or late_path in frozen_paths:
            raise AssertionError(
                f"base transition escaped frozen head: {frozen_paths}, {frozen_errors}"
            )
        if frozen_receipt.resolved_head != semantic_head:
            raise AssertionError(f"base transition re-resolved HEAD: {frozen_receipt}")
        pinned_paths, pinned_errors = _semantic_added_paths(
            rename_root, semantic_head, [late_path], semantic_head
        )
        if pinned_errors or pinned_paths:
            raise AssertionError(
                f"semantic scan escaped frozen head: {pinned_paths}, {pinned_errors}"
            )
        pinned_trailers, pinned_trailer_errors = _load_sequencer_trailers(
            rename_root, semantic_base, semantic_head
        )
        live_trailers, live_trailer_errors = _load_sequencer_trailers(
            rename_root, semantic_base
        )
        if pinned_trailer_errors or live_trailer_errors:
            raise AssertionError(
                f"trailer range failed: {pinned_trailer_errors}, {live_trailer_errors}"
            )
        if "SEQ-LATE" in pinned_trailers or "SEQ-LATE" not in live_trailers:
            raise AssertionError(
                f"trailer scan escaped frozen head: {pinned_trailers}, {live_trailers}"
            )
        shutil.rmtree(rename_root)

        mutation = copy.deepcopy(valid)
        mutation["rows"] = mutation["rows"][1:]
        transition_errors = validate_transition(
            valid, mutation, ["docs/status/sequencer-exposure.json"]
        )
        if not any("lacks a newly added pending tombstone" in error
                   for error in transition_errors):
            raise AssertionError(f"row removal mutation unexpectedly passed: {transition_errors}")

        removal = copy.deepcopy(mutation)
        removal["tombstones"] = [{
            "id": "SEQ-OFFLINE",
            "delivery_state": "pending",
            "claim_id": "remove-seq-offline",
            "owned_paths": valid["rows"][0]["owned_paths"],
            "rationale": "Pending protected removal.",
        }]
        removal_errors = validate_document(removal, root)
        removal_errors.extend(
            validate_transition(
                valid, removal, ["docs/status/sequencer-exposure.json"]
            )
        )
        if removal_errors:
            raise AssertionError(f"valid pending tombstone removal failed: {removal_errors}")

        promoted = copy.deepcopy(removal)
        write(
            root,
            "docs/status/sequencer-exposure.json",
            json.dumps(removal, indent=2) + "\n",
        )
        git(root, "add", "docs/status/sequencer-exposure.json")
        git(root, "commit", "-q", "-m", "pending removal transaction")
        removal_merge = git(root, "rev-parse", "HEAD")
        promoted["tombstones"][0]["delivery_state"] = "released"
        promoted["tombstones"][0]["removed_in_merge"] = removal_merge
        promotion_errors = validate_document(promoted, root)
        promotion_errors.extend(
            validate_transition(
                removal, promoted, ["docs/status/sequencer-exposure.json"]
            )
        )
        promotion_errors.extend(validate_tombstone_provenance(promoted, root))
        if promotion_errors:
            raise AssertionError(f"valid tombstone promotion failed: {promotion_errors}")

        stale_removal = copy.deepcopy(promoted)
        stale_removal["tombstones"][0]["removed_in_merge"] = merge_sha
        tombstone_errors = validate_tombstone_provenance(stale_removal, root)
        if not any("removal snapshot" in error for error in tombstone_errors):
            raise AssertionError(
                f"pre-removal ancestor unexpectedly proved removal: {tombstone_errors}"
            )

        changed_published = copy.deepcopy(promoted)
        changed_published["tombstones"][0]["rationale"] = "Rewritten history."
        transition_errors = validate_transition(
            promoted,
            changed_published,
            ["docs/status/sequencer-exposure.json"],
        )
        if not any("published tombstone changed" in error for error in transition_errors):
            raise AssertionError(
                f"published tombstone rewrite unexpectedly passed: {transition_errors}"
            )

    # The shipped ledger must not annex a shared registration manifest. Every
    # slice that registers a skill appends to skill_path_map.json, so a row that
    # owns it whole makes the gate reject unrelated work; a row that only proves
    # its own lines there lists it as evidence, which is how these manifests are
    # already governed. The control is the real ledger rather than a fixture,
    # because the failure mode is a row landing in the checked-in file.
    shipped_ledger = json.loads(
        (Path(__file__).resolve().parents[2] / "docs/status/sequencer-exposure.json")
        .read_text(encoding="utf-8")
    )
    watched = _exclusively_owned_paths(shipped_ledger, shipped_ledger)
    if not watched:
        raise AssertionError(
            "shipped ledger watched no path at all; the annexation control is blind"
        )
    # Asserting these are merely unwatched would now be tautological, because
    # the exclusion guarantees it however the ledger is written. The invariant
    # with teeth is that no row DECLARES one: a declaration the watch ignores
    # is a false ownership record, so check the declarations themselves.
    declared = _declared_owners(shipped_ledger)
    annexed_registries = sorted(SHARED_REGISTRY_PATHS & set(declared))
    if annexed_registries:
        raise AssertionError(
            "shipped ledger annexes a shared registry, so every unrelated PR "
            "touching it fails this gate; list it as evidence instead of "
            f"owned_paths: {annexed_registries}"
        )
    if not declared:
        raise AssertionError(
            "shipped ledger declared no owned path at all; the annexation "
            "control is blind"
        )

    # ── A shared registry is unwatchable, and annexing one is rejected ───────
    # The deadlock this prevents: the Vellum freeze gate compels every skill
    # author to classify their skill in the tooling disposition inventory,
    # while a single pending row that annexed the same file made this gate
    # reject that very edit. Two required gates demanding opposite things has
    # no bypass trailer, so the carve-out has to live in the watch itself.
    registry_path = "docs/status/pulp-tooling-disposition.json"
    ordinary_path = "docs/status/watched-sample-artifact.json"
    annexing = copy.deepcopy(valid)
    annexing["rows"][0]["owned_paths"] = [registry_path, ordinary_path]
    annexed_watch = _exclusively_owned_paths(annexing, annexing)
    if registry_path in annexed_watch:
        raise AssertionError(
            "a shared registry stayed watched while exactly one row declared "
            "it, so the skill-addition deadlock can recur"
        )
    # CONTROL: the single-owner rule still watches an ordinary path declared by
    # the same row, so the carve-out narrowed the registry and nothing else.
    if ordinary_path not in annexed_watch:
        raise AssertionError(
            "the carve-out unwatched an ordinary exclusively-owned path, so it "
            f"is too broad to tell a registry from a real annexation: {annexed_watch}"
        )
    _CHECK_TALLY["clean"] += 1

    registry_change = validate_transition(annexing, annexing, [registry_path])
    if any(registry_path in error for error in registry_change):
        raise AssertionError(
            f"a shared-registry edit still demanded a ledger row: {registry_change}"
        )
    _CHECK_TALLY["clean"] += 1
    # CONTROL: an unauthorized edit to an ordinary exclusively-owned path is
    # still rejected. A carve-out that swallowed this would leave a genuinely
    # owned surface unwatched, which is worse than the deadlock it removes.
    ordinary_change = validate_transition(annexing, annexing, [ordinary_path])
    if not any(ordinary_path in error for error in ordinary_change):
        raise AssertionError(
            "control: an unauthorized edit to an exclusively-owned path passed, "
            f"so the watch is not measuring anything: {ordinary_change}"
        )
    _CHECK_TALLY["calibrated"] += 1

    # Declaring a shared registry is rejected when the row is authored, with the
    # remedy named, so a re-annexation fails loudly instead of being silently
    # void. A recorded claim the watch ignores is a false ownership record.
    checkout_root = Path(__file__).resolve().parents[2]
    annex_errors = validate_document(annexing, checkout_root)
    if not any(
        "cannot be exclusively owned" in error and registry_path in error
        for error in annex_errors
    ):
        raise AssertionError(
            f"annexing a shared registry was accepted by the validator: {annex_errors}"
        )
    _CHECK_TALLY["calibrated"] += 1

    annexing_tombstone = copy.deepcopy(valid)
    annexing_tombstone["tombstones"] = [
        {
            "id": "retired-registry-annexation",
            "delivery_state": "pending",
            "claim_id": "4f1c0f6e-6f2a-4a0e-9a4a-2a7c1c2d3e4f",
            "owned_paths": [registry_path],
            "rationale": "A tombstone may not annex a shared registry either.",
        }
    ]
    tombstone_errors = validate_document(annexing_tombstone, checkout_root)
    if not any(
        "cannot be exclusively owned" in error and registry_path in error
        for error in tombstone_errors
    ):
        raise AssertionError(
            "a tombstone annexed a shared registry and was accepted: "
            f"{tombstone_errors}"
        )
    _CHECK_TALLY["calibrated"] += 1

    # ── A guide the config-doc gate maps cannot be owned ─────────────────────
    # config_doc_check.py makes every change to a mapped CI/release config also
    # edit one of the guides its map names. A row that owned one such guide was
    # its only owner, so every PR changing that config failed this gate unless
    # it carried a ledger row. The map decides which guides are refused.
    def config_doc_errors(document: dict, at: Path) -> list[str]:
        return [error for error in validate_document(document, at)
                if "config-doc gate maps" in error or "config-doc map" in error]

    fixture_guide = "docs/guides/fixture-config-guide.md"
    with tempfile.TemporaryDirectory(prefix="pulp-config-doc-guide-") as guide_directory:
        guide_root = Path(guide_directory)
        fixture_map = guide_root / "tools/scripts/config_doc_map.json"
        owning_guide = copy.deepcopy(valid)
        owning_guide["rows"][0]["owned_paths"] = [
            *valid["rows"][0]["owned_paths"], fixture_guide
        ]
        # CONTROL: without a map, the same row is clean, so the refusal below comes
        # from the map and not from the path's shape.
        if config_doc_errors(owning_guide, guide_root):
            raise AssertionError("a guide was refused with no config-doc map present")
        # The owned guide sits in the SECOND entry, so a reader that stops at
        # the first entry is caught.
        write(guide_root, "tools/scripts/config_doc_map.json", json.dumps({"entries": [
            {"paths": ["other.yml"], "docs": ["docs/guides/other-guide.md"], "why": "fixture"},
            {"paths": ["fixture.yml"], "docs": [fixture_guide], "why": "fixture"},
        ]}))
        planted = config_doc_errors(owning_guide, guide_root)
        if not any(fixture_guide in error and "owned_paths" in error for error in planted):
            raise AssertionError(f"a row owning a mapped guide was accepted: {planted}")
        _CHECK_TALLY["calibrated"] += 1

        owning_guide_tombstone = copy.deepcopy(valid)
        owning_guide_tombstone["tombstones"] = [
            {
                "id": "retired-guide-annexation",
                "delivery_state": "pending",
                "claim_id": "0c6a2e2b-8b1f-4c41-9d0e-3f3c6a1d2b7e",
                "owned_paths": [fixture_guide],
                "rationale": "A tombstone may not own a mapped guide either.",
            }
        ]
        tombstone_refusals = config_doc_errors(owning_guide_tombstone, guide_root)
        if not any(fixture_guide in error for error in tombstone_refusals):
            raise AssertionError("a tombstone owning a mapped guide was accepted")
        _CHECK_TALLY["calibrated"] += 1
        # CONTROL: the valid fixture, which owns no mapped guide, stays clean with
        # the map present.
        if config_doc_errors(valid, guide_root):
            raise AssertionError("the map refused a row that owns no mapped guide")
        # A map that names no guide is an error, not a refusal of nothing.
        for empty in ({"entries": []}, {"entries": [{"paths": ["x.yml"], "docs": [], "why": "x"}]}):
            fixture_map.write_text(json.dumps(empty), encoding="utf-8")
            empty_map = config_doc_errors(valid, guide_root)
            if not any("config-doc map names no guide" in error for error in empty_map):
                raise AssertionError(f"an empty config-doc map was accepted: {empty} {empty_map}")
        _CHECK_TALLY["calibrated"] += 1
        fixture_map.write_text("{not json", encoding="utf-8")
        unreadable_map = config_doc_errors(valid, guide_root)
        if not any("unreadable config-doc map" in error for error in unreadable_map):
            raise AssertionError("an unreadable config-doc map was read as no mapped guide")
        _CHECK_TALLY["calibrated"] += 1
        fixture_map.unlink()

    # The checked-in map refuses its own guides, and no shipped row or
    # tombstone owns one. The real map and ledger are the control, because the
    # failure mode is a row landing in the checked-in tree. The expected guides
    # are read from the raw map here, not through config_doc_targets(): a set
    # taken from the function under test would shrink with its bug.
    raw_entries = json.loads(
        (checkout_root / "tools/scripts/config_doc_map.json").read_text(encoding="utf-8")
    )["entries"]
    mapped_guides = {doc for entry in raw_entries for doc in entry["docs"]}
    entry_docs = [set(entry["docs"]) for entry in raw_entries]
    distinct_entries = sum(
        1 for index, docs in enumerate(entry_docs)
        if docs - set().union(*entry_docs[:index], *entry_docs[index + 1:])
    )
    if distinct_entries < 2:
        raise AssertionError(
            "the real map has fewer than two entries naming a guide no other entry "
            "names, so the loop below cannot catch a first-entry-only reader"
        )
    _, map_errors = config_doc_targets(checkout_root)
    if map_errors:
        raise AssertionError(f"the checked-in config-doc map is unreadable: {map_errors}")
    shipped_rows, _, load_errors = load_ledger_from_worktree(checkout_root)
    if load_errors or not shipped_rows or not shipped_rows["rows"]:
        raise AssertionError(f"shipped ledger did not load: {load_errors}")
    owned_guides = sorted(
        (entry["id"], path)
        for entry in [*shipped_rows["rows"], *shipped_rows["tombstones"]]
        for path in entry.get("owned_paths", [])
        if path in mapped_guides
    )
    if owned_guides:
        raise AssertionError(f"shipped ledger owns config-doc guides: {owned_guides}")
    # Every guide the checked-in map names is refused, not only the first.
    for real_guide in sorted(mapped_guides):
        owning_real = copy.deepcopy(valid)
        owning_real["rows"][0]["owned_paths"] = [*valid["rows"][0]["owned_paths"], real_guide]
        if not any(real_guide in error for error in config_doc_errors(owning_real, checkout_root)):
            raise AssertionError(f"the checked-in map did not refuse its own guide {real_guide}")
    _CHECK_TALLY["calibrated"] += 1

    # ── The ledger is carried as one file per row ────────────────────────────
    # A single document has one append point, so two branches that each add a
    # row rewrite the same bytes and conflict with EACH OTHER while each merges
    # cleanly against main. These controls prove the split layout removes that,
    # and prove the assembler refuses every way two files could disagree about
    # what the ledger says.
    with tempfile.TemporaryDirectory() as split_directory:
        split_root = Path(split_directory)
        document = fixture(split_root, SHA_A, SHA_B)
        header = {key: document[key] for key in ("schema_version", "ledger_id", "audit")}
        rows = document["rows"]
        row_id = rows[0]["id"]

        whole = json.dumps(document)
        assembled, origins, assembly_errors = assemble_ledger([(LEDGER_PATH, whole)])
        if assembly_errors or assembled != document:
            raise AssertionError(f"single-document assembly drifted: {assembly_errors}")
        if origins.get("document") != LEDGER_PATH:
            raise AssertionError(f"single-document origin lost: {origins}")

        split_fragments = [
            (LEDGER_HEADER_PATH, json.dumps(header)),
            *((f"{LEDGER_ROWS_DIR}/{row['id']}.json", json.dumps(row)) for row in rows),
            *(
                (f"{LEDGER_TOMBSTONES_DIR}/{stone['id']}.json", json.dumps(stone))
                for stone in document["tombstones"]
            ),
        ]
        split, split_origins, split_errors = assemble_ledger(split_fragments)
        if split_errors:
            raise AssertionError(f"split assembly failed: {split_errors}")
        # A directory has no inherent order, so equivalence is by identity, not
        # by position: the same header and the same set of rows and tombstones.
        if not same_ledger(split, document):
            raise AssertionError("split layout did not assemble to the same ledger")
        split_row_positions = {
            position for position, source in split_origins.items()
            if source == f"{LEDGER_ROWS_DIR}/{row_id}.json"
        }
        if len(split_row_positions) != 1:
            raise AssertionError(f"split origin lost: {split_origins}")
        split_document_errors = validate_document(split, split_root)
        if split_document_errors:
            raise AssertionError(f"assembled split ledger failed schema: {split_document_errors}")

        def assembly_red(name: str, fragments: list[tuple[str, str]], expected: str) -> None:
            _, _, errors = assemble_ledger(fragments)
            if not errors:
                raise AssertionError(f"{name}: assembly unexpectedly passed")
            if expected not in "\n".join(errors):
                raise AssertionError(f"{name}: expected {expected!r}, got {errors}")
            _CHECK_TALLY["calibrated"] += 1

        assembly_red(
            "a row file named for a different row was rejected",
            [
                (LEDGER_HEADER_PATH, json.dumps(header)),
                (f"{LEDGER_ROWS_DIR}/not-that-row.json", json.dumps(rows[0])),
            ],
            "a ledger file is named for the row it carries",
        )
        assembly_red(
            "the same row carried by both forms was rejected",
            [(LEDGER_PATH, whole), (f"{LEDGER_ROWS_DIR}/{row_id}.json", json.dumps(rows[0]))],
            f"{row_id!r} is carried by both",
        )
        assembly_red(
            "two ledger headers were rejected",
            [(LEDGER_PATH, whole), (LEDGER_HEADER_PATH, json.dumps(header))],
            "both carry the ledger header",
        )
        assembly_red(
            "a header carrying rows was rejected",
            [
                (LEDGER_HEADER_PATH, json.dumps({**header, "rows": rows})),
                (f"{LEDGER_ROWS_DIR}/{row_id}.json", json.dumps(rows[0])),
            ],
            "must not carry rows",
        )
        assembly_red(
            "a stray file under the ledger directory was rejected",
            [
                (LEDGER_HEADER_PATH, json.dumps(header)),
                (f"{LEDGER_ROWS_DIR}/{row_id}.json", json.dumps(rows[0])),
                ("docs/status/sequencer-exposure/notes.json", "{}"),
            ],
            "is not a ledger file",
        )
        assembly_red(
            "a row file that is not an object was rejected",
            [
                (LEDGER_HEADER_PATH, json.dumps(header)),
                (f"{LEDGER_ROWS_DIR}/{row_id}.json", "[]"),
            ],
            "must contain a JSON object",
        )
        assembly_red(
            "an unreadable row file was rejected",
            [
                (LEDGER_HEADER_PATH, json.dumps(header)),
                (f"{LEDGER_ROWS_DIR}/{row_id}.json", "{not json"),
            ],
            "is invalid JSON",
        )
        assembly_red("a ledger with no files at all was rejected", [], "neither")

        # The ledger records what a change exposes; it is never itself a
        # sequencer surface, in either form.
        for ledger_path in (
            LEDGER_PATH, LEDGER_HEADER_PATH,
            f"{LEDGER_ROWS_DIR}/{row_id}.json",
            f"{LEDGER_TOMBSTONES_DIR}/{row_id}.json",
        ):
            if not is_ledger_path(ledger_path):
                raise AssertionError(f"ledger path not recognised: {ledger_path}")
        # Control: a neighbouring status document is NOT the ledger, so the
        # predicate is discriminating rather than always true.
        for foreign in ("docs/status/sequencer-exposure-notes.json", "docs/status/other.json"):
            if is_ledger_path(foreign):
                raise AssertionError(f"ledger predicate swallowed {foreign}")

        # Adding a row as its own file does not itself demand a row covering it.
        added_row = copy.deepcopy(rows[0])
        added_row["id"] = "freshly-split-row"
        widened = copy.deepcopy(document)
        widened["rows"].append(added_row)
        ledger_only = validate_transition(
            document, widened,
            [f"{LEDGER_ROWS_DIR}/freshly-split-row.json", LEDGER_HEADER_PATH],
        )
        if ledger_only:
            raise AssertionError(f"ledger files demanded their own coverage: {ledger_only}")
        # Control: a real sequencer path in the same transition still does.
        uncovered = validate_transition(
            document, widened,
            [f"{LEDGER_ROWS_DIR}/freshly-split-row.json", "core/timeline/src/unowned.cpp"],
        )
        if not any("not covered by an added or materially changed" in error
                   for error in uncovered):
            raise AssertionError(f"coverage control did not fire: {uncovered}")

    # ── Two branches adding different rows must not conflict ─────────────────
    with tempfile.TemporaryDirectory() as conflict_directory:
        conflict_root = Path(conflict_directory)
        base_document = fixture(conflict_root, SHA_A, SHA_B)
        base_header = {
            key: base_document[key] for key in ("schema_version", "ledger_id", "audit")
        }
        base_rows = base_document["rows"]

        def branch_row(source_row: dict, new_id: str) -> dict:
            clone = copy.deepcopy(source_row)
            clone["id"] = new_id
            clone["claim_id"] = f"claim-{new_id}"
            return clone

        alpha = branch_row(base_rows[0], "branch-alpha-row")
        beta = branch_row(base_rows[0], "branch-beta-row")

        def merge_conflicts(root: Path, left: str, right: str) -> bool:
            merged = subprocess.run(
                ["git", "-C", str(root), "merge-tree", "--write-tree", left, right],
                check=False, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            return merged.returncode != 0

        def build_lane(root: Path, seed: dict) -> None:
            write(root, "seed.txt", "lane seed")
            for path, text in seed.items():
                write(root, path, text)
            git(root, "init", "-q", "-b", "main")
            git(root, "config", "user.name", "Pulp Checker")
            git(root, "config", "user.email", "checker@pulp.invalid")
            git(root, "add", ".")
            git(root, "commit", "-q", "-m", "lane base")

        # The split lane: each branch adds its own file.
        split_lane = conflict_root / "split-lane"
        split_lane.mkdir()
        build_lane(split_lane, {
            LEDGER_HEADER_PATH: json.dumps(base_header, indent=2) + "\n",
            **{
                f"{LEDGER_ROWS_DIR}/{row['id']}.json": json.dumps(row, indent=2) + "\n"
                for row in base_rows
            },
        })
        for branch, row in (("alpha", alpha), ("beta", beta)):
            git(split_lane, "checkout", "-q", "-b", branch, "main")
            write(
                split_lane, f"{LEDGER_ROWS_DIR}/{row['id']}.json",
                json.dumps(row, indent=2) + "\n",
            )
            git(split_lane, "add", f"{LEDGER_ROWS_DIR}/{row['id']}.json")
            git(split_lane, "commit", "-q", "-m", f"add {row['id']}")
        for branch in ("alpha", "beta"):
            if merge_conflicts(split_lane, branch, "main"):
                raise AssertionError(f"{branch} unexpectedly conflicted with main")
        if merge_conflicts(split_lane, "alpha", "beta"):
            raise AssertionError(
                "two branches adding different rows still conflicted with each other"
            )
        _CHECK_TALLY["clean"] += 1  # two branches adding different rows merge without conflict

        # Control: the identical pair of rows appended to ONE document. If this
        # does not conflict the instrument is measuring nothing and the clean
        # result above proves nothing either.
        whole_lane = conflict_root / "whole-lane"
        whole_lane.mkdir()
        build_lane(whole_lane, {LEDGER_PATH: json.dumps(base_document, indent=2) + "\n"})
        for branch, row in (("alpha", alpha), ("beta", beta)):
            git(whole_lane, "checkout", "-q", "-b", branch, "main")
            appended = copy.deepcopy(base_document)
            appended["rows"].append(row)
            write(whole_lane, LEDGER_PATH, json.dumps(appended, indent=2) + "\n")
            git(whole_lane, "add", LEDGER_PATH)
            git(whole_lane, "commit", "-q", "-m", f"append {row['id']}")
        for branch in ("alpha", "beta"):
            if merge_conflicts(whole_lane, branch, "main"):
                raise AssertionError(f"{branch} unexpectedly conflicted with main in the control")
        if not merge_conflicts(whole_lane, "alpha", "beta"):
            raise AssertionError(
                "control: the same two rows appended to one document did NOT conflict, so "
                "the conflict-free result above measures nothing"
            )
        _CHECK_TALLY["calibrated"] += 1  # control: the same two rows appended to one document conflicted

        # History is immutable, so the checker reads both forms at a revision
        # forever, not only during the migration.
        git(split_lane, "checkout", "-q", "main")
        comparison = resolve_git_comparison(split_lane, "main", "main", source="selftest")
        historical, _, historical_errors, receipt = _read_ledger_at_anchor(
            split_lane, comparison
        )
        if historical_errors or receipt.status != "available":
            raise AssertionError(
                f"split layout unreadable from history: {historical_errors} {receipt}"
            )
        if not same_ledger(historical, base_document):
            raise AssertionError("split layout assembled differently out of git history")
        worktree, _, worktree_errors = load_ledger_from_worktree(split_lane)
        if worktree_errors or not same_ledger(worktree, base_document):
            raise AssertionError(f"worktree read drifted from history: {worktree_errors}")

    # A mechanical version rewrite of a declared artifact is not an exposure
    # decision, so it must not demand a ledger row -- but the exemption is
    # scoped to the DIFF, not the path, and the controls below are what prove
    # that. Without the second and third, this would be indistinguishable from
    # quietly un-watching the file.
    with tempfile.TemporaryDirectory() as mechanical_tmp:
        mech_root = Path(mechanical_tmp)
        git(mech_root, "init", "-q")
        git(mech_root, "config", "user.email", "selftest@example.com")
        git(mech_root, "config", "user.name", "selftest")
        mech_path = "docs/status/pulp-tooling-disposition.json"
        write(mech_root, mech_path, json.dumps(
            {"entries": {"plugin_registrations": [
                {"name": "claude-plugin:pulp", "disposition": "pulp-owned",
                 "version": "0.457.3", "catalog_version": "0.457.3"}]}},
            indent=2) + "\n")
        git(mech_root, "add", mech_path)
        git(mech_root, "commit", "-q", "-m", "seed disposition map")
        mech_base = git(mech_root, "rev-parse", "HEAD").strip()

        # 1. version-only rewrite -> recognised as mechanical
        write(mech_root, mech_path, json.dumps(
            {"entries": {"plugin_registrations": [
                {"name": "claude-plugin:pulp", "disposition": "pulp-owned",
                 "version": "0.457.4", "catalog_version": "0.457.4"}]}},
            indent=2) + "\n")
        git(mech_root, "add", mech_path)
        git(mech_root, "commit", "-q", "-m", "bump versions")
        mech_paths, mech_errors = _mechanical_version_paths(
            mech_root, mech_base, [mech_path], "HEAD"
        )
        if mech_errors or mech_path not in mech_paths:
            raise AssertionError(
                f"version-only rewrite not recognised as mechanical: {mech_paths}, {mech_errors}"
            )
        _CHECK_TALLY["clean"] += 1

        # 2. CONTROL: a non-version edit to the SAME file must NOT be mechanical.
        #    Without this, test 1 would also pass if the path were simply
        #    exempted outright, which is the bug this design avoids.
        nonver_base = git(mech_root, "rev-parse", "HEAD").strip()
        write(mech_root, mech_path, json.dumps(
            {"entries": {"plugin_registrations": [
                {"name": "claude-plugin:pulp", "disposition": "candidate-shared-later",
                 "version": "0.457.4", "catalog_version": "0.457.4"}]}},
            indent=2) + "\n")
        git(mech_root, "add", mech_path)
        git(mech_root, "commit", "-q", "-m", "change a disposition")
        nonver_paths, nonver_errors = _mechanical_version_paths(
            mech_root, nonver_base, [mech_path], "HEAD"
        )
        if nonver_errors or mech_path in nonver_paths:
            raise AssertionError(
                "control: a disposition change was treated as a mechanical version "
                f"rewrite, so the exemption is not diff-scoped: {nonver_paths}"
            )
        _CHECK_TALLY["calibrated"] += 1

        # Workflow action refs are mechanical per path, regardless of author.
        workflow_path = ".github/workflows/timeline-fuzz.yml"
        write(mech_root, workflow_path, "jobs:\n  test:\n    steps:\n      - uses: actions/checkout@v4\n")
        git(mech_root, "add", workflow_path)
        git(mech_root, "commit", "-q", "-m", "seed workflow")
        workflow_base = git(mech_root, "rev-parse", "HEAD").strip()
        write(mech_root, workflow_path, "jobs:\n  test:\n    steps:\n      - uses: actions/checkout@v5\n")
        git(mech_root, "add", workflow_path)
        git(mech_root, "commit", "-q", "-m", "workflow action bump")
        action_paths, action_errors = _mechanical_workflow_paths(
            mech_root, workflow_base, [workflow_path], "HEAD"
        )
        if action_errors or workflow_path not in action_paths:
            raise AssertionError(
                f"uses-only sequencer workflow was not mechanical: {action_paths}, {action_errors}"
            )
        _CHECK_TALLY["clean"] += 1

        # CONTROL: a run change in the same workflow remains sequencer-owned.
        run_base = git(mech_root, "rev-parse", "HEAD").strip()
        write(mech_root, workflow_path, "jobs:\n  test:\n    steps:\n      - uses: actions/checkout@v4\n      - run: ctest\n")
        git(mech_root, "add", workflow_path)
        git(mech_root, "commit", "-q", "-m", "workflow run change")
        run_paths, run_errors = _mechanical_workflow_paths(
            mech_root, run_base, [workflow_path], "HEAD"
        )
        if run_errors or workflow_path in run_paths:
            raise AssertionError(
                f"control: run change was treated as mechanical: {run_paths}, {run_errors}"
            )
        _CHECK_TALLY["calibrated"] += 1

        # 3. CONTROL: an undeclared path is never mechanical, however it changes.
        other = "docs/status/some-other-artifact.json"
        other_base = git(mech_root, "rev-parse", "HEAD").strip()
        write(mech_root, other, '{\n  "version": "1.0.1"\n}\n')
        git(mech_root, "add", other)
        git(mech_root, "commit", "-q", "-m", "undeclared artifact")
        other_paths, _ = _mechanical_version_paths(
            mech_root, other_base, [other], "HEAD"
        )
        if other in other_paths:
            raise AssertionError(
                "control: an undeclared path was exempted, so the map is not consulted"
            )
        _CHECK_TALLY["calibrated"] += 1

    # The watch itself: a watched path stays red unless the transition is
    # mechanical, and goes green when it is.
    mech_current = copy.deepcopy(valid)
    # Any ordinary exclusively-owned path stands in here: the subject is the
    # mechanical exemption inside validate_transition, not one production entry.
    # Naming a real artifact made this control depend on that file staying
    # watchable, which it is not once a shared inventory is de-annexed.
    watched_path = "docs/status/watched-sample-artifact.json"
    mech_current["rows"][0]["owned_paths"] = [watched_path]
    mech_base_doc = copy.deepcopy(mech_current)
    red = validate_transition(
        mech_base_doc, mech_current, [watched_path], mechanical_version_paths=set()
    )
    if not any(watched_path in error for error in red):
        raise AssertionError(
            f"control: a watched path changed with no covering row passed: {red}"
        )
    green = validate_transition(
        mech_base_doc, mech_current, [watched_path],
        mechanical_version_paths={watched_path},
    )
    if any(watched_path in error for error in green):
        raise AssertionError(
            f"a mechanical version rewrite still demanded a ledger row: {green}"
        )

    # A uses-only change in a sequencer-owned workflow is mechanical per path,
    # while a run change in the same file still requires transition coverage.
    sequencer_workflow = ".github/workflows/timeline-fuzz.yml"
    workflow_green = validate_transition(
        mech_base_doc, mech_current, [sequencer_workflow],
        mechanical_version_paths={sequencer_workflow},
    )
    if any(sequencer_workflow in error for error in workflow_green):
        raise AssertionError(
            f"a uses-only sequencer workflow still demanded a ledger row: {workflow_green}"
        )
    workflow_red = validate_transition(
        mech_base_doc, mech_current, [sequencer_workflow],
        mechanical_version_paths=set(),
    )
    if not any(sequencer_workflow in error for error in workflow_red):
        raise AssertionError(
            "control: a run change in a sequencer workflow was not exposed"
        )
    _CHECK_TALLY["clean"] += 1
    _CHECK_TALLY["calibrated"] += 1

    print(
        "sequencer exposure checker selftest: OK "
        f"({_CHECK_TALLY['clean']} clean checks, "
        f"{_CHECK_TALLY['calibrated']} calibrated failures)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
