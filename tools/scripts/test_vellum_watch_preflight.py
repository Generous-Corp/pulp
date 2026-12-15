#!/usr/bin/env python3
"""Tests for the local Vellum watch-event gate.

The gate's whole value is that it fires BEFORE a push and says exactly what
event to add, and its whole risk is that a local copy of a trusted-root checker
manufactures a false red on a required-gate surface. Both properties are covered here, in throwaway git
repositories seeded with this repo's real acceptance artefact and checker — no
network, no build, and no dependency on this checkout's branch state.
"""

from __future__ import annotations

import concurrent.futures
import io
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PREFLIGHT = ROOT / "tools" / "scripts" / "vellum_watch_preflight.py"
FREEZE_CHECKER = ROOT / "tools" / "scripts" / "vellum_freeze_check.py"
# Everything vellum_freeze_check.py reads, seeded verbatim from this checkout.
FREEZE_SEED = (
    "tools/scripts/vellum_freeze_check.py",
    ".agents/skills/pulp-vellum-change-routing",
    ".github/vellum-ownership.json",
    "docs/contracts/vellum-initial-cut-manifest.json",
)
CHANGE_EVENT_DIR_REL = ".github/vellum-change-events"
# A path in a `framework-authoritative-transferred` slice — the path that sent
# a real pull request red on `Vellum freeze`. It is also under a watched
# family, so a fully green range needs a watch event as well.
SLICE_PATH = "core/view/src/pointer_dispatch.cpp"
SLICE_ID = "retained-ui-kernel"
SLICE_WATCH_FAMILIES = ["render-assets-and-backends"]
CHECKER = ROOT / "tools" / "scripts" / "vellum_expansion_watch_check.py"
WATCH_DIR = ROOT / ".github" / "vellum-expansion-watch"
EVENT_DIR_REL = ".github/vellum-expansion-watch-events"

# A path inside EXPECTED_SCOPES, and one outside it. If the selectors are ever
# re-pinned these are the two lines to re-derive; test_the_fixture_paths_are_
# still_classified_as_expected fails loudly rather than silently passing.
WATCHED_PATH = "tools/import-design/fixture_probe.py"
WATCHED_FAMILIES = ["design-output-and-packaging", "design-source-ingest"]
UNWATCHED_PATH = "docs/guides/fixture-probe.md"


def _git(repo: Path, *args: str) -> str:
    out = subprocess.run(
        ["git", "-C", str(repo), *args],
        check=True, capture_output=True, text=True, encoding="utf-8"
    )
    return out.stdout.strip()


class _PreflightRepo:
    """A throwaway repo seeded with the real watch acceptance and checker."""

    def setUp(self) -> None:
        if not CHECKER.is_file() or not WATCH_DIR.is_dir():
            self.skipTest("this checkout has no Vellum watch acceptance to seed from")
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name) / "repo"
        self.repo.mkdir()
        _git(self.repo, "init", "-q", "-b", "main")
        _git(self.repo, "config", "user.email", "fixture@example.invalid")
        _git(self.repo, "config", "user.name", "Fixture")
        # Seed the real acceptance and the real checker: load_acceptance pins
        # their SHA-256, so a hand-written stand-in would not load.
        (self.repo / ".github").mkdir()
        shutil.copytree(WATCH_DIR, self.repo / ".github" / "vellum-expansion-watch")
        (self.repo / EVENT_DIR_REL).mkdir(parents=True)
        (self.repo / "tools" / "scripts").mkdir(parents=True)
        shutil.copy2(CHECKER, self.repo / "tools" / "scripts" / CHECKER.name)
        self._commit("seed the watch acceptance")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _write(self, rel: str, text: str) -> None:
        path = self.repo / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def _commit(self, message: str) -> str:
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", message)
        return _git(self.repo, "rev-parse", "HEAD")

    def _run(self, base: str = "main", head: str = "HEAD",
             *extra: str) -> tuple[int, str]:
        """Invoke the preflight as the hooks do: as a subprocess, from the repo."""
        completed = subprocess.run(
            ["python3", str(PREFLIGHT), "--repo", str(self.repo),
             "--base", base, "--head", head, *extra],
            cwd=self.repo, check=False, capture_output=True, text=True, encoding="utf-8"
        )
        return completed.returncode, completed.stdout + completed.stderr

    def _event(self, event_id: str, families: list[str]) -> str:
        import json
        checker = self._import_checker()
        return json.dumps({
            "schema_version": 1,
            "kind": "authority-expansion-watch-change",
            "event_id": event_id,
            "created_at": "2026-09-20T00:00:00Z",
            "acceptance_id": "full-design-import-render-v1-pulp-watch",
            "acceptance_sha256": checker.EXPECTED_ACCEPTANCE_SHA256,
            "capability_families": sorted(families),
            "rationale": "Fixture event for the advisory pre-push hint's own tests.",
            "tests": ["vellum-watch-preflight"],
            "disposition": "watch-only-no-authority",
            "authority_effect": "none",
        }, indent=2) + "\n"

    @staticmethod
    def _import_checker():
        import importlib.util
        spec = importlib.util.spec_from_file_location("_fixture_checker", CHECKER)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module


class VellumWatchPreflightTest(_PreflightRepo, unittest.TestCase):
    # ── the path filter ────────────────────────────────────────────────────

    def test_the_fixture_paths_are_still_classified_as_expected(self) -> None:
        """Control for every other test in this file.

        If the pinned selectors move, WATCHED_PATH could silently stop being
        watched — and then the "no hint" assertions below would all pass for
        the wrong reason.
        """
        checker = self._import_checker()
        scopes, _ = checker.load_acceptance(ROOT)
        self.assertIsNotNone(scopes, "the acceptance did not load from this checkout")
        self.assertEqual(
            sorted(checker._affected(scopes, {WATCHED_PATH})), WATCHED_FAMILIES)
        self.assertEqual(checker._affected(scopes, {UNWATCHED_PATH}), set())

    def test_a_range_touching_nothing_watched_is_silent(self) -> None:
        self._write(UNWATCHED_PATH, "an ordinary docs edit\n")
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._commit("docs: an edit outside every watched tree")
        code, output = self._run()
        self.assertEqual(code, 0)
        self.assertEqual(output.strip(), "", msg=f"unexpected output:\n{output}")

    def test_a_range_touching_a_watched_tree_names_the_families(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        code, output = self._run()
        self.assertEqual(code, 10)
        for family in WATCHED_FAMILIES:
            self.assertIn(family, output)
        self.assertIn("ADVISORY", output)  # without --enforce
        # The trap that makes a correct event file look broken.
        self.assertIn("COMMIT RANGE", output)
        # The hint must route to the authoring rules, not just complain.
        self.assertIn("pulp-vellum-change-routing", output)
        # And to the command that reproduces CI's verdict exactly.
        self.assertIn("vellum_expansion_watch_check.py", output)
        self.assertIn("merge-base", output)

    def _stacked_on_parent(self) -> None:
        """topic is stacked on parent, an unmerged branch on the remote whose
        commit adds the watch event; topic makes its own watched change."""
        _git(self.repo, "checkout", "-q", "-b", "parent")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n")
        self._write(f"{EVENT_DIR_REL}/20260920-parent.json",
                    self._event("20260920-parent", WATCHED_FAMILIES))
        parent = self._commit("feat: the parent PR, with its event")
        _git(self.repo, "update-ref", "refs/remotes/origin/parent", parent)
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n# and topic's\n")
        self._commit("feat: topic, stacked on parent")

    def test_coverage_borrowed_from_a_stacked_parent_branch_warns(self) -> None:
        self._stacked_on_parent()
        code, output = self._run()
        # Covered, so nothing is owed and nothing blocks; the warning names the
        # parent branch and says to add the event once the parent has merged.
        self.assertEqual(code, 0, output)
        self.assertIn("origin/parent", output)
        self.assertIn("stacked on unmerged work", output)
        self.assertIn("do not enqueue", output)

    def test_an_event_only_this_branch_carries_does_not_warn(self) -> None:
        # Control: the event commit is on topic's own upstream and on no other
        # remote branch, so the coverage is topic's own.
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        own = self._commit("feat: touch a watched tree, with its event")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", own)
        code, output = self._run()
        self.assertEqual(code, 0, output)
        self.assertNotIn("stacked", output)

    def test_the_parent_of_a_stack_does_not_warn(self) -> None:
        # Control: run on parent, with a child branch stacked on it on the
        # remote. The child holds parent's event commit, but it holds parent's
        # head too, so parent is not borrowing anything.
        self._stacked_on_parent()
        child = _git(self.repo, "rev-parse", "HEAD")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", child)
        _git(self.repo, "checkout", "-q", "parent")
        code, output = self._run()
        self.assertEqual(code, 0, output)
        self.assertNotIn("stacked", output)
        self.assertNotIn("origin/topic", output)

    def test_a_non_origin_remote_is_ignored_like_origin(self) -> None:
        # Control: GitHub is "dr" here, as on some hosts. The branch's own
        # pushed copy and its upstream live under dr/ and must not count.
        _git(self.repo, "remote", "add", "dr", "https://example.invalid/repo.git")
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        own = self._commit("feat: touch a watched tree, with its event")
        # The pushed copy is one commit behind, so it holds the event commit
        # but not this head: only the ignore list keeps it from counting.
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n# and more\n")
        self._commit("feat: a follow-up on topic, not yet pushed")
        _git(self.repo, "update-ref", "refs/remotes/dr/topic", own)
        _git(self.repo, "update-ref", "refs/remotes/dr/main",
             _git(self.repo, "rev-parse", "main"))
        _git(self.repo, "config", "branch.topic.remote", "dr")
        _git(self.repo, "config", "branch.topic.merge", "refs/heads/topic")
        code, output = self._run()
        self.assertEqual(code, 0, output)
        self.assertNotIn("stacked", output)
        # And a real parent under dr/ is still named.
        _git(self.repo, "checkout", "-q", "main")
        _git(self.repo, "checkout", "-q", "-b", "parent")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n")
        self._write(f"{EVENT_DIR_REL}/20260920-parent.json",
                    self._event("20260920-parent", WATCHED_FAMILIES))
        parent = self._commit("feat: the parent PR, with its event")
        _git(self.repo, "update-ref", "refs/remotes/dr/parent", parent)
        _git(self.repo, "checkout", "-q", "-b", "child")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n# and child's\n")
        self._commit("feat: child, stacked on parent")
        code, output = self._run()
        self.assertEqual(code, 0, output)
        self.assertIn("dr/parent", output)

    def test_an_unstacked_covered_branch_does_not_warn(self) -> None:
        # Control: the same covered change on a branch no remote ref contains.
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        self._commit("feat: touch a watched tree, with its event")
        code, output = self._run()
        self.assertEqual(code, 0, output)
        self.assertNotIn("stacked", output)

    def test_a_committed_event_covering_the_families_clears_the_hint(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        self._commit("feat: touch a watched tree, with its event")
        code, output = self._run()
        self.assertEqual(code, 0, msg=output)
        self.assertIn("cover", output)

    def test_an_uncommitted_event_does_not_clear_the_hint(self) -> None:
        """The second-order trap, asserted rather than only documented.

        The checker reads the commit range, so an event written but not
        committed scores exactly like a missing one. A reader who does not know
        that debugs a correct file.
        """
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        # Written, deliberately NOT committed.
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        code, output = self._run()
        self.assertEqual(code, 10)
        self.assertIn("COMMIT RANGE", output)

    # ── the constraint that keeps it from manufacturing false reds ─────────

    def test_the_base_is_the_merge_base_not_the_base_refs_tip(self) -> None:
        """A stale branch must not inherit main's later changes.

        Comparing against `origin/main`'s tip instead of the merge-base is what
        produced spurious `watch events are append-only` verdicts before. Here
        it would also misattribute main's watched edit to this branch.
        """
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(UNWATCHED_PATH, "an ordinary docs edit\n")
        self._commit("docs: an edit outside every watched tree")
        # main moves on, touching a watched tree AND adding its own event.
        _git(self.repo, "checkout", "-q", "main")
        self._write(WATCHED_PATH, "# main's own edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-main.json",
                    self._event("20260920-main", WATCHED_FAMILIES))
        self._commit("feat: main touches a watched tree")
        _git(self.repo, "checkout", "-q", "topic")

        code, output = self._run(base="main")
        self.assertEqual(
            code, 0,
            msg="the stale branch inherited main's watched change — the base is "
                f"not the merge-base:\n{output}")
        self.assertEqual(output.strip(), "")

        # Control: the instrument is live. Measured against main's TIP, the
        # same branch and the same command do produce a finding.
        checker = self._import_checker()
        tip = _git(self.repo, "rev-parse", "main")
        head = _git(self.repo, "rev-parse", "HEAD")
        report = checker.verify(self.repo, tip, head)
        self.assertEqual(
            report["status"], "fail",
            msg="the tip-based comparison came back clean, so this test would "
                "pass even if the preflight used the tip")

    # ── the exact event to add ─────────────────────────────────────────────

    def _suggested_event(self, output: str) -> dict:
        import json
        start = output.index("{")
        end = output.index("\n       }") + len("\n       }")
        return json.loads(output[start:end])

    def test_an_uncovered_change_prints_the_exact_event_json(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write("tools/import-design/test_fixture_probe.py", "# a test\n")
        self._commit("feat: touch a watched tree")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 10, msg=output)
        self.assertIn("BLOCKING", output)
        event = self._suggested_event(output)
        checker = self._import_checker()
        self.assertEqual(event["capability_families"], WATCHED_FAMILIES)
        self.assertEqual(event["acceptance_id"], "full-design-import-render-v1-pulp-watch")
        self.assertEqual(event["acceptance_sha256"], checker.EXPECTED_ACCEPTANCE_SHA256)
        self.assertEqual(event["disposition"], "watch-only-no-authority")
        self.assertEqual(event["authority_effect"], "none")
        self.assertIn("python3 tools/import-design/test_fixture_probe.py", event["tests"])
        self.assertTrue(event["event_id"].endswith("-topic-watch"), event["event_id"])
        # Every key the checker demands, and nothing else: with a real rationale
        # the suggestion must validate as-is.
        event["rationale"] = "A fixture rationale long enough to satisfy the checker."
        self.assertEqual(
            checker.validate_event(event, f"{event['event_id']}.json"),
            set(WATCHED_FAMILIES))

    def test_write_event_creates_an_event_that_clears_the_gate(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        code, output = self._run(
            "main", "HEAD", "--write-event", "--event-id", "20261002-fixture-watch",
            "--rationale", "Fixture change under a watched tree; watch-only, no authority moves.")
        self.assertEqual(code, 0, msg=output)
        written = self.repo / EVENT_DIR_REL / "20261002-fixture-watch.json"
        self.assertTrue(written.is_file(), output)
        self._commit("ci: record the watch event")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 0, msg=output)
        # And the authoritative checker agrees on the same range.
        checker = self._import_checker()
        report = checker.verify(
            self.repo, _git(self.repo, "merge-base", "main", "HEAD"),
            _git(self.repo, "rev-parse", "HEAD"))
        self.assertEqual(report["status"], "pass", msg=report)

    def test_write_event_refuses_a_placeholder_rationale(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        for rationale in ("too short", "<REPLACE: something long enough to pass>"):
            code, output = self._run("main", "HEAD", "--write-event",
                                     "--rationale", rationale)
            self.assertEqual(code, 2, msg=output)
        self.assertEqual(list((self.repo / EVENT_DIR_REL).iterdir()), [])

    def test_write_event_with_nothing_owed_writes_nothing(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(UNWATCHED_PATH, "an ordinary docs edit\n")
        self._commit("docs: an edit outside every watched tree")
        code, output = self._run("main", "HEAD", "--write-event", "--rationale",
                                 "Nothing is owed here, so nothing must be written.")
        self.assertEqual(code, 0, msg=output)
        self.assertEqual(list((self.repo / EVENT_DIR_REL).iterdir()), [])

    def test_an_over_claiming_event_is_named(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture",
                                WATCHED_FAMILIES + ["design-ir-contract"]))
        self._commit("feat: touch a watched tree, over-claiming")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 10, msg=output)
        self.assertIn("design-ir-contract", output)
        self.assertIn("EXACT", output)

    # ── the freeze job's inventories ───────────────────────────────────────

    def _verifier(self, rel: str, *, stale: bool) -> None:
        body = ("import sys\nprint('inventory is stale; run --write', file=sys.stderr)\n"
                "sys.exit(1)\n") if stale else "print('ok')\n"
        self._write(rel, body)

    def test_a_stale_inventory_fails_with_its_regenerate_command(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._verifier("tools/scripts/pulp_tooling_disposition.py", stale=True)
        self._verifier("tools/scripts/generate_vellum_ownership_projection.py", stale=False)
        self._commit("chore: a tooling change")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 11, msg=output)
        self.assertIn("python3 tools/scripts/pulp_tooling_disposition.py --write", output)
        self.assertIn("inventory is stale", output)
        self.assertNotIn("ownership projection is stale", output)

    def test_current_inventories_pass_and_absent_ones_are_skipped(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._verifier("tools/scripts/pulp_tooling_disposition.py", stale=False)
        self._commit("chore: a tooling change")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 0, msg=output)

    def test_a_verifier_that_cannot_run_is_not_reported_stale(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write("tools/scripts/pulp_tooling_disposition.py",
                    "import sys\nprint('pulp-tooling-disposition: PyYAML is not installed for "
                    "/x/python3; install it', file=sys.stderr)\nsys.exit(3)\n")
        self._commit("chore: a tooling change")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 13, msg=output)
        self.assertIn("could not be verified", output)
        self.assertIn("PyYAML is not installed for /x/python3", output)
        self.assertNotIn("is stale", output)
        self.assertNotIn("--write", output)

    def test_an_unverifiable_inventory_never_masks_an_owed_export_event(self) -> None:
        """Exit 13 is listed NOT CHECKED by the callers, so it ranks last.

        Ranked above exit 14/15 it would hide a real owed export event behind a
        status the callers no longer block on.
        """
        import importlib.util
        spec = importlib.util.spec_from_file_location("_preflight_under_test", PREFLIGHT)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        quiet = {"run": lambda *a, **k: module.NOTHING_OWED,
                 "run_freeze": lambda *a, **k: module.NOTHING_OWED}
        for extra, expected in ((module.EXPORT_OWED, 14),
                                (module.UNIT_HEADERS_WRONG, 15),
                                (module.NOTHING_OWED, 13)):
            patches = dict(quiet,
                           run_unit_and_export=lambda *a, _e=extra, **k: _e,
                           check_inventories=lambda *a, **k: module.INVENTORY_UNVERIFIED)
            saved = {k: getattr(module, k) for k in patches}
            try:
                for k, v in patches.items():
                    setattr(module, k, v)
                code = module.main(["--repo", str(self.repo), "--base", "main",
                                    "--head", "HEAD", "--inventories"])
            finally:
                for k, v in saved.items():
                    setattr(module, k, v)
            self.assertEqual(code, expected)

    def test_an_owed_event_and_a_stale_inventory_are_both_reported(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._verifier("tools/scripts/pulp_tooling_disposition.py", stale=True)
        self._commit("feat: touch a watched tree and a tooling inventory")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 10, msg=output)
        self.assertIn("--write-event", output)
        self.assertIn("pulp_tooling_disposition.py --write", output)

    # ── only a positive verdict blocks ─────────────────────────────────────

    def test_a_missing_checker_yields_no_verdict_and_no_traceback(self) -> None:
        (self.repo / "tools" / "scripts" / CHECKER.name).unlink()
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        code, output = self._run()
        self.assertEqual(code, 20)
        self.assertNotIn("Traceback", output)

    def test_an_unresolvable_range_yields_no_verdict(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._commit("feat: touch a watched tree")
        code, output = self._run(base="refs/heads/no-such-branch")
        self.assertEqual(code, 20)
        self.assertNotIn("Traceback", output)

    def test_the_callers_block_only_on_an_owed_event(self) -> None:
        """Both shared enforcement surfaces fail on exit 10 and on nothing else.

        Exit 20 ("no verdict") must never block: a local copy of a trusted-root
        checker that cannot reach a verdict has no business refusing a push.
        Asserted at the call site, because that is where a later edit would
        break it.
        """
        import re
        for rel in ("tools/scripts/gates.sh", ".githooks/pre-push"):
            source = (ROOT / rel).read_text(encoding="utf-8")
            self.assertIn("vellum_watch_preflight.py", source,
                          msg=f"{rel} does not run the Vellum gate")
            # Both call sites reach the script through a variable, so scanning
            # for the literal filename finds only the assignment. Resolve one
            # hop of indirection and require a real invocation line.
            names = {"vellum_watch_preflight.py"}
            for match in re.finditer(
                    r'^\s*([A-Za-z_][A-Za-z0-9_]*)=.*vellum_watch_preflight\.py',
                    source, re.MULTILINE):
                names.add(match.group(1))
            invocations = [
                line for line in source.splitlines()
                if any(n in line for n in names)
                and not re.match(r'^\s*[A-Za-z_][A-Za-z0-9_]*=', line)
                and not line.lstrip().startswith(("#", "echo"))
                and not line.lstrip().startswith("if [ -f")
            ]
            self.assertTrue(all("--enforce" in line for line in invocations),
                            msg=f"{rel}: an invocation runs without --enforce")
            self.assertEqual(
                len(invocations), 1,
                msg=f"{rel}: expected exactly one --enforce invocation")
            self.assertNotIn("|| true", invocations[0],
                             msg=f"{rel} discards the gate's verdict")
            block = source[source.index(invocations[0]):][:700]
            self.assertIn("--inventories", invocations[0],
                          msg=f"{rel} does not verify the freeze inventories")
            self.assertRegex(
                block,
                r'vellum_rc"? -eq 10 \] \|\| \[ "\$vellum_rc"? -eq 11 \] '
                r'\|\| \[ "\$vellum_rc"? -eq 12 \] \|\|\s+\[ "\$vellum_rc"? -eq 14 \] '
                r'\|\| \[ "\$vellum_rc"? -eq 15 \];'
                r' then\s+(?:fail=1|gate_fail|prepush_fail)',
                msg=f"{rel} does not fail on an owed watch event, a stale "
                    "inventory, an owed change event, an owed export event, "
                    "or a wrong unit header list")
            self.assertRegex(
                block, r'elif \[ "\$vellum_rc"? -eq 13 \]; then\s+echo [^\n]*NOT CHECKED',
                msg=f"{rel} must list an unverifiable inventory NOT CHECKED, "
                    "never fail it and never pass it silently")
            self.assertNotRegex(block, r"-eq 20|-ne 0|-gt 0",
                                msg=f"{rel} blocks on a no-verdict exit")


class VellumFreezePreflightTest(_PreflightRepo, unittest.TestCase):
    """The change-event half: `vellum_freeze_check.py`, run like `Vellum freeze`."""

    def setUp(self) -> None:
        super().setUp()
        for rel in FREEZE_SEED:
            if not (ROOT / rel).exists():
                self.skipTest(f"this checkout has no {rel} to seed from")
        for rel in FREEZE_SEED:
            source, target = ROOT / rel, self.repo / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            if source.is_dir():
                shutil.copytree(source, target)
            else:
                shutil.copy2(source, target)
        self._commit("seed the Vellum ownership projection and freeze checker")
        _git(self.repo, "checkout", "-q", "-b", "topic")

    @staticmethod
    def _import_freeze():
        import importlib.util
        import sys
        spec = importlib.util.spec_from_file_location("_fixture_freeze", FREEZE_CHECKER)
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module
        spec.loader.exec_module(module)
        return module

    def _change_event(self, event_id: str, slices: list[str],
                      rationale: str = "Fixture slice edit; Pulp-only, no "
                                       "authority boundary moves.") -> str:
        import json
        return json.dumps({
            "schema_version": 1,
            "event_id": event_id,
            "kind": "change",
            "created_at": "2026-09-20T00:00:00Z",
            "slices": sorted(slices),
            "rationale": rationale,
            "tests": ["Vellum freeze"],
            "disposition": "pulp-only",
        }, indent=2) + "\n"

    def _watch_event_for_slice_path(self) -> None:
        self._write(f"{EVENT_DIR_REL}/20260920-slice-watch.json",
                    self._event("20260920-slice-watch", SLICE_WATCH_FAMILIES))

    def _freeze_suggestion(self, output: str) -> dict:
        import json
        marker = f"{CHANGE_EVENT_DIR_REL}/"
        tail = output[output.index(marker):]
        start = tail.index("{")
        end = tail.index("\n       }") + len("\n       }")
        return json.loads(tail[start:end])

    def test_the_slice_path_is_still_classified_as_expected(self) -> None:
        """Control: if the ownership map moves, every assertion below would
        otherwise pass for the wrong reason."""
        import json
        freeze = self._import_freeze()
        mapping = json.loads((ROOT / ".github/vellum-ownership.json").read_text(encoding="utf-8"))
        self.assertEqual(list(freeze.affected_slices([mapping], [SLICE_PATH])),
                         [SLICE_ID])
        self.assertEqual(freeze.affected_slices([mapping], [UNWATCHED_PATH]), {})

    def test_a_slice_change_without_a_change_event_fails_with_the_json(self) -> None:
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._write("test/test_pointer_dispatch.cpp", "// its test\n")
        self._watch_event_for_slice_path()
        self._commit("fix: touch a transferred slice")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 12, msg=output)
        self.assertIn("vellum-freeze (BLOCKING", output)
        self.assertIn(SLICE_ID, output)
        self.assertIn(SLICE_PATH, output)
        self.assertIn("--write-change-event", output)
        event = self._freeze_suggestion(output)
        self.assertEqual(event["slices"], [SLICE_ID])
        self.assertEqual(event["disposition"], "pulp-only")
        self.assertEqual(event["kind"], "change")
        self.assertTrue(event["rationale"].startswith("<REPLACE"), event)
        self.assertIn("ctest --test-dir build -R pulp-test-pointer-dispatch",
                      event["tests"])
        self.assertIn("Vellum freeze", event["tests"])
        self.assertEqual(event["event_id"], event["event_id"].lower())
        # With a real rationale the suggestion must validate as-is.
        freeze = self._import_freeze()
        event["rationale"] = "A fixture rationale long enough to be a real one."
        freeze.validate_event(event, f"{CHANGE_EVENT_DIR_REL}/{event['event_id']}.json")

    def test_a_committed_change_event_passes(self) -> None:
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._watch_event_for_slice_path()
        self._write(f"{CHANGE_EVENT_DIR_REL}/20260920-slice-fixture.json",
                    self._change_event("20260920-slice-fixture", [SLICE_ID]))
        self._commit("fix: touch a transferred slice, with its events")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 0, msg=output)
        self.assertNotIn("vellum-freeze", output)

    def test_an_uncommitted_change_event_still_fails(self) -> None:
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._watch_event_for_slice_path()
        self._commit("fix: touch a transferred slice")
        self._write(f"{CHANGE_EVENT_DIR_REL}/20260920-slice-fixture.json",
                    self._change_event("20260920-slice-fixture", [SLICE_ID]))
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 12, msg=output)
        self.assertIn("COMMIT RANGE", output)

    def test_a_committed_placeholder_rationale_fails(self) -> None:
        """The checker accepts any non-empty rationale, so only this catches it."""
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._watch_event_for_slice_path()
        rel = f"{CHANGE_EVENT_DIR_REL}/20260920-slice-fixture.json"
        self._write(rel, self._change_event(
            "20260920-slice-fixture", [SLICE_ID],
            rationale="<REPLACE: what changed in the slice>"))
        self._commit("fix: touch a transferred slice, placeholder event")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 12, msg=output)
        self.assertIn(rel, output)
        self.assertIn("placeholder rationale", output)

    def test_write_change_event_creates_an_event_that_clears_the_gate(self) -> None:
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._watch_event_for_slice_path()
        self._commit("fix: touch a transferred slice")
        code, output = self._run(
            "main", "HEAD", "--write-change-event", "--event-id",
            "20261003-slice-fixture",
            "--rationale", "Fixture edit in a transferred slice; Pulp-only, no authority moves.")
        self.assertEqual(code, 0, msg=output)
        written = self.repo / CHANGE_EVENT_DIR_REL / "20261003-slice-fixture.json"
        self.assertTrue(written.is_file(), output)
        self._commit("ci: record the change event")
        code, output = self._run("main", "HEAD", "--enforce", "--inventories")
        self.assertEqual(code, 0, msg=output)
        # And the authoritative checker agrees on the same range.
        done = subprocess.run(
            ["python3", "tools/scripts/vellum_freeze_check.py",
             "--base", _git(self.repo, "merge-base", "main", "HEAD"),
             "--head", _git(self.repo, "rev-parse", "HEAD"), "--output", os.devnull],
            cwd=self.repo, capture_output=True, text=True, check=False, encoding="utf-8")
        self.assertEqual(done.returncode, 0, msg=done.stderr)

    def test_write_change_event_refuses_a_placeholder_or_nothing_owed(self) -> None:
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._commit("fix: touch a transferred slice")
        for rationale in ("too short", "<REPLACE: something long enough to pass>"):
            code, output = self._run("main", "HEAD", "--write-change-event",
                                     "--rationale", rationale)
            self.assertEqual(code, 2, msg=output)
        self.assertFalse((self.repo / CHANGE_EVENT_DIR_REL).exists())
        _git(self.repo, "checkout", "-q", "-b", "docs-only", "main")
        self._write(UNWATCHED_PATH, "an ordinary docs edit\n")
        self._commit("docs: outside every slice")
        code, output = self._run("main", "HEAD", "--write-change-event", "--rationale",
                                 "Nothing is owed here, so nothing must be written.")
        self.assertEqual(code, 0, msg=output)
        self.assertFalse((self.repo / CHANGE_EVENT_DIR_REL).exists())

    def test_the_freeze_base_is_the_merge_base(self) -> None:
        """main's own slice change and event must not be charged to a stale branch."""
        self._write(UNWATCHED_PATH, "an ordinary docs edit\n")
        self._commit("docs: an edit outside every slice")
        _git(self.repo, "checkout", "-q", "main")
        self._write(SLICE_PATH, "// main's own slice edit\n")
        self._watch_event_for_slice_path()
        self._write(f"{CHANGE_EVENT_DIR_REL}/20260920-main-slice.json",
                    self._change_event("20260920-main-slice", [SLICE_ID]))
        self._commit("fix: main touches a transferred slice")
        _git(self.repo, "checkout", "-q", "topic")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 0, msg=output)
        self.assertEqual(output.strip(), "")
        # Control: against main's TIP the checker does refuse this branch.
        done = subprocess.run(
            ["python3", "tools/scripts/vellum_freeze_check.py",
             "--base", _git(self.repo, "rev-parse", "main"),
             "--head", _git(self.repo, "rev-parse", "HEAD"), "--output", os.devnull],
            cwd=self.repo, capture_output=True, text=True, check=False, encoding="utf-8")
        self.assertEqual(done.returncode, 1, msg="the tip comparison came back clean")

    def test_a_crashing_freeze_checker_never_blocks(self) -> None:
        self._write("tools/scripts/vellum_freeze_check.py", "raise SystemExit(3)\n")
        self._write(SLICE_PATH, "// a one-line edit in a transferred slice\n")
        self._watch_event_for_slice_path()
        self._commit("fix: touch a slice with a broken checker")
        code, output = self._run("main", "HEAD", "--enforce")
        self.assertEqual(code, 0, msg=output)
        self.assertNotIn("Traceback", output)


# ── unit header lists and export events ────────────────────────────────────


def _load_preflight():
    import importlib.util
    spec = importlib.util.spec_from_file_location("_fixture_preflight", PREFLIGHT)
    module = importlib.util.module_from_spec(spec)
    import sys
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


class UnitHeaderListTests(unittest.TestCase):
    """`check_unit_headers` mirrors the closure's header-list rule with no build."""

    def setUp(self) -> None:
        self.pf = _load_preflight()
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _unit(self, listed: list[str], on_disk: list[str], directory: str = "core/platform") -> None:
        lines = "\n".join(f"    {h}" for h in listed)
        cmake = self.root / directory / "CMakeLists.txt"
        cmake.parent.mkdir(parents=True, exist_ok=True)
        cmake.write_text(
            "# a comment mentioning include/pulp/platform/ghost.hpp is not an entry\n"
            f"set(PULP_PLATFORM_UNIT_HEADERS\n{lines}\n)\n"
            "set_property(TARGET pulp-platform PROPERTY PULP_UNIT_HEADERS ${PULP_PLATFORM_UNIT_HEADERS})\n",
            encoding="utf-8")
        for header in on_disk:
            path = self.root / directory / header
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n", encoding="utf-8")

    def test_a_listed_header_passes(self) -> None:
        self._unit(["include/pulp/platform/a.hpp", "include/pulp/platform/b.hpp"],
                   ["include/pulp/platform/a.hpp", "include/pulp/platform/b.hpp"])
        self.assertEqual(self.pf.check_unit_headers(self.root), [])

    def test_an_unlisted_header_fails_and_names_the_line_to_add(self) -> None:
        self._unit(["include/pulp/platform/a.hpp", "include/pulp/platform/c.hpp"],
                   ["include/pulp/platform/a.hpp", "include/pulp/platform/c.hpp",
                    "include/pulp/platform/b.hpp"])
        problems = self.pf.check_unit_headers(self.root)
        self.assertEqual(len(problems), 1, msg=problems)
        self.assertIn("core/platform/include/pulp/platform/b.hpp is not in "
                      "PULP_PLATFORM_UNIT_HEADERS", problems[0])
        self.assertIn("after `include/pulp/platform/a.hpp`", problems[0])
        self.assertIn("    include/pulp/platform/b.hpp", problems[0])

    def test_a_listed_header_that_is_gone_fails(self) -> None:
        self._unit(["include/pulp/platform/a.hpp", "include/pulp/platform/gone.hpp"],
                   ["include/pulp/platform/a.hpp"])
        problems = self.pf.check_unit_headers(self.root)
        self.assertEqual(len(problems), 1, msg=problems)
        self.assertIn("lists include/pulp/platform/gone.hpp, which does not exist", problems[0])

    def test_a_comment_or_variable_is_not_an_entry(self) -> None:
        # The comment names ghost.hpp; if it counted as an entry it would be
        # reported as a missing file.
        self._unit(["include/pulp/platform/a.hpp"], ["include/pulp/platform/a.hpp"])
        self.assertEqual(self.pf.check_unit_headers(self.root), [])

    def test_a_non_header_file_is_ignored(self) -> None:
        self._unit(["include/pulp/platform/a.hpp"],
                   ["include/pulp/platform/a.hpp", "include/pulp/platform/notes.txt"])
        self.assertEqual(self.pf.check_unit_headers(self.root), [])

    def test_a_design_unit_list_naming_a_missing_header_fails(self) -> None:
        cmake = self.root / "core/view/cmake/PulpDesignUnits.cmake"
        cmake.parent.mkdir(parents=True)
        cmake.write_text("set(PULP_DESIGN_IR_HEADERS\n    include/pulp/view/nope.hpp\n)\n",
                         encoding="utf-8")
        problems = self.pf.check_unit_headers(self.root)
        self.assertEqual(len(problems), 1, msg=problems)
        self.assertIn("PULP_DESIGN_IR_HEADERS lists include/pulp/view/nope.hpp", problems[0])

    def test_this_checkout_is_clean_and_the_checker_actually_read_its_lists(self) -> None:
        # Negative control: "no problems" is only evidence if the parser saw
        # real lists. Every single-unit directory must yield a non-empty list.
        self.assertEqual(self.pf.check_unit_headers(ROOT), [])
        for directory in self.pf.SINGLE_UNIT_DIRS:
            lists = self.pf.parse_header_lists(
                (ROOT / directory / "CMakeLists.txt").read_text(encoding="utf-8"))
            listed = [h for n, v in lists.items() if n.endswith("UNIT_HEADERS") for h in v]
            self.assertGreater(len(listed), 0, msg=directory)


NEEDS_REASON = "Fixture edit with no counterpart in Vellum's framework copy."


class ExportEventTests(unittest.TestCase):
    """The receipt-mode verdict becomes an event skeleton, and `--fix` writes it."""

    REPORT = {
        "status": "fail", "export_id": "20261102-0f616a440cec",
        # The framework transfer is in effect, so a false decision needs a claim.
        "transfer": "20261102-0f616a440cec",
        "missing": ["core/platform/src/b.cpp", "core/platform/src/a.cpp"],
        "owed": {"core/platform/src/a.cpp": "exported",
                 "core/platform/src/b.cpp": "added in an exported source directory"},
    }

    def setUp(self) -> None:
        self.pf = _load_preflight()
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self._real = self.pf.export_verdict
        self.pf.export_verdict = lambda *a, **k: (
            subprocess.CompletedProcess([], 1, "", "owed"), dict(self.REPORT))

    def tearDown(self) -> None:
        self.pf.export_verdict = self._real
        self._tmp.cleanup()

    def _run(self, **kwargs):
        out = io.StringIO()
        code = self.pf.run_unit_and_export(self.root, "origin/main", "HEAD", out, **kwargs)
        return code, out.getvalue()

    def test_an_owed_export_prints_the_skeleton_for_exactly_the_owed_paths(self) -> None:
        code, output = self._run()
        self.assertEqual(code, self.pf.EXPORT_OWED, msg=output)
        self.assertIn(".github/vellum-export-events/", output)
        self.assertIn('"kind": "exported-path-change"', output)
        self.assertIn('"receipt_export_id": "20261102-0f616a440cec"', output)
        self.assertLess(output.index("core/platform/src/a.cpp"),
                        output.index("core/platform/src/b.cpp"))
        self.assertIn("<DECIDE", output)
        self.assertIn("--fix-export-event", output)

    def test_fix_needs_a_decision_and_a_real_rationale(self) -> None:
        for kwargs in ({}, {"inherits": "true"}, {"inherits": "true", "rationale": "short"},
                       {"inherits": "true", "rationale": "<what changed and why it is safe>"}):
            code, _ = self._run(fix=True, **kwargs)
            self.assertEqual(code, self.pf.WRITE_REFUSED, msg=kwargs)
        self.assertFalse((self.root / ".github").exists())

    def test_fix_writes_a_valid_event_and_refuses_to_overwrite_it(self) -> None:
        import datetime as dt
        import json
        now = dt.datetime(2026, 11, 6, 12, 0, tzinfo=dt.timezone.utc)
        code, output = self._run(
            fix=True, inherits="false", needs_reason=NEEDS_REASON, event_id="20261106-example-change", now=now,
            rationale="Adds a platform helper Vellum's host does not call yet.")
        self.assertEqual(code, 0, msg=output)
        event = json.loads(
            (self.root / ".github/vellum-export-events/20261106-example-change.json").read_text(encoding="utf-8"))
        self.assertEqual(event["paths"], ["core/platform/src/a.cpp", "core/platform/src/b.cpp"])
        self.assertIs(event["vellum_inherits"], False)
        self.assertEqual(event["kind"], "exported-path-change")
        self.assertEqual(event["created_at"], "2026-11-06T12:00:00Z")
        code, _ = self._run(fix=True, inherits="false", needs_reason=NEEDS_REASON, event_id="20261106-example-change",
                            rationale="Adds a platform helper Vellum's host does not call yet.")
        self.assertEqual(code, self.pf.WRITE_REFUSED)

    def test_a_pulp_only_decision_must_say_where_vellum_stands(self) -> None:
        rationale = "Adds a platform helper Vellum's host does not call yet."
        for claim in ({}, {"vellum_ref": "Generous-Corp/vellum#905", "needs_reason": NEEDS_REASON},
                      {"vellum_ref": "vellum#905"}, {"vellum_ref": "Generous-Corp/vellum@abc"},
                      {"needs_reason": "short"}, {"needs_reason": "<why Vellum needs nothing at all>"}):
            with self.subTest(claim=claim):
                code, output = self._run(fix=True, inherits="false", rationale=rationale,
                                         event_id="20261106-example-change", **claim)
                self.assertEqual(code, self.pf.WRITE_REFUSED, msg=output)
        self.assertFalse((self.root / ".github").exists())

    def test_before_the_transfer_a_false_decision_is_written_without_a_claim(self) -> None:
        import json
        before = {key: value for key, value in self.REPORT.items() if key != "transfer"}
        before["transfer"] = None
        self.pf.export_verdict = lambda *a, **k: (
            subprocess.CompletedProcess([], 1, "", "owed"), dict(before))
        code, output = self._run(fix=True, inherits="false", event_id="20261106-example-change",
                                 rationale="Adds a platform helper Vellum's host does not call yet.")
        self.assertEqual(code, 0, msg=output)
        value = json.loads((self.root / ".github/vellum-export-events/20261106-example-change.json")
                           .read_text(encoding="utf-8"))
        self.assertFalse(set(value) & {"vellum_needs_basis", "vellum_ref", "vellum_needs_reason"})
        # Control: the same write after the transfer is refused.
        self.pf.export_verdict = lambda *a, **k: (
            subprocess.CompletedProcess([], 1, "", "owed"), dict(self.REPORT))
        code, _ = self._run(fix=True, inherits="false", event_id="20261106-other-change",
                            rationale="Adds a platform helper Vellum's host does not call yet.")
        self.assertEqual(code, self.pf.WRITE_REFUSED)

    def test_a_ref_is_written_into_the_event(self) -> None:
        import json
        code, output = self._run(fix=True, inherits="false", event_id="20261106-example-change",
                                 rationale="Adds a platform helper Vellum's host does not call yet.",
                                 vellum_ref="Generous-Corp/vellum#905")
        self.assertEqual(code, 0, msg=output)
        event = json.loads((self.root / ".github/vellum-export-events/20261106-example-change.json")
                           .read_text(encoding="utf-8"))
        self.assertEqual(event["vellum_ref"], "Generous-Corp/vellum#905")
        self.assertNotIn("vellum_needs", event)

    def test_the_ref_pattern_matches_receipt_mode(self) -> None:
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "vellum_receipt_drift_for_pattern", ROOT / "tools/scripts/vellum_receipt_drift.py")
        drift = importlib.util.module_from_spec(spec)
        # A dataclass resolves its module through sys.modules while the class
        # is built, so the module must be registered before it executes.
        sys.modules[spec.name] = drift
        try:
            spec.loader.exec_module(drift)
        finally:
            sys.modules.pop(spec.name, None)
        self.assertEqual(self.pf.VELLUM_REF_PATTERN, drift.VELLUM_REF_RE.pattern)

    def test_a_new_event_names_the_receipt_pinned_on_the_base_branch_tip(self) -> None:
        # main re-pinned after this branch forked: the report (read at the fork
        # point) names the previous receipt, but CI judges by main's pin.
        import json
        repinned = "20261107-f0ac0a4ff392"
        _git(self.root, "init", "-q")
        _git(self.root, "config", "user.email", "fixture@example.invalid")
        _git(self.root, "config", "user.name", "Fixture")
        pin = self.root / ".github/vellum-export-receipt/pin.json"
        pin.parent.mkdir(parents=True)
        pin.write_text(json.dumps({"export_id": repinned}) + "\n", encoding="utf-8")
        _git(self.root, "add", "-A")
        _git(self.root, "commit", "-q", "-m", "re-pin")
        _git(self.root, "update-ref", "refs/remotes/origin/main", "HEAD")
        code, output = self._run()
        self.assertEqual(code, self.pf.EXPORT_OWED, msg=output)
        self.assertIn(f'"receipt_export_id": "{repinned}"', output)
        self.assertNotIn(self.REPORT["export_id"], output)
        code, output = self._run(
            fix=True, inherits="false", needs_reason=NEEDS_REASON, event_id="20261108-after-repin",
            rationale="Adds a platform helper Vellum's host does not call yet.")
        self.assertEqual(code, 0, msg=output)
        event = json.loads((self.root / ".github/vellum-export-events/20261108-after-repin.json")
                           .read_text(encoding="utf-8"))
        self.assertEqual(event["receipt_export_id"], repinned)

    def test_nothing_owed_is_clean(self) -> None:
        self.pf.export_verdict = lambda *a, **k: (
            subprocess.CompletedProcess([], 0, "", ""), {"missing": [], "status": "pass"})
        code, output = self._run()
        self.assertEqual(code, 0, msg=output)
        self.assertEqual(output, "")

    def test_a_receipt_failure_blocks_even_without_a_stderr_diagnostic(self) -> None:
        self.pf.export_verdict = lambda *a, **k: (
            subprocess.CompletedProcess([], 1, "", ""), {"missing": [], "status": "fail"})
        code, output = self._run()
        self.assertEqual(code, self.pf.EXPORT_OWED, msg=output)
        self.assertIn("vellum export receipt (BLOCKING)", output)
        self.assertIn("status: fail", output)

    def test_no_receipt_verdict_does_not_manufacture_a_failure(self) -> None:
        for result in ((None, None),
                       (subprocess.CompletedProcess([], 1, "", "internal error"), {})):
            with self.subTest(result=result):
                self.pf.export_verdict = lambda *a, **k: result
                code, output = self._run()
                self.assertEqual(code, 0, msg=output)
                self.assertEqual(output, "")


class ExportEventRealCheckerTests(unittest.TestCase):
    """The same flow against the real receipt-mode checker, in a shared clone.

    The pinned receipt names a Pulp commit, so this needs full history and
    skips (loudly) on a shallow checkout.
    """

    EXPORTED_PATH = "core/platform/src/file_dialog_stub.cpp"

    _seed_dir: "tempfile.TemporaryDirectory | None" = None
    _seed_path: "Path | None" = None

    @classmethod
    def _seed_repo(cls) -> Path:
        """One compact object store shared by every case in this class.

        A shared clone of this checkout makes every git call scan the host
        repository's whole pack directory, which is thousands of packs on a
        busy build host and costs a fraction of a second per call (about
        120 calls per case). Full history needs only commits and trees plus the
        blobs of the tip, so those go into one local pack.
        """
        if cls._seed_path is None:
            cls._seed_dir = tempfile.TemporaryDirectory()
            seed = Path(cls._seed_dir.name) / "seed"
            subprocess.run(["git", "init", "-q", "--bare", str(seed)], check=True,
                           capture_output=True)
            listing = "".join(
                _git(ROOT, "rev-list", *args) + "\n" for args in (
                    ("--objects", "--filter=blob:none", "HEAD"),
                    ("--objects", "--no-walk", "HEAD")))
            ids = "".join(line.split(" ", 1)[0] + "\n" for line in listing.splitlines())
            # Stream the pack so the temp dir and the host repository may sit on
            # different volumes (a rename across them fails).
            packed = subprocess.run(["git", "-C", str(ROOT), "pack-objects", "-q", "--stdout"],
                                    input=ids.encode(), check=True, capture_output=True)
            subprocess.run(["git", "-C", str(seed), "index-pack", "--stdin"],
                           input=packed.stdout, check=True, capture_output=True)
            _git(seed, "update-ref", "refs/heads/main", _git(ROOT, "rev-parse", "HEAD"))
            _git(seed, "symbolic-ref", "HEAD", "refs/heads/main")
            cls._seed_path = seed
        return cls._seed_path

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._seed_dir is not None:
            cls._seed_dir.cleanup()
            cls._seed_dir = cls._seed_path = None

    def setUp(self) -> None:
        self.pf = _load_preflight()
        import json
        pin = ROOT / ".github/vellum-export-receipt/pin.json"
        if not pin.is_file():
            self.skipTest("no pinned export receipt")
        receipts = sorted((ROOT / ".github/vellum-export-receipt").glob("2*.json"))
        pulp_sha = json.loads(receipts[-1].read_text(encoding="utf-8")).get("pulp_sha") if receipts else None
        have = pulp_sha and subprocess.run(
            ["git", "-C", str(ROOT), "cat-file", "-e", f"{pulp_sha}^{{commit}}"],
            capture_output=True).returncode == 0
        if not have:
            self.skipTest("receipt mode needs the receipt's Pulp commit in history (shallow checkout)")
        self._tmp = tempfile.TemporaryDirectory()
        self.clone = Path(self._tmp.name) / "clone"
        subprocess.run(["git", "clone", "-q", "--no-checkout", str(self._seed_repo()),
                        str(self.clone)], check=True, capture_output=True)
        self.base = _git(ROOT, "rev-parse", "HEAD")
        _git(self.clone, "config", "user.email", "fixture@example.invalid")
        _git(self.clone, "config", "user.name", "Fixture")
        # Each fixture commit would otherwise run auto maintenance (commit-graph
        # rewrite, gc) over the full shared history, which costs seconds per
        # commit on a loaded host and is irrelevant to what these cases assert.
        _git(self.clone, "config", "maintenance.auto", "false")
        _git(self.clone, "config", "gc.auto", "0")
        # Receipt checks need the full history and only a few working-tree paths.
        fixture_dirs = ("tools/scripts", ".github", ".agents/skills/pulp-vellum-change-routing",
                        "docs/contracts")
        _git(self.clone, "sparse-checkout", "set", "--no-cone",
             *(f"/{path}/" for path in fixture_dirs), f"/{self.EXPORTED_PATH}")
        _git(self.clone, "checkout", "-q", "-b", "topic", self.base)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _commit(self, files: dict[str, str], message: str) -> None:
        for rel, text in files.items():
            path = self.clone / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
            _git(self.clone, "add", "-f", rel)
        _git(self.clone, "commit", "-q", "-m", message)

    def _run(self, **kwargs):
        out = io.StringIO()
        code = self.pf.run_unit_and_export(self.clone, self.base, "HEAD", out, **kwargs)
        return code, out.getvalue()

    def test_the_fixture_clone_has_its_own_compact_object_store(self) -> None:
        # Borrowing the host repository's objects makes every git call scan its
        # whole pack directory; the clone must be self-contained instead.
        self.assertFalse((self.clone / ".git" / "objects" / "info" / "alternates").exists())
        self.assertEqual(_git(self.clone, "cat-file", "-t", self.base), "commit")

    def test_the_fixture_clone_never_runs_auto_maintenance(self) -> None:
        for key, want in (("maintenance.auto", "false"), ("gc.auto", "0")):
            self.assertEqual(_git(self.clone, "config", "--get", key), want)
        trace = Path(self._tmp.name) / "trace.json"
        env = dict(os.environ, GIT_TRACE2_EVENT=str(trace))
        subprocess.run(["git", "-C", str(self.clone), "commit", "-q", "--allow-empty",
                        "-m", "probe"], check=True, capture_output=True, env=env)
        self.assertNotIn("maintenance", trace.read_text(encoding="utf-8"))

    def test_an_exported_edit_is_refused_then_accepted_once_the_event_is_committed(self) -> None:
        unrelated = "CLAUDE.md"
        _git(self.clone, "cat-file", "-e", f"HEAD:{unrelated}")
        self.assertFalse((self.clone / unrelated).exists())
        original = (self.clone / self.EXPORTED_PATH).read_text(encoding="utf-8")
        self._commit({self.EXPORTED_PATH: original + "// probe\n"}, "edit an exported path")
        code, output = self._run()
        if code == 0:
            self.skipTest("the pinned receipt no longer exports " + self.EXPORTED_PATH)
        self.assertEqual(code, self.pf.EXPORT_OWED, msg=output)
        self.assertIn(self.EXPORTED_PATH, output)

        code, output = self._run(
            fix=True, inherits="false", needs_reason=NEEDS_REASON, event_id="20261106-preflight-probe",
            rationale="A probe edit to prove the preflight round trip; not carried.")
        self.assertEqual(code, 0, msg=output)
        event = "20261106-preflight-probe"
        import json
        written = json.loads((self.clone / ".github/vellum-export-events" / f"{event}.json")
                             .read_text(encoding="utf-8"))
        # The new event is the first look at the edit already on the branch.
        self.assertEqual(written["covers_commits"], [_git(self.clone, "rev-parse", "HEAD")])
        self._commit({f".github/vellum-export-events/{event}.json":
                      (self.clone / ".github/vellum-export-events" / f"{event}.json")
                      .read_text(encoding="utf-8")}, "add the export event")
        code, output = self._run()
        self.assertEqual(code, 0, msg=output)

    def _write(self, *claim: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            ["python3", str(PREFLIGHT), "--repo", str(self.clone), "--base", self.base,
             "--head", "HEAD", "--fix-export-event", "--inherits", "false",
             "--rationale", "A probe edit to prove the preflight round trip; not carried.",
             *claim, "--event-id", "20261106-claim-probe"],
            cwd=self.clone, check=False, capture_output=True, text=True, encoding="utf-8")

    def test_the_cli_writes_the_claim_as_a_basis_and_refuses_none_after_the_transfer(self) -> None:
        import json
        original = (self.clone / self.EXPORTED_PATH).read_text(encoding="utf-8")
        self._commit({self.EXPORTED_PATH: original + "// claim probe\n"}, "edit an exported path")
        code, output = self._run()
        if code == 0:
            self.skipTest("the pinned receipt no longer exports " + self.EXPORTED_PATH)
        event = self.clone / ".github/vellum-export-events/20261106-claim-probe.json"
        for refused_claim in ((), ("--vellum-needs-none", "<why Vellum needs nothing at all here>")):
            with self.subTest(claim=refused_claim):
                refused = self._write(*refused_claim)
                self.assertEqual(refused.returncode, self.pf.WRITE_REFUSED,
                                 msg=refused.stdout + refused.stderr)
                self.assertFalse(event.exists())
        # Control: a reason is written as the not_applicable basis, unparsed.
        written = self._write("--vellum-needs-none",
                              "Pulp-only fixture edit. Vellum is unaffected by this change.")
        self.assertEqual(written.returncode, 0, msg=written.stdout + written.stderr)
        value = json.loads(event.read_text(encoding="utf-8"))
        self.assertEqual(value["vellum_needs_basis"], "not_applicable")
        self.assertNotIn("vellum_ref", value)

    def test_enforce_reports_a_committed_malformed_claim(self) -> None:
        import json
        original = (self.clone / self.EXPORTED_PATH).read_text(encoding="utf-8")
        self._commit({self.EXPORTED_PATH: original + "// malformed claim probe\n"},
                     "edit an exported path")
        code, output = self._run()
        if code == 0:
            self.skipTest("the pinned receipt no longer exports " + self.EXPORTED_PATH)
        self.assertEqual(self._write("--vellum-needs-none", NEEDS_REASON).returncode, 0)
        path = ".github/vellum-export-events/20261106-claim-probe.json"
        value = json.loads((self.clone / path).read_text(encoding="utf-8"))
        value["vellum_needs_reason"] = "too short"
        self._commit({path: json.dumps(value, indent=2) + "\n"}, "a malformed claim")
        enforced = subprocess.run(
            ["python3", str(PREFLIGHT), "--repo", str(self.clone), "--base", self.base,
             "--head", "HEAD", "--enforce"],
            cwd=self.clone, check=False, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(enforced.returncode, self.pf.EXPORT_OWED,
                         msg=enforced.stdout + enforced.stderr)
        self.assertIn("rejected input", enforced.stdout + enforced.stderr)
        self.assertIn("vellum_needs_reason", enforced.stdout + enforced.stderr)

    def test_inheritance_after_transfer_is_refused_and_pulp_only_restores_success(self) -> None:
        import json
        self.assertTrue((self.clone / ".github/vellum-export-receipt/framework-transfer.json").is_file())
        original = (self.clone / self.EXPORTED_PATH).read_text(encoding="utf-8")
        self._commit({self.EXPORTED_PATH: original + "// receipt preflight probe\n"},
                     "edit an exported path after transfer")
        code, output = self._run(
            fix=True, inherits="false", needs_reason=NEEDS_REASON, event_id="20261110-preflight-transfer-probe",
            rationale="Pulp-only probe of local receipt failure propagation after transfer.")
        self.assertEqual(code, 0, msg=output)
        event_path = ".github/vellum-export-events/20261110-preflight-transfer-probe.json"
        event = json.loads((self.clone / event_path).read_text(encoding="utf-8"))

        for phase, inherits in (("positive", False), ("planted inherited", True),
                                ("restored", False)):
            event["vellum_inherits"] = inherits
            self._commit({event_path: json.dumps(event) + "\n"}, phase)
            with self.subTest(phase=phase):
                done, report = self.pf.export_verdict(self.clone, self.base, "HEAD")
                self.assertIsNotNone(done)
                self.assertEqual(done.returncode, 1 if inherits else 0, msg=done.stderr)
                self.assertEqual(report["status"], "fail" if inherits else "pass")
                self.assertEqual(report["missing"], [])
                self.assertEqual(report["frozen"], [])
                self.assertEqual(report["conflicting"], [])
                self.assertEqual(report["inherited_after_transfer"],
                                 [self.EXPORTED_PATH] if inherits else [])
                code, output = self._run()
                self.assertEqual(code, self.pf.EXPORT_OWED if inherits else 0, msg=output)
                if inherits:
                    self.assertIn("vellum export receipt (BLOCKING)", output)
                    self.assertIn(self.EXPORTED_PATH, output)



class SuggestedTestSelectorTest(unittest.TestCase):
    def test_browser_import_source_maps_to_a_discovered_case_selector(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("vellum_watch_preflight", PREFLIGHT)
        preflight = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(preflight)
        suggestions = preflight._suggested_tests(
            {"test/test_browser_import_cli.cpp"}, "checker.py")
        command = next(s for s in suggestions if s.startswith("ctest "))
        self.assertEqual(command, 'ctest --test-dir build -R "browser CLI"')

        # Catch2 discovery registers each TEST_CASE name as a CTest test, and
        # `ctest -R` is a regex search over those names. The selector covers
        # the cases whose names carry it, not every case in the file.
        source = (ROOT / "test" / "test_browser_import_cli.cpp").read_text(encoding="utf-8")
        cases = re.findall(r'^TEST_CASE\(\s*"([^"]+)"', source, re.M)
        self.assertTrue(cases)
        matched = [name for name in cases if re.search("browser CLI", name)]
        self.assertTrue(matched, "the selector matches no discovered case")
        # Control: the file-derived default names no case.
        self.assertFalse([n for n in cases if re.search("pulp-test-browser-import-cli", n)])


class YamlMissingGateTest(unittest.TestCase):
    """A gate whose checker needs PyYAML is NOT CHECKED, never red, never silent."""

    def _function(self) -> str:
        source = (ROOT / "tools/scripts/gates.sh").read_text(encoding="utf-8")
        begin = source.index("# yaml-guard begin")
        return source[begin:source.index("# yaml-guard end")]

    def _run(self, interpreter: str) -> "tuple[int, str, str]":
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "not-checked.log"
            script = (f'PYTHON="{interpreter}"\nnot_checked_log="{log}"\n'
                      f'{self._function()}\nyaml_unavailable "demo gate"\nprintf "%s" $?')
            done = subprocess.run(["bash", "-c", script], capture_output=True,
                                  text=True, encoding="utf-8")
            listed = log.read_text(encoding="utf-8") if log.exists() else ""
        return int(done.stdout[-1]), done.stderr, listed

    def test_an_interpreter_without_yaml_is_listed_not_checked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "python3"
            fake.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
            fake.chmod(0o755)
            skipped, said, listed = self._run(str(fake))
        self.assertEqual(skipped, 0, msg="the gate must be skipped")
        self.assertIn("NOT CHECKED", said)
        self.assertIn(str(fake), said, msg="the interpreter must be named")
        self.assertIn("[demo gate] NOT CHECKED: PyYAML is not installed", listed)

    def test_an_interpreter_with_yaml_runs_the_gate(self) -> None:
        import importlib.util
        if importlib.util.find_spec("yaml") is None:
            self.skipTest("the running interpreter has no PyYAML")
        skipped, said, listed = self._run(sys.executable)
        self.assertEqual(skipped, 1)
        self.assertEqual((said, listed), ("", ""))

    def test_every_yaml_dependent_gate_goes_through_the_guard(self) -> None:
        import re
        gates = (ROOT / "tools/scripts/gates.sh").read_text(encoding="utf-8")
        for label in ("scheduled-workflow fork-guard check", "fork-runner guard check",
                      "schedule-backstop manifest check", "codecov-config"):
            self.assertRegex(gates, rf'if yaml_unavailable "{re.escape(label)}"; then',
                             msg=f"{label} runs its PyYAML checker unguarded")
        hook = (ROOT / ".githooks/pre-push").read_text(encoding="utf-8")
        self.assertNotRegex(hook, r": # PyYAML missing",
                            msg="the pre-push hook passes a PyYAML-less gate silently")


class EntrypointPlacementTest(unittest.TestCase):
    """Running this file directly must define every test class before unittest.main()."""

    def test_the_direct_entrypoint_is_the_last_statement(self) -> None:
        import ast
        tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
        entry = [i for i, node in enumerate(tree.body)
                 if isinstance(node, ast.If) and "__main__" in ast.dump(node.test)]
        self.assertEqual(entry, [len(tree.body) - 1],
                         msg="tests defined after unittest.main() never run when this file "
                             "is executed directly")

    def test_a_direct_run_executes_the_yaml_gate_tests(self) -> None:
        done = subprocess.run([sys.executable, str(Path(__file__)), "-v",
                               "YamlMissingGateTest"], capture_output=True, text=True,
                              encoding="utf-8")
        self.assertIn("test_an_interpreter_without_yaml_is_listed_not_checked", done.stderr)
        self.assertEqual(done.returncode, 0, msg=done.stderr)

    def test_parallel_runner_propagates_a_child_failure(self) -> None:
        from unittest import mock
        failed = subprocess.CompletedProcess([], 7, "", "")
        with mock.patch(__name__ + ".subprocess.run", return_value=failed):
            self.assertEqual(_run_parallel(), 1)

    def test_parallel_runner_refuses_a_child_killed_by_a_signal(self) -> None:
        from unittest import mock
        results = iter([subprocess.CompletedProcess([], 0, "", ""),
                        subprocess.CompletedProcess([], -9, "", "")])
        with mock.patch(__name__ + ".subprocess.run",
                        side_effect=lambda *a, **k: next(results, subprocess.CompletedProcess([], 0, "", ""))):
            self.assertEqual(_run_parallel(), 1)

    def test_parallel_shards_cover_every_discovered_test(self) -> None:
        def flatten(suite):
            for item in suite:
                if isinstance(item, unittest.TestSuite):
                    yield from flatten(item)
                else:
                    yield item.id()

        suite = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
        uncovered = []
        for test_id in flatten(suite):
            short = test_id.split(".", 1)[1]
            if not any(short == shard or short.startswith(shard + ".") for shard in PARALLEL_TESTS):
                uncovered.append(short)
        self.assertEqual(uncovered, [], "tests missing from PARALLEL_TESTS never run with --parallel")


PARALLEL_TESTS = (
    "VellumWatchPreflightTest",
    "VellumFreezePreflightTest",
    "UnitHeaderListTests",
    "ExportEventTests",
    "ExportEventRealCheckerTests.test_an_exported_edit_is_refused_then_accepted_once_the_event_is_committed",
    "ExportEventRealCheckerTests.test_the_cli_writes_the_claim_as_a_basis_and_refuses_none_after_the_transfer",
    "ExportEventRealCheckerTests.test_enforce_reports_a_committed_malformed_claim",
    "ExportEventRealCheckerTests.test_inheritance_after_transfer_is_refused_and_pulp_only_restores_success",
    "ExportEventRealCheckerTests.test_the_fixture_clone_has_its_own_compact_object_store",
    "ExportEventRealCheckerTests.test_the_fixture_clone_never_runs_auto_maintenance",
    "SuggestedTestSelectorTest",
    "YamlMissingGateTest",
    "EntrypointPlacementTest",
)


def _run_parallel() -> int:
    """Run independent fixture suites concurrently so the ctest budget covers wall time."""
    command = [sys.executable, str(Path(__file__))]

    def run(test_name: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(command + [test_name], capture_output=True, text=True,
                              encoding="utf-8", check=False)

    with concurrent.futures.ThreadPoolExecutor(max_workers=len(PARALLEL_TESTS)) as pool:
        results = list(pool.map(run, PARALLEL_TESTS))
    for result in results:
        sys.stdout.write(result.stdout)
        sys.stderr.write(result.stderr)
    # A child killed by a signal reports a negative code that max() would hide.
    return next((1 for result in results if result.returncode != 0), 0)


if __name__ == "__main__":
    if "--parallel" in sys.argv:
        sys.argv.remove("--parallel")
        raise SystemExit(_run_parallel())
    unittest.main()
