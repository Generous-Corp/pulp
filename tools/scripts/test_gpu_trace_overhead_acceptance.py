#!/usr/bin/env python3

import contextlib
import importlib.util
import copy
import json
import os
import py_compile
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import git_read_memo


SCRIPT = Path(__file__).with_name("gpu_trace_overhead_acceptance.py")
ROOT = SCRIPT.resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("gpu_trace_overhead_acceptance", SCRIPT)
assert SPEC and SPEC.loader
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)
darwin_mutation_proof = unittest.skipUnless(
    sys.platform == "darwin", "requires macOS kqueue/renameatx_np mutation proof"
)


def _connected_git_history():
    """Load the shallow-history guard directly, as this suite loads its subject."""

    path = Path(__file__).resolve().parent / "connected_git_history.py"
    spec = importlib.util.spec_from_file_location("connected_git_history", path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def setUpModule() -> None:
    """Fail loudly on a truncated checkout; never report a skip.

    This suite loads its subject with ``spec_from_file_location``, so the guard
    inside that module's ``main()`` never runs here. Without this hook the suite
    would report a pass built on history the checkout does not have. Raising --
    rather than skipping -- is the point: a raise in ``setUpModule`` yields
    ``FAILED (errors=1)`` and a nonzero exit, and a skip would read as success.
    """

    _connected_git_history().require_connected_history(
        ROOT, "the GPU trace overhead acceptance selftest"
    )
    _start_git_memo()



_GIT_MEMO = contextlib.ExitStack()
_GIT_MEMO_STATS = None


def _start_git_memo() -> None:
    global _GIT_MEMO_STATS
    _GIT_MEMO_STATS = _GIT_MEMO.enter_context(git_read_memo.memoized_git_reads())


def tearDownModule() -> None:
    _GIT_MEMO.close()
    # The memo must have answered something, or it is not what makes this fast.
    if _GIT_MEMO_STATS is not None and _GIT_MEMO_STATS.hits == 0:
        raise AssertionError(f"git read memo was never consulted: {_GIT_MEMO_STATS}")


class DescriptorLimitWithoutResourceTests(unittest.TestCase):
    """Windows has no ``resource`` module; the script must still load there."""

    def test_loads_without_resource_and_bounds_by_the_crt_table(self) -> None:
        with mock.patch.dict(sys.modules, {"resource": None}):
            spec = importlib.util.spec_from_file_location(
                "gpu_trace_overhead_acceptance_without_resource", SCRIPT
            )
            assert spec and spec.loader
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        self.assertIsNone(module.resource)
        module._raise_descriptor_limit(module._WINDOWS_CRT_DESCRIPTOR_LIMIT)
        with self.assertRaisesRegex(ValueError, "descriptor limit"):
            module._raise_descriptor_limit(module._WINDOWS_CRT_DESCRIPTOR_LIMIT + 1)


def _alternate_history_pin(window: list[dict]) -> str:
    """A later rolling base inside window that still leaves revisions after it.

    (len - 1) // 2 rather than len // 2: a two-revision window must not pin
    its last revision, which leaves nothing to walk.
    """
    return window[(len(window) - 1) // 2]["revision"]


class GpuTraceOverheadAcceptanceTests(unittest.TestCase):
    def bound_receipt(self):
        head = MODULE.subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, check=True,
            capture_output=True, text=True,
        ).stdout.strip()
        trace = ROOT / "test/fixtures/perfetto-gpu/first-frame-pipeline-upload-stall.pftrace"
        binding = MODULE.source_binding(ROOT, head, trace)
        return {
            "source_revision": head,
            "integration_head": binding["integration_head"],
            "source_blobs": binding["source_blobs"],
            "executing_source_identity": MODULE.executing_checkout_source_identity(
                ROOT, head
            ),
            "artifacts": {"trace": {
                "role": "repository/test/fixtures/perfetto-gpu/"
                        "first-frame-pipeline-upload-stall.pftrace"
            }},
        }

    def human_review_document(self, trace_digest="1" * 64):
        return {
            "schema": MODULE.HUMAN_REVIEW_SCHEMA,
            "question": "gpu-startup",
            "artifact_sha256": trace_digest,
            "review_authority": {
                "kind": "independent-human-same-artifact-review",
                "reviewer_kind": "human",
                "reviewer": "Daniel Raffel",
                "git_commit_author": "Daniel Raffel <daniel@example.com>",
                "attestation": (
                    "I directly inspected this exact trace in Perfetto UI and "
                    "recorded the visible spans below."
                ),
            },
            "reviewed_utc": "2026-08-28T05:34:54Z",
            "ui_revision": "v58.3-11fbaed8",
            "delivery": "official localhost embedding protocol",
            "observed_spans": [
                {
                    "name": "gpu_pipeline_prepare", "duration_ns": 1_800_000,
                    "gpu_evidence_id": "44444444444444444444444444444444",
                    "frame_index": 0, "sequence": 1, "health_state": "healthy",
                },
                {
                    "name": "gpu_resource_upload", "duration_ns": 900_000,
                    "gpu_evidence_id": "44444444444444444444444444444444",
                    "frame_index": 0, "sequence": 2, "health_state": "healthy",
                },
            ],
        }

    @staticmethod
    def semantic_result():
        return {
            "contributors": [
                {
                    "stage": "pipeline-prepare", "duration_ns": 1_800_000,
                    "evidence_id": "44444444444444444444444444444444",
                    "frame_index": 0, "sequence": 1, "health_state": "healthy",
                },
                {
                    "stage": "resource-upload", "duration_ns": 900_000,
                    "evidence_id": "44444444444444444444444444444444",
                    "frame_index": 0, "sequence": 2, "health_state": "healthy",
                },
            ]
        }

    def test_validates_dedicated_human_review_for_same_startup_trace(self):
        document = self.human_review_document()
        result = MODULE.validate_independent_human_review_document(
            document, question="gpu-startup", trace_sha256="1" * 64,
            semantic_result=self.semantic_result(),
        )
        self.assertEqual(result, document)

    def test_human_review_schema_is_closed_and_matches_valid_document(self):
        schema = json.loads(MODULE.HUMAN_REVIEW_SCHEMA_PATH.read_text(encoding="utf-8"))
        document = self.human_review_document()
        self.assertEqual(
            MODULE.json_schema_lite.validate(document, schema), []
        )
        mutations = []

        missing = copy.deepcopy(document)
        del missing["delivery"]
        mutations.append(missing)

        extra = copy.deepcopy(document)
        extra["terminal_status"] = "pass"
        mutations.append(extra)

        wrong_authority = copy.deepcopy(document)
        wrong_authority["review_authority"]["reviewer_kind"] = "agent"
        mutations.append(wrong_authority)

        wrong_health = copy.deepcopy(document)
        wrong_health["observed_spans"][0]["health_state"] = "mystery"
        mutations.append(wrong_health)

        boolean_integer = copy.deepcopy(document)
        boolean_integer["observed_spans"][0]["frame_index"] = False
        mutations.append(boolean_integer)

        for mutation in mutations:
            with self.subTest(mutation=mutation):
                self.assertTrue(
                    MODULE.json_schema_lite.validate(mutation, schema),
                    "schema mutation unexpectedly remained valid",
                )

    def test_mcp_response_timeout_terminates_the_child(self):
        session = MODULE.McpSession(Path("/bin/cat"), {})
        with mock.patch.object(MODULE.select, "select", return_value=([], [], [])):
            with self.assertRaisesRegex(RuntimeError, "response exceeded"):
                session._request("initialize")
        session.close()
        self.assertIsNotNone(session.process.returncode)

    def test_mcp_partial_line_cannot_escape_the_response_deadline(self):
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "partial-mcp"
            executable.write_text("#!/bin/sh\nprintf '{'\nsleep 10\n")
            executable.chmod(0o755)
            session = MODULE.McpSession(executable, {})
            with mock.patch.object(MODULE, "ANALYSIS_TIMEOUT_SECONDS", 0.05):
                with self.assertRaisesRegex(RuntimeError, "response exceeded"):
                    session._request("initialize")
            session.close()
            self.assertIsNotNone(session.process.returncode)

    def test_mcp_rejects_non_object_and_boolean_id_responses(self):
        for response in ([], {"jsonrpc": "2.0", "id": True, "result": {}}):
            with self.subTest(response=response):
                session = MODULE.McpSession(Path("/bin/cat"), {})
                try:
                    with mock.patch.object(
                        MODULE,
                        "read_bounded_process_line",
                        return_value=json.dumps(response) + "\n",
                    ):
                        with self.assertRaisesRegex(RuntimeError, "invalid pulp-mcp"):
                            session._request("initialize")
                finally:
                    session.close()

    def test_local_source_loader_ignores_planted_unchecked_bytecode(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "planted.py"
            cache = root / "__pycache__" / "planted.pyc"
            cache.parent.mkdir()
            source.write_text('origin = "bytecode"\n')
            py_compile.compile(
                str(source), cfile=str(cache), doraise=True,
                invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH,
            )
            source.write_text('origin = "source"\n')
            with mock.patch.object(MODULE, "SCRIPT_DIR", root):
                loaded = MODULE._load_local_source("planted_local_source", source.name)
            self.assertEqual(loaded.origin, "source")

    def test_recorder_exports_no_callable_terminal_authority(self):
        self.assertIsNone(getattr(MODULE, "certify_fresh_recording", None))
        self.assertIsNone(getattr(MODULE, "terminal_acceptance_status", None))

    def test_human_review_rejects_different_trace_digest(self):
        with self.assertRaisesRegex(ValueError, "not bound to the measured trace"):
            MODULE.validate_independent_human_review_document(
                self.human_review_document(),
                question="gpu-startup", trace_sha256="2" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_rejects_non_startup_question(self):
        with self.assertRaisesRegex(ValueError, "only to gpu-startup"):
            MODULE.validate_independent_human_review_document(
                self.human_review_document(),
                question="gpu-health", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_rejects_old_receipt_or_missing_authority(self):
        old_receipt = {"protocol": {"question": "gpu-startup"}}
        with self.assertRaisesRegex(ValueError, "document schema"):
            MODULE.validate_independent_human_review_document(
                old_receipt, question="gpu-startup", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )
        missing_authority = self.human_review_document()
        del missing_authority["review_authority"]
        with self.assertRaisesRegex(ValueError, "lacks required fields: review_authority"):
            MODULE.validate_independent_human_review_document(
                missing_authority, question="gpu-startup", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )
        magic_marker = self.human_review_document()
        magic_marker["terminal_status"] = "pass"
        with self.assertRaisesRegex(ValueError, "only the exact review fields"):
            MODULE.validate_independent_human_review_document(
                magic_marker, question="gpu-startup", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_rejects_stripped_visual_review_fields(self):
        for field in ("reviewed_utc", "ui_revision", "delivery"):
            with self.subTest(field=field):
                document = self.human_review_document()
                del document[field]
                with self.assertRaisesRegex(ValueError, f"lacks required fields: {field}"):
                    MODULE.validate_independent_human_review_document(
                        document, question="gpu-startup", trace_sha256="1" * 64,
                        semantic_result=self.semantic_result(),
                    )
        document = self.human_review_document()
        document["observed_spans"] = []
        with self.assertRaisesRegex(ValueError, "lacks observed span details"):
            MODULE.validate_independent_human_review_document(
                document, question="gpu-startup", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_rejects_agent_or_missing_human_identity(self):
        for reviewer_kind, reviewer in (
            (None, "Daniel Raffel"),
            ("agent", "Daniel Raffel"),
            ("human", "Codex visual acceptance agent"),
            ("human", "automated review bot"),
            ("human", "GPT-5 visual reviewer"),
            ("human", "GPT5 visual reviewer"),
            ("human", "ChatGPT5 visual reviewer"),
            ("human", "Claude3 visual reviewer"),
            ("human", "Codex5 visual reviewer"),
            ("human", "Gemini2 visual reviewer"),
            ("human", "OpenAI reasoning assistant"),
        ):
            with self.subTest(
                reviewer_kind=reviewer_kind, reviewer=reviewer
            ):
                document = self.human_review_document()
                authority = document["review_authority"]
                if reviewer_kind is None:
                    del authority["reviewer_kind"]
                else:
                    authority["reviewer_kind"] = reviewer_kind
                authority["reviewer"] = reviewer
                with self.assertRaisesRegex(
                    ValueError,
                    "human same-artifact authority|automated agent or model|identity fields",
                ):
                    MODULE.validate_independent_human_review_document(
                        document,
                        question="gpu-startup",
                        trace_sha256="1" * 64,
                        semantic_result=self.semantic_result(),
                    )

        document = self.human_review_document()
        document["review_authority"]["reviewer"] = "Augustine Sargent"
        MODULE.validate_independent_human_review_document(
            document,
            question="gpu-startup",
            trace_sha256="1" * 64,
            semantic_result=self.semantic_result(),
        )
        document = self.human_review_document()
        document["review_authority"]["git_commit_author"] = (
            "GPT5 visual reviewer <review@example.com>"
        )
        with self.assertRaisesRegex(ValueError, "automated agent or model"):
            MODULE.validate_independent_human_review_document(
                document,
                question="gpu-startup",
                trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_rejects_missing_or_untyped_contributor_fields(self):
        for semantic_field, observed_field, invalid in (
            ("duration_ns", "duration_ns", None),
            ("evidence_id", "gpu_evidence_id", None),
            ("frame_index", "frame_index", False),
            ("sequence", "sequence", -1),
            ("health_state", "health_state", "mystery"),
        ):
            with self.subTest(field=semantic_field, invalid=invalid):
                document = self.human_review_document()
                semantic = self.semantic_result()
                if invalid is None:
                    del semantic["contributors"][0][semantic_field]
                    del document["observed_spans"][0][observed_field]
                else:
                    semantic["contributors"][0][semantic_field] = invalid
                    document["observed_spans"][0][observed_field] = invalid
                with self.assertRaisesRegex(ValueError, "lacks typed"):
                    MODULE.validate_independent_human_review_document(
                        document, question="gpu-startup", trace_sha256="1" * 64,
                        semantic_result=semantic,
                    )

    def test_human_review_rejects_non_startup_document(self):
        document = self.human_review_document()
        document["question"] = "gpu-health"
        with self.assertRaisesRegex(ValueError, "must be for gpu-startup"):
            MODULE.validate_independent_human_review_document(
                document, question="gpu-startup", trace_sha256="1" * 64,
                semantic_result=self.semantic_result(),
            )

    def test_human_review_binds_prior_single_file_commit_and_exact_trace_name(self):
        with tempfile.TemporaryDirectory() as temporary:
            repository = Path(temporary) / "repository"
            repository.mkdir()
            for command in (
                ["git", "init", "-q"],
                ["git", "config", "user.email", "daniel@example.com"],
                ["git", "config", "user.name", "Daniel Raffel"],
            ):
                MODULE.subprocess.run(command, cwd=repository, check=True)
            (repository / "base").write_text("base\n")
            MODULE.subprocess.run(["git", "add", "base"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "base"], cwd=repository, check=True
            )
            digest = "1" * 64
            review_path = (
                repository / MODULE.HUMAN_REVIEW_PATH_PREFIX / f"{digest}.json"
            )
            review_path.parent.mkdir(parents=True)
            review_path.write_text(
                json.dumps(self.human_review_document(digest), sort_keys=True) + "\n"
            )
            relative = review_path.relative_to(repository).as_posix()
            MODULE.subprocess.run(["git", "add", relative], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "human review"],
                cwd=repository, check=True,
            )
            (repository / "source").write_text("source\n")
            MODULE.subprocess.run(["git", "add", "source"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "source"], cwd=repository, check=True
            )
            source_revision = MODULE._git_text(repository, "rev-parse", "HEAD")
            human, source = MODULE.bind_independent_human_review_document(
                repository, source_revision, review_path,
                question="gpu-startup", trace_sha256=digest,
                semantic_result=self.semantic_result(),
            )
            self.assertEqual(human["artifact_sha256"], digest)
            self.assertTrue(source["review_commit_changed_exactly_this_file"])
            self.assertEqual(
                source["review_commit_author"],
                human["review_authority"]["git_commit_author"],
            )

    def test_human_review_rejects_mixed_publication_commit(self):
        with tempfile.TemporaryDirectory() as temporary:
            repository = Path(temporary) / "repository"
            repository.mkdir()
            for command in (
                ["git", "init", "-q"],
                ["git", "config", "user.email", "daniel@example.com"],
                ["git", "config", "user.name", "Daniel Raffel"],
            ):
                MODULE.subprocess.run(command, cwd=repository, check=True)
            (repository / "base").write_text("base\n")
            MODULE.subprocess.run(["git", "add", "base"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "base"], cwd=repository, check=True
            )
            digest = "1" * 64
            review_path = (
                repository / MODULE.HUMAN_REVIEW_PATH_PREFIX / f"{digest}.json"
            )
            review_path.parent.mkdir(parents=True)
            review_path.write_text(
                json.dumps(self.human_review_document(digest), sort_keys=True) + "\n"
            )
            (repository / "unrelated").write_text("mixed\n")
            MODULE.subprocess.run(
                ["git", "add", review_path.relative_to(repository).as_posix(), "unrelated"],
                cwd=repository, check=True,
            )
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "mixed review"],
                cwd=repository, check=True,
            )
            (repository / "source").write_text("source\n")
            MODULE.subprocess.run(["git", "add", "source"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "source"], cwd=repository, check=True
            )
            with self.assertRaisesRegex(ValueError, "change exactly its review file"):
                MODULE.bind_independent_human_review_document(
                    repository, MODULE._git_text(repository, "rev-parse", "HEAD"),
                    review_path, question="gpu-startup", trace_sha256=digest,
                    semantic_result=self.semantic_result(),
                )

    def test_plan_binding_requires_exact_lowercase_hex(self):
        self.assertTrue(MODULE.valid_lower_hex("a" * 40, 40))
        self.assertTrue(MODULE.valid_lower_hex("0" * 64, 64))
        self.assertFalse(MODULE.valid_lower_hex("A" * 40, 40))
        self.assertFalse(MODULE.valid_lower_hex("a" * 39, 40))
        self.assertFalse(MODULE.valid_lower_hex("g" * 64, 64))

    def test_cli_and_mcp_must_share_one_source_revision(self):
        revision = "a" * 40
        self.assertFalse(MODULE.source_revisions_match(revision, ""))
        self.assertTrue(MODULE.source_revisions_match(revision, revision))
        self.assertFalse(MODULE.source_revisions_match(revision, "b" * 40))
        self.assertTrue(MODULE.valid_lower_hex(revision, 40))
        self.assertFalse(MODULE.valid_lower_hex("HEAD", 40))

    def test_object_shells_and_replaced_globals_cannot_mint_local_authority(self):
        directory_shell = object.__new__(MODULE.RetainedDirectoryClaim)
        directory_shell.closed = True
        tree_shell = object.__new__(MODULE.RetainedTreeClaim)
        tree_shell.closed = True
        shells = (
            directory_shell,
            object.__new__(MODULE.CombinedClaims),
            tree_shell,
            object.__new__(MODULE.RetainedClaimSet),
        )
        self.assertEqual(len(shells), 4)
        with mock.patch.object(MODULE, "assert_exact_live_head", return_value="f" * 40):
            self.assertIsNone(getattr(MODULE, "certify_fresh_recording", None))
        self.assertNotIn("fresh_recorder_certification", SCRIPT.read_text())
        after_claim_closure = SCRIPT.read_text().rsplit(
            "output_parent_claim.close()", 1
        )[1].split("return 0", 1)[0]
        self.assertIn("structural-evidence-written", after_claim_closure)
        self.assertNotRegex(after_claim_closure, r"(?i)terminal|certif")

    def test_fresh_certification_rejects_stale_parent_revision(self):
        parent = MODULE._git_text(ROOT, "rev-parse", "HEAD^")
        with self.assertRaisesRegex(ValueError, "exact recording checkout HEAD"):
            MODULE.assert_exact_live_head(ROOT, parent)

    @darwin_mutation_proof
    def test_mixed_install_prefix_cannot_borrow_current_build_stamp(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / "build"
            prefix = root / "prefix"
            pairs = {
                "pulp": (build / "pulp", prefix / "bin/pulp", b"rust-front"),
                "pulp-cpp": (
                    build / "tools/cli/pulp-cpp", prefix / "bin/pulp-cpp",
                    b"cpp-delegate",
                ),
                "pulp-mcp": (
                    build / "tools/mcp/pulp-mcp", prefix / "bin/pulp-mcp",
                    b"mcp-server",
                ),
            }
            for built, installed, payload in pairs.values():
                built.parent.mkdir(parents=True, exist_ok=True)
                installed.parent.mkdir(parents=True, exist_ok=True)
                built.write_bytes(payload)
                installed.write_bytes(payload)
                os.chmod(built, 0o755)
                os.chmod(installed, 0o755)
            def retained_identity():
                descriptor = os.open(prefix, MODULE._directory_open_flags())
                claim = MODULE.RetainedDirectoryClaim(
                    prefix,
                    descriptor,
                    MODULE._directory_identity(os.fstat(descriptor)),
                    "install-prefix",
                )
                try:
                    claim.seal()
                    build_outputs = MODULE._bind_build_outputs(build, prefix, claim)
                    return MODULE._build_install_binary_identity(
                        build, prefix, build_outputs, claim
                    )
                finally:
                    claim.close()

            identity = retained_identity()
            self.assertEqual(
                identity["pulp-mcp"]["sha256"],
                identity["pulp-mcp"]["build_output_sha256"],
            )
            stale_mcp = pairs["pulp-mcp"][1]
            stale_mcp.write_bytes(b"stale-mixed-prefix-mcp")
            os.chmod(stale_mcp, 0o755)
            with self.assertRaisesRegex(ValueError, "differ from the exact build output"):
                retained_identity()

    @darwin_mutation_proof
    def test_retained_build_output_rejects_replace_and_restore(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / "build"
            prefix = root / "prefix"
            prefix.mkdir()
            pairs = {
                "pulp": build / "pulp",
                "pulp-cpp": build / "tools/cli/pulp-cpp",
                "pulp-mcp": build / "tools/mcp/pulp-mcp",
            }
            for index, path in enumerate(pairs.values()):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(f"build-output-{index}".encode())
                os.chmod(path, 0o755)
            descriptor = os.open(prefix, MODULE._directory_open_flags())
            claim = MODULE.RetainedDirectoryClaim(
                prefix,
                descriptor,
                MODULE._directory_identity(os.fstat(descriptor)),
                "install-prefix",
            )
            try:
                claim.seal()
                MODULE._bind_build_outputs(build, prefix, claim)
                target = pairs["pulp"]
                moved = root / "moved-pulp"
                payload = target.read_bytes()
                target.rename(moved)
                target.write_bytes(payload)
                os.chmod(target, 0o755)
                target.unlink()
                moved.rename(target)
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_current()
            finally:
                claim.close()

    @darwin_mutation_proof
    def test_output_must_be_new_and_outside_every_protected_tree(self):
        with tempfile.TemporaryDirectory() as temporary:
            external = Path(temporary)
            allowed = external / "receipt.json"
            MODULE.validate_output_path(allowed, (ROOT,))

            with self.assertRaisesRegex(ValueError, "outside every protected tree"):
                MODULE.validate_output_path(ROOT / "receipt.json", (ROOT,))

            existing = external / "existing.json"
            existing.write_text("do not overwrite", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "must be a new path"):
                MODULE.validate_output_path(existing, (ROOT,))

            symlink = external / "receipt-link.json"
            symlink.symlink_to(existing)
            with self.assertRaisesRegex(ValueError, "must be a new path"):
                MODULE.validate_output_path(symlink, (ROOT,))

            with self.assertRaises(FileExistsError):
                MODULE.atomic_write_json(existing, {"must_not": "replace"})
            self.assertEqual(existing.read_text(encoding="utf-8"), "do not overwrite")

            published = external / "published.json"
            MODULE.atomic_write_json(published, {"status": "pass"})
            self.assertEqual(json.loads(published.read_text()), {"status": "pass"})

    @darwin_mutation_proof
    def test_output_publication_rejects_parent_directory_swap(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            parent = root / "parent"
            parent.mkdir()
            moved = root / "moved-parent"
            output = parent / "receipt.json"
            real_link = MODULE.os.link

            def swap_parent_before_link(*args, **kwargs):
                parent.rename(moved)
                parent.mkdir()
                return real_link(*args, **kwargs)

            with mock.patch.object(MODULE.os, "link", side_effect=swap_parent_before_link):
                with self.assertRaisesRegex(ValueError, "output-parent"):
                    MODULE.atomic_write_json(output, {"status": "pass"})
            self.assertFalse(output.exists())
            self.assertFalse((moved / "receipt.json").exists())

    @darwin_mutation_proof
    def test_output_publication_rejects_staged_inode_swap(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            output = root / "receipt.json"
            real_link = MODULE.os.link

            def swap_staged_file_before_link(source, destination, **kwargs):
                staged = root / source
                staged.rename(root / "original.tmp")
                staged.write_text('{"forged":true}\n', encoding="utf-8")
                return real_link(source, destination, **kwargs)

            with mock.patch.object(
                MODULE.os, "link", side_effect=swap_staged_file_before_link
            ):
                with self.assertRaisesRegex(ValueError, "identity changed"):
                    MODULE.atomic_write_json(output, {"status": "pass"})
            self.assertFalse(output.exists())

    @darwin_mutation_proof
    def test_output_publication_rejects_in_place_receipt_mutation(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            output = root / "receipt.json"
            real_link = MODULE.os.link

            def mutate_after_link(source, destination, **kwargs):
                result = real_link(source, destination, **kwargs)
                output.write_text('{"forged":true}\n', encoding="utf-8")
                return result

            with mock.patch.object(MODULE.os, "link", side_effect=mutate_after_link):
                with self.assertRaisesRegex(ValueError, "bytes differ"):
                    MODULE.atomic_write_json(output, {"status": "pass"})
            self.assertFalse(output.exists())

    @darwin_mutation_proof
    def test_output_parent_claim_spans_recording_before_publication(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            parent = root / "parent"
            parent.mkdir()
            output = parent / "receipt.json"
            moved = root / "moved-parent"
            claim = MODULE.retain_existing_directory(parent, "output-parent")
            try:
                parent.rename(moved)
                moved.rename(parent)
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    MODULE.atomic_write_json(
                        output, {"status": "pass"}, claim
                    )
            finally:
                claim.close()
            self.assertFalse(output.exists())

    @darwin_mutation_proof
    def test_fresh_directory_claim_binds_created_inode_not_swapped_staging(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            path = root / "prefix"
            real_rename = MODULE._renameat_no_replace

            def swap_then_publish(source_parent, source_name, destination_parent,
                                  destination_name):
                os.rename(
                    source_name, source_name + ".original",
                    src_dir_fd=source_parent, dst_dir_fd=source_parent,
                )
                os.mkdir(source_name, dir_fd=source_parent)
                return real_rename(
                    source_parent, source_name,
                    destination_parent, destination_name,
                )

            with mock.patch.object(
                MODULE, "_renameat_no_replace", side_effect=swap_then_publish
            ):
                with self.assertRaisesRegex(ValueError, "created inode"):
                    MODULE.claim_fresh_directory(path, "install-prefix")
            self.assertTrue(path.is_dir())

    @darwin_mutation_proof
    def test_retained_git_tree_rejects_source_write_and_restore(self):
        with tempfile.TemporaryDirectory() as temporary:
            repository = Path(temporary) / "repository"
            repository.mkdir()
            for command in (
                ["git", "init", "-q"],
                ["git", "config", "user.email", "test@example.com"],
                ["git", "config", "user.name", "Test"],
            ):
                MODULE.subprocess.run(command, cwd=repository, check=True)
            source = repository / "source.cpp"
            source.write_text("exact\n", encoding="utf-8")
            MODULE.subprocess.run(["git", "add", "source.cpp"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "source"], cwd=repository, check=True
            )
            revision = MODULE._git_text(repository, "rev-parse", "HEAD")
            claim, evidence = MODULE.retain_git_source_tree(
                repository, revision, "test source"
            )
            try:
                self.assertEqual(evidence["revision"], revision)
                source.write_text("substituted\n", encoding="utf-8")
                source.write_text("exact\n", encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_current()
            finally:
                claim.close()

    @darwin_mutation_proof
    def test_retained_git_tree_seals_a_sha256_repository(self):
        with tempfile.TemporaryDirectory() as temporary:
            repository = Path(temporary) / "repository"
            repository.mkdir()
            for command in (
                ["git", "init", "-q", "--object-format=sha256"],
                ["git", "config", "user.email", "test@example.com"],
                ["git", "config", "user.name", "Test"],
            ):
                MODULE.subprocess.run(command, cwd=repository, check=True)
            source = repository / "source.cpp"
            source.write_text("exact\n", encoding="utf-8")
            MODULE.subprocess.run(["git", "add", "source.cpp"], cwd=repository, check=True)
            MODULE.subprocess.run(
                ["git", "commit", "-qm", "source"], cwd=repository, check=True
            )
            revision = MODULE._git_text(repository, "rev-parse", "HEAD")
            self.assertEqual(len(revision), 64)
            claim, evidence = MODULE.retain_git_source_tree(
                repository, revision, "sha256 source"
            )
            try:
                self.assertEqual(evidence["revision"], revision)
                claim.assert_current()
                source.write_text("substituted\n", encoding="utf-8")
                source.write_text("exact\n", encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_current()
            finally:
                claim.close()

    @darwin_mutation_proof
    def test_retained_generated_build_inputs_reject_write_and_restore(self):
        with tempfile.TemporaryDirectory() as temporary:
            build = Path(temporary) / "build"
            (build / "CMakeFiles").mkdir(parents=True)
            files = {
                "CMakeCache.txt": "CMAKE_BUILD_TYPE:STRING=Release\n",
                "build.ninja": "rule exact\n",
                "CMakeFiles/rules.ninja": "rule exact\n",
                "generated.hpp": "#define EXACT 1\n",
            }
            for relative, contents in files.items():
                path = build / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(contents, encoding="utf-8")
            claim, evidence = MODULE.retain_generated_build_inputs(
                build, "test build inputs"
            )
            try:
                self.assertEqual(
                    evidence["build_targets"], list(MODULE.BUILD_TARGETS)
                )
                self.assertTrue(evidence["forced_clean_before_build"])
                graph = build / "build.ninja"
                graph.write_text("rule substituted\n", encoding="utf-8")
                graph.write_text(files["build.ninja"], encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_current()
            finally:
                claim.close()

    @darwin_mutation_proof
    def test_render_provider_claim_retains_actual_skia_dawn_and_v8_inputs(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / "build"
            skia = root / "skia"
            skia_source = root / "skia-src"
            v8 = root / "v8"
            (build / "CMakeFiles").mkdir(parents=True)
            (skia / "build/include/include/core").mkdir(parents=True)
            (skia / "build/mac-gpu/lib/Release").mkdir(parents=True)
            (skia_source / "src/core").mkdir(parents=True)
            (v8 / "include").mkdir(parents=True)
            (v8 / "lib").mkdir(parents=True)
            (skia / "build/include/include/core/SkCanvas.h").write_text("skia")
            (skia_source / "src/core/SkCanvas.cpp").write_text("source")
            _manifest, skia_assets = MODULE._pinned_provider_asset_digests("Skia")
            _manifest, v8_assets = MODULE._pinned_provider_asset_digests("V8")
            (skia / ".skia-asset-sha256").write_text(
                sorted(skia_assets)[0] + "\n"
            )
            skia_library = skia / "build/mac-gpu/lib/Release/libskia.a"
            skia_library.write_bytes(b"skia archive")
            (skia / "build/mac-gpu/lib/Release/libdawn_combined.a").write_bytes(
                b"dawn archive"
            )
            (v8 / "include/v8.h").write_text("v8")
            (v8 / ".v8-asset-sha256").write_text(sorted(v8_assets)[0] + "\n")
            runtime = v8 / "lib/libv8.dylib"
            runtime.write_bytes(b"v8 runtime")
            (build / "CMakeCache.txt").write_text(
                "PULP_HAS_SKIA:INTERNAL=TRUE\n"
                "PULP_JS_ENGINE:STRING=v8\n"
                f"SKIA_DIR:PATH={skia}\n"
                f"V8_RUNTIME_LIBRARY:FILEPATH={runtime}\n"
            )
            (build / "build.ninja").write_text(f"build x: link {skia_library}\n")
            (build / "CMakeFiles/rules.ninja").write_text("rule link\n")
            claim, evidence = MODULE.retain_resolved_render_provider_inputs(
                build, "test providers"
            )
            try:
                self.assertEqual(
                    set(evidence["providers"]),
                    {"skia_dawn", "skia_source", "v8"},
                )
                self.assertEqual(
                    evidence["skia_source_disposition"],
                    "retained-complete-adjacent-source-tree",
                )
                self.assertEqual(
                    evidence["providers"]["skia_source"]["required_members"][0][
                        "path"
                    ],
                    "src/core/SkCanvas.cpp",
                )
                self.assertEqual(
                    evidence["providers"]["skia_dawn"]["root_authority"][
                        "provider_layout"
                    ],
                    "build/<platform>-gpu/lib/Release",
                )
                self.assertEqual(
                    evidence["providers"]["skia_dawn"]["root_authority"][
                        "consumed_top_level_entries"
                    ],
                    ["build"],
                )
                skia_library.write_bytes(b"substituted")
                skia_library.write_bytes(b"skia archive")
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_full()
            finally:
                claim.close()
            (skia / "unrelated-product-gpu").mkdir()
            with self.assertRaisesRegex(ValueError, "unrelated top-level data"):
                MODULE._resolved_skia_root(build, MODULE._cmake_cache(build))

    def test_complete_tree_rejects_provider_symlink_escape(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            provider = root / "provider"
            outside = root / "outside"
            provider.mkdir()
            outside.write_text("outside")
            (provider / "escape").symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "absolute symlink|symlink escape"):
                MODULE.retain_current_regular_tree(provider, "test provider")

    def test_provider_resolution_rejects_organization_or_monorepo_roots(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            organization = root / "organization"
            nested = organization / "products/render-provider"
            archive_dir = nested / "build/mac-gpu/lib/Release"
            header_dir = nested / "build/include/include/core"
            archive_dir.mkdir(parents=True)
            header_dir.mkdir(parents=True)
            (organization / "unrelated-product").mkdir()
            (nested / ".skia-asset-sha256").write_text(
                sorted(MODULE._pinned_provider_asset_digests("Skia")[1])[0] + "\n"
            )
            skia = archive_dir / "libskia.a"
            skia.write_bytes(b"skia")
            (archive_dir / "libdawn_combined.a").write_bytes(b"dawn")
            (header_dir / "SkCanvas.h").write_text("header")
            build = root / "build"
            (build / "CMakeFiles").mkdir(parents=True)
            (build / "CMakeCache.txt").write_text(
                f"SKIA_DIR:PATH={organization}\n"
            )
            (build / "build.ninja").write_text(f"build x: link {skia}\n")
            (build / "CMakeFiles/rules.ninja").write_text("rule link\n")
            with self.assertRaisesRegex(ValueError, "exact-layout Skia/Dawn"):
                MODULE._resolved_skia_root(
                    build, MODULE._cmake_cache(build)
                )

            v8_org = root / "v8-organization"
            runtime = v8_org / "products/v8/lib/libv8.dylib"
            runtime.parent.mkdir(parents=True)
            runtime.write_bytes(b"v8")
            (v8_org / "include").mkdir()
            (v8_org / "include/v8.h").write_text("decoy")
            with self.assertRaisesRegex(ValueError, "direct include/v8.h"):
                MODULE._resolved_v8_root({"V8_RUNTIME_LIBRARY": str(runtime)})

    def test_claimed_install_prefix_rejects_path_substitution(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            prefix = root / "prefix"
            prefix.mkdir()
            descriptor = os.open(prefix, MODULE._directory_open_flags())
            claim = MODULE._directory_identity(os.fstat(descriptor))
            moved = root / "moved-prefix"
            prefix.rename(moved)
            prefix.mkdir()
            try:
                with self.assertRaisesRegex(ValueError, "no longer names"):
                    MODULE._assert_directory_path_identity(
                        prefix, descriptor, claim, "install-prefix"
                    )
            finally:
                os.close(descriptor)

    @darwin_mutation_proof
    def test_retained_executable_claim_rejects_child_inode_swap(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            prefix = root / "prefix"
            binary = prefix / "bin/pulp"
            binary.parent.mkdir(parents=True)
            binary.write_bytes(b"claimed executable")
            descriptor = os.open(prefix, MODULE._directory_open_flags())
            claim = MODULE.RetainedDirectoryClaim(
                prefix,
                descriptor,
                MODULE._directory_identity(os.fstat(descriptor)),
                "install-prefix",
            )
            claim.bind_file(binary, "installed Rust CLI", MODULE.sha256(binary))
            claim.seal()
            moved = binary.with_name("pulp-original")
            binary.rename(moved)
            binary.write_bytes(b"substituted executable")
            binary.unlink()
            moved.rename(binary)
            try:
                with self.assertRaisesRegex(ValueError, "mutation event"):
                    claim.assert_current()
            finally:
                claim.close()

    def test_checked_in_receipt_uses_one_source_checkout(self):
        receipt = json.loads(
            (ROOT / "docs" / "validation" / "gpu-trace-overhead" /
             "m3-a2t-offline-analysis-20260828.json").read_text(encoding="utf-8")
        )
        self.assertEqual(receipt["source_revision"], receipt["mcp_source_revision"])
        self.assertTrue(receipt["artifacts"]["sibling_binding"]
                        ["verified_same_resolved_parent"])
        disposition = receipt["producer_overhead_disposition"]
        self.assertEqual(disposition["formal_plan_status"], "accepted-canonical-plan")
        self.assertTrue(MODULE.valid_lower_hex(disposition["formal_plan_revision"], 40))
        self.assertTrue(MODULE.valid_lower_hex(disposition["formal_plan_sha256"], 64))

    def test_checked_in_receipt_is_stale_until_exact_source_binding_is_regenerated(self):
        receipt = json.loads(
            (ROOT / "docs" / "validation" / "gpu-trace-overhead" /
             "m3-a2t-offline-analysis-20260828.json").read_text(encoding="utf-8")
        )
        errors = MODULE.source_binding_errors(receipt, ROOT)
        self.assertIn("integration_head must be an exact Git SHA", errors)
        self.assertIn(
            (
                "source_blobs does not bind the exact A2T "
                "behavior/build/fixture/producer-authority set"
            ),
            errors,
        )

    def test_sha256_a2t_trace_source_binding_accepts_full_object_ids(self):
        receipt = self.bound_receipt()
        receipt["source_revision"] = receipt["integration_head"] = "a" * 64
        blobs = {path: "b" * 64 for path in receipt["source_blobs"]}
        receipt["source_blobs"] = blobs
        with mock.patch.object(MODULE, "git_blobs", return_value=blobs), \
             mock.patch.object(MODULE, "checkout_blobs", return_value=blobs):
            self.assertEqual(MODULE.source_binding_errors(receipt, ROOT), [])

    def test_exact_current_source_binding_passes(self):
        self.assertEqual(MODULE.source_binding_errors(self.bound_receipt(), ROOT), [])

    def test_executing_sources_reject_separate_clean_clone_at_older_sha(self):
        with tempfile.TemporaryDirectory() as temporary:
            clone = Path(temporary) / "older-clean-clone"
            MODULE.subprocess.run(
                # --shared borrows ROOT's object store instead of copying it:
                # a --no-hardlinks copy of this repository is ~20 GiB, takes
                # minutes, and a killed run left it whole in TMPDIR.
                ["git", "clone", "--quiet", "--shared", str(ROOT), str(clone)],
                check=True,
            )
            MODULE.subprocess.run(
                ["git", "checkout", "--quiet", "HEAD^"], cwd=clone, check=True
            )
            older = MODULE._git_text(clone, "rev-parse", "HEAD")
            self.assertEqual(
                MODULE._git_text(clone, "status", "--porcelain=v1"), ""
            )
            with self.assertRaisesRegex(
                ValueError, "exact checkout containing the executing recorder"
            ):
                MODULE.executing_checkout_source_identity(clone, older)

    def test_executing_source_proof_names_every_loaded_sibling_module(self):
        # 13441-r7-f1: a sibling module the recorder or verifier imports runs
        # code (the object-ID predicate once came from clean_lane_builds), so
        # the executing-source proof must bind every one of them.
        code = (
            "import os, sys; here = os.path.realpath(sys.argv[1]); "
            "sys.path.insert(0, here); "
            "import verify_gpu_trace_overhead_acceptance; "
            "print('\\n'.join(sorted(os.path.basename(m.__file__) "
            "for m in list(sys.modules.values()) "
            "if getattr(m, '__file__', None) "
            "and os.path.dirname(os.path.realpath(m.__file__)) == here)))"
        )
        done = MODULE.subprocess.run(
            [sys.executable, "-I", "-c", code, str(SCRIPT.parent)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(done.returncode, 0, done.stderr)
        loaded = {f"tools/scripts/{name}" for name in done.stdout.split()}
        self.assertIn("tools/scripts/gpu_trace_overhead_acceptance.py", loaded)
        self.assertNotIn("tools/scripts/clean_lane_builds.py", loaded)
        self.assertLessEqual(loaded, set(MODULE.A2T_EXECUTING_SOURCE_PATHS))

    def test_stable_patch_id_follows_the_repository_not_the_process_cwd(self):
        # 13441-r6-f3: patch-id hashes with the object format of the
        # repository it runs in. Run from an unrelated directory, it must still
        # use the target repository's format: 40 hex for SHA-1, 64 for SHA-256.
        with tempfile.TemporaryDirectory() as temporary:
            outside = Path(temporary) / "outside"
            outside.mkdir()
            for object_format, width in (("sha1", 40), ("sha256", 64)):
                repository = Path(temporary) / object_format
                repository.mkdir()
                for command in (
                    ["git", "init", "-q", f"--object-format={object_format}"],
                    ["git", "config", "user.email", "test@example.com"],
                    ["git", "config", "user.name", "Test"],
                ):
                    MODULE.subprocess.run(command, cwd=repository, check=True)
                (repository / "source.cpp").write_text("exact\n", encoding="utf-8")
                MODULE.subprocess.run(["git", "add", "source.cpp"], cwd=repository, check=True)
                MODULE.subprocess.run(["git", "commit", "-qm", "source"], cwd=repository, check=True)
                revision = MODULE._git_text(repository, "rev-parse", "HEAD")
                previous = os.getcwd()
                os.chdir(outside)
                try:
                    patch_id = MODULE._stable_patch_id(repository, revision)
                finally:
                    os.chdir(previous)
                self.assertEqual(len(patch_id), width, object_format)

    def test_plan_identity_binds_only_a_full_commit_id(self):
        # Exact-identity class of 13441-r7-f4: in a SHA-256 planning
        # repository a 40-hex revision is an abbreviation Git still resolves.
        with tempfile.TemporaryDirectory() as temporary:
            repository = Path(temporary) / "planning"
            repository.mkdir()
            for command in (
                ["git", "init", "-q", "--object-format=sha256"],
                ["git", "config", "user.email", "test@example.com"],
                ["git", "config", "user.name", "Test"],
                ["git", "remote", "add", "origin",
                 "https://github.com/danielraffel/pulp-planning.git"],
            ):
                MODULE.subprocess.run(command, cwd=repository, check=True)
            plan = repository / MODULE.PLAN_PATH
            plan.parent.mkdir(parents=True, exist_ok=True)
            plan.write_bytes(b"accepted plan\n")
            MODULE.subprocess.run(["git", "add", "."], cwd=repository, check=True)
            MODULE.subprocess.run(["git", "commit", "-qm", "plan"], cwd=repository, check=True)
            revision = MODULE._git_text(repository, "rev-parse", "HEAD")
            digest = MODULE.hashlib.sha256(b"accepted plan\n").hexdigest()
            identity = MODULE.plan_identity(repository, revision, digest)
            self.assertEqual((identity["revision"], len(identity["blob"])), (revision, 64))
            with self.assertRaisesRegex(ValueError, "full commit ID"):
                MODULE.plan_identity(repository, revision[:40], digest)

    def test_planted_stale_head_and_declared_blob_fail_closed(self):
        stale_head = self.bound_receipt()
        stale_head["integration_head"] = "0" * 40
        errors = MODULE.source_binding_errors(stale_head, ROOT)
        self.assertTrue(any("source blob mismatch" in error for error in errors))

        stale_blob = self.bound_receipt()
        target = "experimental/pulp-rs/src/cmd/trace_gpu_analysis.rs"
        stale_blob["source_blobs"][target] = "0" * 40
        errors = MODULE.source_binding_errors(stale_blob, ROOT)
        self.assertIn(f"source blob mismatch for {target}", errors)
        self.assertIn(f"current HEAD source blob drift for {target}", errors)

    def test_planted_current_head_and_checkout_drift_fail_closed(self):
        receipt = self.bound_receipt()
        target = ".agents/skills/trace-sql/pulp_gpu_probe_correlation.sql"
        original_git_blobs = MODULE.git_blobs

        def drifted_head(repository, revision, paths):
            blobs = original_git_blobs(repository, revision, paths)
            if revision == "HEAD":
                blobs[target] = "f" * 40
            return blobs

        with mock.patch.object(MODULE, "git_blobs", side_effect=drifted_head):
            errors = MODULE.source_binding_errors(receipt, ROOT)
        self.assertIn(f"current HEAD source blob drift for {target}", errors)

        checkout = MODULE.checkout_blobs(ROOT, set(receipt["source_blobs"]))
        checkout[target] = "e" * 40
        with mock.patch.object(MODULE, "checkout_blobs", return_value=checkout):
            errors = MODULE.source_binding_errors(receipt, ROOT)
        self.assertIn(f"current checkout source blob drift for {target}", errors)

    def test_checked_in_agent_review_is_not_human_acceptance(self):
        receipt = json.loads(
            (ROOT / "docs" / "validation" / "gpu-trace-overhead" /
             "m3-a2t-offline-analysis-20260828.json").read_text(encoding="utf-8")
        )
        trace_digest = receipt["artifacts"]["trace"]["sha256"]
        self.assertEqual(receipt["protocol"]["question"], "gpu-startup")
        with self.assertRaisesRegex(ValueError, "document schema"):
            MODULE.validate_independent_human_review_document(
                receipt,
                question=receipt["protocol"]["question"],
                trace_sha256=trace_digest,
                semantic_result=receipt["semantic_result"],
            )

    def test_percentile_interpolates(self):
        self.assertEqual(MODULE.percentile([1.0, 2.0, 3.0], 0.5), 2.0)
        self.assertAlmostEqual(MODULE.percentile([0.0, 10.0], 0.95), 9.5)

    def test_summary_retains_tail_and_noise(self):
        result = MODULE.summary([1_000_000, 2_000_000, 3_000_000])
        self.assertEqual(result["count"], 3)
        self.assertEqual(result["median_ms"], 2.0)
        self.assertEqual(result["p95_ms"], 2.9)
        self.assertEqual(result["mad_ms"], 1.0)

    def test_bootstrap_is_deterministic_and_paired(self):
        first = MODULE.bootstrap_median_delta_ci([1, 2, 3], [11, 12, 13])
        second = MODULE.bootstrap_median_delta_ci([1, 2, 3], [11, 12, 13])
        self.assertEqual(first, second)
        self.assertEqual(first["mcp_minus_cli_median_ms"], 0.00001)

    def test_semantic_projection_excludes_transport_only_fields(self):
        payload = {"schema": "pulp.trace-gpu-analysis.v1", "question": "gpu-health",
                   "verdict": "pass", "capture_complete": True,
                   "dominant_stage": "health-transition", "transport_debug": "not semantic"}
        self.assertNotIn("transport_debug", MODULE.semantic_projection(payload))

    def test_parse_analysis_rejects_unknown_verdict(self):
        with self.assertRaises(RuntimeError):
            MODULE.parse_analysis(
                {"schema": "pulp.trace-gpu-analysis.v1", "verdict": "ok"}, surface="test"
            )

    def test_mixed_commit_inventory_is_limited_to_a2t_manifest_paths(self):
        sql = ".agents/skills/trace-sql/pulp_gpu_startup_breakdown.sql"
        changed = [sql, "tools/cli/gpu_probe/src/dpr_measurement_session.cpp"]
        self.assertEqual(MODULE.path_limited_changed_paths(changed, {sql}), [sql])

    def test_scope_inventory_rejects_moving_ref(self):
        with self.assertRaises(ValueError):
            MODULE.a2t_scope_inventory(Path("/repo"), "HEAD")

    def test_scope_history_base_rejects_nonancestor(self):
        with self.assertRaisesRegex(ValueError, "not an ancestor of source"):
            MODULE._validate_a2t_scope_history_base(ROOT, MODULE.A2T_SCOPE_BASE)

    def test_scope_history_base_rejects_second_parent_only_commit(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        with mock.patch.object(
            MODULE, "A2T_SCOPE_HISTORY_BASE", MODULE.A2T_SCOPE_BASE
        ):
            with self.assertRaisesRegex(ValueError, "first-parent chain"):
                MODULE._validate_a2t_scope_history_base(ROOT, head)

    def test_scope_history_window_rejects_empty_walk(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        manifest = MODULE._load_a2t_scope_manifest(ROOT, head)
        with mock.patch.object(MODULE, "A2T_SCOPE_HISTORY_BASE", head):
            with self.assertRaisesRegex(ValueError, "window is empty"):
                MODULE._a2t_scope_touching_revision_ids(
                    ROOT, head, manifest["scope_paths"]
                )

    def test_scope_history_limit_names_repin_cause(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        manifest = MODULE._load_a2t_scope_manifest(ROOT, head)
        with mock.patch.object(MODULE, "A2T_SCOPE_HISTORY_LIMIT", 1):
            with self.assertRaisesRegex(
                ValueError, "pinned A2T scope history base is .*re-pin"
            ):
                MODULE._a2t_scope_touching_revision_ids(
                    ROOT, head, manifest["scope_paths"]
                )

    def test_alternate_history_pin_leaves_a_later_revision(self):
        # A pin at the window's last revision would walk to an empty window,
        # which _a2t_scope_touching_revision_ids rejects.
        for size in (2, 3, 4, 10):
            with self.subTest(size=size):
                window = [{"revision": f"{index:040x}"} for index in range(size)]
                pin = _alternate_history_pin(window)
                self.assertLess([row["revision"] for row in window].index(pin), size - 1)

    def test_rolling_history_pin_cannot_change_authority_results(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        first = MODULE.a2t_scope_inventory(ROOT, head)
        # The alternate pin is a later scope-touching first-parent commit inside
        # the current window. A fixed older commit ages out: every merge to main
        # adds to its walk until it exceeds A2T_SCOPE_HISTORY_LIMIT and this test
        # fails on every pull request while the real pin still has room.
        window = first["scope_touching_revision_window"]["revisions"]
        self.assertGreaterEqual(len(window), 2)
        alternate = _alternate_history_pin(window)
        self.assertNotEqual(alternate, MODULE.A2T_SCOPE_HISTORY_BASE)
        with mock.patch.object(MODULE, "A2T_SCOPE_HISTORY_BASE", alternate):
            second = MODULE.a2t_scope_inventory(ROOT, head)
        self.assertNotEqual(
            first["scope_touching_revision_window"], second["scope_touching_revision_window"]
        )
        authority_fields = (
            "base_revision",
            "path_deltas",
            "producer_prefixes_checked",
            "a2t_scoped_producer_paths",
            "no_a2t_scoped_producer_delta",
            "non_a2t_product_producers",
        )
        for field in authority_fields:
            self.assertEqual(first[field], second[field])
        first_authority_bytes = json.dumps(
            {field: first[field] for field in authority_fields},
            sort_keys=True,
            separators=(",", ":"),
        ).encode()
        second_authority_bytes = json.dumps(
            {field: second[field] for field in authority_fields},
            sort_keys=True,
            separators=(",", ":"),
        ).encode()
        self.assertEqual(first_authority_bytes, second_authority_bytes)
        self.assertNotEqual(
            first["scope_touching_revision_window"],
            second["scope_touching_revision_window"],
        )

    def test_scope_touching_history_keeps_headroom_under_its_limit(self):
        """The bounded-history limit must be raised before traffic reaches it.

        The count this guards is a property of repository history, not of the
        contract: the scope covers shared paths that unrelated changes touch, so
        it climbs whether or not anything GPU-related happens. When it reaches
        the limit the resulting failure points away from the cause -- a merge ref
        carries one scope-touching commit more than the main it merges, so main
        keeps passing at the limit while every pull request fails at once. This
        fails first, and while there is still room to act.
        """
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        headroom = MODULE.a2t_scope_history_headroom(ROOT, head)
        manifest = MODULE._load_a2t_scope_manifest(ROOT, head)
        scope_touched = MODULE.a2t_scope_touched_by_event(
            ROOT, head, set(manifest["scope_paths"])
        )
        # The gate announces this measurement (tools/ci/a2t_headroom_annotation.py)
        # from the early-warning share on, so the re-pin is scheduled before the
        # assertion below fails. Written first, so a failing run still reports it.
        headroom_out = os.environ.get("PULP_A2T_HEADROOM_OUT")
        if headroom_out:
            Path(headroom_out).write_text(
                json.dumps({**headroom, "scope_touched": scope_touched}) + "\n",
                encoding="utf-8",
            )
        # Positive control: a shallow or disconnected checkout walks to zero, and
        # a zero would satisfy the bound below while proving nothing ran.
        self.assertGreater(
            headroom["count"], 0,
            "scope-touching walk returned no revisions: the checkout has no "
            "connected history, so this guard measured nothing",
        )
        failure = MODULE.a2t_history_budget_failure(headroom, scope_touched)
        self.assertIsNone(
            failure,
            f"{failure}. Re-pin A2T_SCOPE_HISTORY_BASE to a protected-main "
            "first-parent commit, retaining roughly 25% of the window. Do not "
            "move A2T_SCOPE_BASE or raise A2T_SCOPE_HISTORY_LIMIT to re-arm this timer.",
        )

    def test_scope_path_count_keeps_headroom_under_its_limit(self):
        """The scope-path limit must be raised before surfaces reach it.

        Same growth shape as the history bound and the same silent ending: the
        derived scope widens as surfaces are added, and the limit announces
        nothing until a configure fails on it. Measured against the derived
        scope rather than the manifest, so a scope that grows past its limit
        fails here whether or not the manifest has been regenerated.
        """
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        headroom = MODULE.a2t_scope_path_headroom(ROOT, head)
        # Positive control: discovery against an empty or unreadable tree yields
        # no paths, and zero satisfies the maximum below while proving nothing
        # was measured.
        self.assertGreater(
            headroom["count"], 0,
            "derived A2T scope is empty: discovery measured nothing, so the "
            "bound below proves nothing",
        )
        self.assertLessEqual(
            headroom["count"], headroom["budget"],
            f"derived A2T scope is at {headroom['count']} paths of a "
            f"{headroom['limit']} limit, past the "
            f"{MODULE.A2T_SCOPE_HEADROOM_RATIO:.0%} mark. Raise "
            "A2T_SCOPE_PATH_LIMIT in gpu_trace_overhead_acceptance.py.",
        )

    def test_scope_manifest_matches_authoritative_current_path_contract(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        manifest = MODULE._load_a2t_scope_manifest(ROOT, head)
        paths, accepted, external = MODULE.authoritative_a2t_scope_paths(ROOT, head)
        self.assertEqual(set(manifest["scope_paths"]), paths)
        self.assertEqual(
            len(accepted),
            manifest["accepted_plan_implementation"]["path_count"],
        )
        self.assertEqual(
            [row["path"] for row in external],
            [
                "core/view/platform/mac/window_host_mac.mm",
                "core/view/src/plugin_frame_renderer.cpp",
                "inspect/src/control_gpu_health_provider.cpp",
            ],
        )
        # The macOS window host is owned by a commit authority rather than the
        # A3 path set, so its introduction does not touch the A3 authority path.
        self.assertEqual(
            external[0]["introducing_revision"],
            "ec16c42313a48c59a3ab2efc5d718e1d75c0f771",
        )
        self.assertEqual(
            external[0]["owner_package"], "pulp-view-mac-window-host"
        )
        self.assertEqual(
            external[1]["introducing_revision"],
            "4a9ddce4f80b9c574e058cbbc5c752c40367df06",
        )
        self.assertEqual(
            external[1]["owner_package"], "pulp-view-windows-frame-timing"
        )
        self.assertEqual(
            external[1]["scope_authority"]["kind"],
            "immutable-git-commit-boundary",
        )
        self.assertEqual(
            external[0]["scope_authority"]["kind"],
            "immutable-git-commit-boundary",
        )
        self.assertFalse(
            external[0]["scope_authority"][
                "producer_introduction_touched_authority_path"
            ]
        )
        self.assertEqual(
            external[0]["scope_authority"]["added_producer_signatures"],
            [
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_acquire");',
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit");',
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_present");',
            ],
        )
        self.assertEqual(
            external[0]["owner_evidence_status"],
            "external-not-evaluated-by-a2t",
        )
        self.assertEqual(
            external[2]["introducing_revision"],
            "fefbfecd9fc014df54fc55d6f3259524f1179a49",
        )
        self.assertTrue(
            external[2]["scope_authority"][
                "producer_introduction_touched_authority_path"
            ]
        )
        self.assertEqual(
            external[2]["owner_evidence_status"],
            "external-not-evaluated-by-a2t",
        )

    def test_scope_manifest_cannot_omit_independently_discovered_semantic_path(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        path = ROOT / MODULE.A2T_SCOPE_MANIFEST_PATH
        manifest = json.loads(path.read_text())
        manifest["scope_paths"].remove(".claude/commands/trace.md")
        with mock.patch.object(MODULE.json, "loads", return_value=manifest):
            with self.assertRaisesRegex(ValueError, "independently discovered"):
                MODULE._load_a2t_scope_manifest(ROOT, head)

    def test_scope_manifest_cannot_omit_external_product_producer_authority(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        with mock.patch.object(MODULE, "_a3_authority_paths", return_value=(set(), "")):
            with self.assertRaisesRegex(ValueError, "unclassified product producer"):
                MODULE.authoritative_a2t_scope_paths(ROOT, head)

    def test_external_product_producer_authority_rejects_signature_tamper(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        manifest = json.loads((ROOT / MODULE.A2T_SCOPE_MANIFEST_PATH).read_text())
        manifest["non_a2t_product_producer_authorities"] = [{
            "owner_package": "input-to-present-latency-tracing",
            "introducing_revision": "b4ba22f1d700621366afdbc72bb8615336964cd1",
            "introducing_parent": "0c043eb4ce4b417ec6b995572bb9051ebe9eb14d",
            "introducing_subject": "chore(trace): expose input-to-present latency chain",
            "changed_paths": [
                "core/view/platform/mac/window_host_mac.mm",
                "core/view/src/editor_bridge.cpp",
                "core/view/src/view.cpp",
                "core/view/src/widget_bridge.cpp",
                "core/view/src/widget_bridge/bridge_dispatch.cpp",
            ],
            "added_producer_signatures": {
                "core/view/platform/mac/window_host_mac.mm": [
                    'PULP_TRACE_SCOPE_NAMED("render", "gpu_acquire");',
                    'PULP_TRACE_SCOPE_NAMED("render", "gpu_submit");',
                ]
            },
        }]
        with mock.patch.object(MODULE.json, "loads", return_value=manifest):
            with self.assertRaisesRegex(ValueError, "signature delta does not match"):
                MODULE._non_a2t_producer_authorities(ROOT, head)

    def test_semantic_discovery_uses_exact_identifiers_not_incidental_symptoms(self):
        self.assertTrue(
            MODULE.has_a2t_semantic_identifier(
                'schema = "pulp.trace-gpu-analysis.v1"'
            )
        )
        self.assertTrue(
            MODULE.has_a2t_semantic_identifier(
                'TRACE_EVENT("gpu", "gpu_submit", "debug.gpu_evidence_id", id)'
            )
        )
        self.assertIn("core/render", MODULE.A2T_SEMANTIC_DISCOVERY_PATHS)
        self.assertFalse(
            MODULE.has_a2t_semantic_identifier(
                "GPU startup tracing can help explain a slow first frame."
            )
        )

    def test_product_producer_discovery_uses_actual_source_macro_form(self):
        source = (
            'PULP_TRACE_SCOPE_NAMED_ARGS("gpu", "gpu_health_transition", '
            '"gpu_evidence_id", value);'
        )
        self.assertTrue(MODULE.is_product_producer_source(source))
        wrapper = (
            '#define RECORD_GPU_STAGE(name) \\\n'
            '  PULP_TRACE_SCOPE_NAMED("gpu", name)\n'
        )
        with self.assertRaisesRegex(ValueError, "literal event name"):
            MODULE.product_producer_signatures(wrapper)
        literal_wrapper = (
            '#define RECORD_GPU_SUBMIT() \\\n'
            '  PULP_TRACE_SCOPE_NAMED("render", "gpu_submit")\n'
        )
        self.assertEqual(
            MODULE.product_producer_signatures(literal_wrapper),
            ('PULP_TRACE_SCOPE_NAMED("render", "gpu_submit");',),
        )
        self.assertTrue(
            MODULE.is_product_producer_source(
                'PULP_TRACE_SCOPE_NAMED("gpu", "pipeline_compile");'
            )
        )
        for stage in ("gpu_acquire", "gpu_submit", "gpu_present"):
            self.assertTrue(
                MODULE.is_product_producer_source(
                    f'PULP_TRACE_SCOPE_NAMED("render", "{stage}");'
                )
            )
        self.assertTrue(
            MODULE.is_product_producer_source(
                'if (enabled) PULP_TRACE_SCOPE_NAMED("gpu", "pipeline_compile");'
            )
        )
        self.assertTrue(
            MODULE.is_product_producer_source(
                'do { PULP_TRACE_COUNTER("gpu", "queued", count); } while (false);'
            )
        )
        self.assertFalse(
            MODULE.is_product_producer_source(
                'config.gpu_evidence_id = "gpu_evidence_id";'
            )
        )
        self.assertFalse(
            MODULE.is_product_producer_source(
                'PULP_TRACE_SCOPE_NAMED("state", "pointer_dispatch");'
            )
        )
        self.assertFalse(
            MODULE.is_product_producer_source(
                'PULP_TRACE_SCOPE_NAMED_ARGS("render", "frame", '
                '"description", "gpu_present");'
            )
        )
        async_pair = (
            'PULP_TRACE_BEGIN("gpu", "gpu_async_submit");\n'
            'PULP_TRACE_END("gpu");'
        )
        self.assertEqual(
            MODULE.product_producer_signatures(async_pair),
            ('PULP_TRACE_BEGIN("gpu", "gpu_async_submit");',),
        )
        self.assertFalse(
            MODULE.is_product_producer_source('PULP_TRACE_END("gpu");')
        )
        self.assertFalse(
            MODULE.is_product_producer_source(
                '// PULP_TRACE_SCOPE_NAMED("gpu", "not_a_call");\n'
                'const char* text = "PULP_TRACE_SCOPE_NAMED(\\\"gpu\\\", '
                '\\\"also_not_a_call\\\");";'
            )
        )
        self.assertEqual(
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("gpu", /* incidental */ "gpu_submit");'
            ),
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit");'
            ),
        )
        self.assertEqual(
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit") /* note */;'
            ),
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit");'
            ),
        )
        with self.assertRaisesRegex(ValueError, "terminating semicolon"):
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit") /* note */'
            )
        oversized = (
            'PULP_TRACE_SCOPE_NAMED("gpu", "'
            + ("x" * MODULE.MAX_PRODUCT_TRACE_CALL_BYTES)
            + '");'
        )
        with self.assertRaisesRegex(ValueError, "exceeds the bounded scan"):
            MODULE.product_producer_signatures(oversized)
        with self.assertRaisesRegex(ValueError, "adjacent string literals"):
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("render", "g" "pu_submit");'
            )
        with self.assertRaisesRegex(ValueError, "literal event name"):
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_NAMED("render", GPU_STAGE_NAME);'
            )
        with self.assertRaisesRegex(ValueError, "dynamic trace call"):
            MODULE.product_producer_signatures(
                'PULP_TRACE_SCOPE_DYNAMIC("render", stage_name);'
            )

    def test_product_producer_delta_catches_gpu_call_without_evidence_literal(self):
        before = 'PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit");'
        after = before + '\nPULP_TRACE_SCOPE_NAMED("gpu", "pipeline_compile");'
        before_signatures = MODULE.product_producer_signatures(before)
        after_signatures = MODULE.product_producer_signatures(after)
        self.assertTrue(
            MODULE.has_added_product_producer(before_signatures, after_signatures)
        )
        replacement = MODULE.product_producer_signatures(
            'PULP_TRACE_SCOPE_NAMED("gpu", "pipeline_compile");'
        )
        self.assertEqual(len(before_signatures), len(replacement))
        self.assertTrue(
            MODULE.has_added_product_producer(before_signatures, replacement)
        )

    def test_product_producer_must_have_independent_package_authority(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        path = "inspect/src/control_gpu_health_provider.cpp"
        with (
            mock.patch.object(MODULE, "_a3_authority_paths", return_value=(set(), "a" * 40)),
            mock.patch.object(MODULE, "_non_a2t_producer_authorities", return_value={}),
        ):
            with self.assertRaisesRegex(ValueError, "unclassified product producer"):
                MODULE.classify_non_a2t_product_producers(ROOT, head, {path})

    def test_product_producer_introduction_must_touch_package_authority(self):
        head = MODULE._git_text(ROOT, "rev-parse", "HEAD")
        path = "inspect/src/control_gpu_health_provider.cpp"
        with (
            mock.patch.object(
                MODULE, "_a3_authority_paths", return_value=({path}, "a" * 40)
            ),
            mock.patch.object(
                MODULE, "_producer_introduction",
                return_value=("b" * 40, "feat(gpu): unrelated producer"),
            ),
            mock.patch.object(MODULE, "_revision_changed_paths", return_value={path}),
            mock.patch.object(MODULE, "_non_a2t_producer_authorities", return_value={}),
        ):
            with self.assertRaisesRegex(ValueError, "unclassified product producer"):
                MODULE.classify_non_a2t_product_producers(ROOT, head, {path})


class A2TBudgetEventTests(unittest.TestCase):
    """The soft history budget against real base and head trees."""

    SCOPE = {"scoped/file.txt"}

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        self.git("init", "-q", "-b", "main")
        self.git("config", "user.email", "t@example.com")
        self.git("config", "user.name", "t")
        (self.repo / "scoped").mkdir()
        (self.repo / "scoped/file.txt").write_text("a\n", encoding="utf-8")
        (self.repo / "other.txt").write_text("a\n", encoding="utf-8")
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "base")
        self.base = self.git("rev-parse", "HEAD")

    def git(self, *args):
        return MODULE._git_text(self.repo, *args)

    def merge_with(self, path, text):
        self.git("checkout", "-q", "-b", "pr-" + path.replace("/", "-"), self.base)
        (self.repo / path).write_text(text, encoding="utf-8")
        self.git("commit", "-q", "-am", "change")
        head = self.git("rev-parse", "HEAD")
        self.git("checkout", "-q", "--detach", self.base)
        self.git("merge", "-q", "--no-ff", "-m", "merge", head)
        return self.git("rev-parse", "HEAD")

    def touched(self, merge, base=None, event="pull_request"):
        env = {"GITHUB_EVENT_NAME": event, "PULP_A2T_SCOPE_DIFF_BASE": self.base if base is None else base}
        with mock.patch.dict(os.environ, env, clear=False):
            return MODULE.a2t_scope_touched_by_event(self.repo, merge, self.SCOPE)

    def over_budget(self, count=450):
        return {"count": count, "limit": 512, "headroom": 512 - count, "budget": 384}

    def failure(self, merge, **kwargs):
        return MODULE.a2t_history_budget_failure(self.over_budget(), self.touched(merge, **kwargs))

    def test_an_unrelated_change_above_the_soft_budget_passes(self):
        self.assertIsNone(self.failure(self.merge_with("other.txt", "b\n")))

    def test_a_scoped_change_above_the_soft_budget_fails(self):
        self.assertIn("soft budget", self.failure(self.merge_with("scoped/file.txt", "b\n")))

    def test_the_hard_limit_still_fails_an_unrelated_change(self):
        merge = self.merge_with("other.txt", "b\n")
        failure = MODULE.a2t_history_budget_failure(self.over_budget(513), self.touched(merge))
        self.assertIn("hard limit", failure)

    def test_merge_group_and_verified_dispatch_use_the_same_binding(self):
        merge = self.merge_with("other.txt", "b\n")
        for event in ("merge_group", "workflow_dispatch"):
            self.assertFalse(self.touched(merge, event=event), event)

    def test_a_base_that_is_not_the_merge_trees_first_parent_keeps_enforcing(self):
        merge = self.merge_with("other.txt", "b\n")
        # The head's own second parent resolves, yet it is not the event's base.
        self.assertTrue(self.touched(merge, base=self.git("rev-parse", merge + "^2")))

    def test_a_revision_name_or_empty_base_keeps_enforcing(self):
        merge = self.merge_with("other.txt", "b\n")
        for base in ("", "HEAD", "main", self.base[:12], self.base.upper()):
            self.assertTrue(self.touched(merge, base=base), base)

    def test_other_events_keep_enforcing(self):
        merge = self.merge_with("other.txt", "b\n")
        self.assertTrue(self.touched(merge, event="push"))



if __name__ == "__main__":
    unittest.main()
