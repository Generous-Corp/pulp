#!/usr/bin/env python3
"""Tests for review_items.py (the inert review-items producer), its workflow,
and the review-verdict workflow's triggers."""
from __future__ import annotations

import contextlib
import io
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))
import review_items as ri  # noqa: E402

GIT_ENV = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin:/usr/local/bin", "HOME": "/nonexistent",
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
           "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
CENSUS = "docs/status/consumption-profiles.json"
AGGREGATE = "test/agg.json"
HOTSPOT_LEDGER = "tools/scripts/hotspot_edit_guard.json"
FANOUT_LEDGER = "tools/scripts/header_fanout_guard.json"
HOTSPOT_ID = f"hotspot:{CENSUS}"
REGISTRY = {"schema": "pulp-hotspot-edit-guard/v1",
            "hotspots": [{"mode": "serialized", "path": CENSUS, "writer": "census --write"},
                         {"path": AGGREGATE, "fragments": "test/agg/", "writer": "agg --write"}]}


def git(root: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(root), *args], env=GIT_ENV, capture_output=True,
                          text=True, encoding="utf-8", check=True).stdout


def write(root: Path, rel: str, text: str) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


class RepoCase(unittest.TestCase):
    """main with both ledgers and the serialized census; work happens on `topic`."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.addCleanup(self._td.cleanup)
        self.root = Path(self._td.name) / "repo"
        self.root.mkdir()
        git(self.root, "init", "-q", "-b", "main")
        for key, value in (("maintenance.auto", "false"), ("gc.auto", "0"), ("commit.gpgsign", "false")):
            git(self.root, "config", key, value)
        write(self.root, HOTSPOT_LEDGER, json.dumps(REGISTRY))
        write(self.root, FANOUT_LEDGER, json.dumps({"schema_version": 1, "headers": []}))
        write(self.root, CENSUS, "{}\n")
        write(self.root, "src/x.txt", "x\n")
        self.commit("base")
        git(self.root, "checkout", "-q", "-b", "topic")

    def commit(self, message: str) -> str:
        git(self.root, "add", "--all", ".")
        git(self.root, "commit", "-q", "-m", message)
        return git(self.root, "rev-parse", "HEAD").strip()

    def items(self, head: str, base: str = "main") -> tuple[int, str, list[dict], str | None]:
        """(exit code, output, --json items, --annotation text or None)."""
        out_json = Path(self._td.name) / "items.json"
        out_note = Path(self._td.name) / "annotation.txt"
        for path in (out_json, out_note):
            path.unlink(missing_ok=True)
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = ri.main(["review_items.py", "items", "--root", str(self.root), "--base", base,
                          "--head", head, "--json", str(out_json), "--annotation", str(out_note)])
        listed = json.loads(out_json.read_text(encoding="utf-8"))["items"] if out_json.exists() else []
        note = out_note.read_text(encoding="utf-8") if out_note.exists() else None
        return rc, out.getvalue(), listed, note


class Items(RepoCase):
    def test_a_serialized_change_is_an_item_and_its_annotation_lists_it(self) -> None:
        write(self.root, CENSUS, '{"changed": true}\n')
        head = self.commit("regenerate")
        rc, out, listed, note = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual([i["id"] for i in listed], [HOTSPOT_ID])
        self.assertEqual(note, "::notice title=review-items::review-item: " + HOTSPOT_ID
                         + "%0Areview-items-count: 1\n")
        self.assertIn("accept-review-item: " + HOTSPOT_ID, out)

    def test_no_items_is_an_explicit_zero_count(self) -> None:
        write(self.root, "src/x.txt", "y\n")
        head = self.commit("unrelated")
        rc, out, listed, note = self.items(head)
        self.assertEqual((rc, listed), (0, []), out)
        self.assertEqual(note, "::notice title=review-items::review-items-count: 0\n")

    def test_a_trailer_is_author_context_and_accepts_nothing(self) -> None:
        # Commit text is the author's; the item stays for the reviewer.
        write(self.root, CENSUS, '{"changed": true}\n')
        head = self.commit(f"regenerate\n\nSerialized-Hotspot: {CENSUS} reason=I am the writer")
        rc, out, listed, note = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual([(i["id"], i["author_note"]) for i in listed], [(HOTSPOT_ID, "I am the writer")])
        self.assertNotIn("accepted_by", listed[0])
        self.assertIn("review-item: " + HOTSPOT_ID, note)
        # The note is head-derived text: it never reaches the annotation.
        self.assertNotIn("I am the writer", note)

    def test_deleting_the_serialized_aggregate_is_an_item(self) -> None:
        git(self.root, "rm", "-q", CENSUS)
        head = self.commit("drop the census")
        rc, out, listed, _ = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual([(i["id"], i["change"]) for i in listed], [(HOTSPOT_ID, "deleted")])

    def test_a_fragment_hotspot_edit_is_a_hard_failure_with_no_annotation(self) -> None:
        write(self.root, AGGREGATE, "{}\n")
        head = self.commit("re-add the aggregate")
        rc, out, _, note = self.items(head)
        self.assertEqual(rc, 1, out)
        self.assertIn(f"hotspot edit refused: {AGGREGATE}", out)
        self.assertIsNone(note)

    def test_a_registry_change_is_an_item(self) -> None:
        write(self.root, HOTSPOT_LEDGER, json.dumps({**REGISTRY, "hotspots": REGISTRY["hotspots"] + [
            {"path": "test/other.json", "fragments": "test/other/", "writer": "w"}]}))
        head = self.commit("register another hotspot")
        rc, out, listed, _ = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual([i["id"] for i in listed], [f"ledger:{HOTSPOT_LEDGER}"])

    def test_the_fan_out_ledger_is_not_a_review_item(self) -> None:
        # Fan-out keeps main's rule (hard failure, Fanout-Grow); its ledger is not
        # part of this list.
        write(self.root, FANOUT_LEDGER, json.dumps({"schema_version": 1, "headers": [
            {"path": "core/x.hpp", "max_tus": 900}]}))
        head = self.commit("raise a ceiling")
        rc, out, listed, _ = self.items(head)
        self.assertEqual((rc, listed), (0, []), out)

    def test_a_branch_that_unregisters_the_hotspot_is_measured_by_the_base_ledger(self) -> None:
        write(self.root, HOTSPOT_LEDGER, json.dumps({**REGISTRY, "hotspots": REGISTRY["hotspots"][1:]}))
        write(self.root, CENSUS, '{"changed": true}\n')
        head = self.commit("unregister and regenerate")
        rc, out, listed, _ = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual(sorted(i["id"] for i in listed), sorted([HOTSPOT_ID, f"ledger:{HOTSPOT_LEDGER}"]))

    def test_the_ledger_comes_from_the_base_revision_not_the_working_tree(self) -> None:
        write(self.root, CENSUS, '{"changed": true}\n')
        head = self.commit("regenerate")
        # The checkout's working tree drops the hotspot; the base revision does not.
        write(self.root, HOTSPOT_LEDGER, json.dumps({**REGISTRY, "hotspots": []}))
        rc, out, listed, _ = self.items(head)
        self.assertEqual(rc, 0, out)
        self.assertEqual([i["id"] for i in listed], [HOTSPOT_ID])

    def test_the_base_revision_is_the_policy_snapshot(self) -> None:
        # main moves on and stops registering the census; a list made against the
        # older base revision still uses that revision's ledger, not main's tip.
        write(self.root, CENSUS, '{"changed": true}\n')
        head = self.commit("regenerate")
        old_base = git(self.root, "rev-parse", "main").strip()
        git(self.root, "checkout", "-q", "main")
        write(self.root, HOTSPOT_LEDGER, json.dumps({**REGISTRY, "hotspots": REGISTRY["hotspots"][1:]}))
        self.commit("main unregisters the census")
        _, _, at_old, _ = self.items(head, base=old_base)
        _, _, at_tip, _ = self.items(head, base="main")
        self.assertEqual([i["id"] for i in at_old], [HOTSPOT_ID])
        self.assertEqual([i["id"] for i in at_tip], [])

    def test_an_id_outside_shipyards_rule_is_an_error_not_a_list(self) -> None:
        spaced = "docs/status/two words.json"
        registry = {**REGISTRY, "hotspots": REGISTRY["hotspots"] + [
            {"mode": "serialized", "path": spaced, "writer": "w"}]}
        git(self.root, "checkout", "-q", "main")
        write(self.root, HOTSPOT_LEDGER, json.dumps(registry))
        write(self.root, spaced, "{}\n")
        self.commit("register a spaced path")
        git(self.root, "checkout", "-q", "-B", "topic")
        write(self.root, spaced, '{"changed": true}\n')
        head = self.commit("regenerate")
        rc, out, _, note = self.items(head)
        self.assertEqual(rc, 2, out)
        self.assertIn("outside Shipyard's id rule", out)
        self.assertIsNone(note)

    def test_an_unreadable_head_is_an_error(self) -> None:
        rc, out, _, note = self.items("0" * 40)
        self.assertEqual(rc, 2, out)
        self.assertIsNone(note)


class Annotation(unittest.TestCase):
    def test_lines_are_sorted_counted_and_escaped(self) -> None:
        text = ri.annotation([{"id": "ledger:b%c"}, {"id": "hotspot:a"}])
        self.assertEqual(text, "::notice title=review-items::review-item: hotspot:a%0A"
                               "review-item: ledger:b%25c%0Areview-items-count: 2")
        self.assertNotIn("\n", text)


def workflow(name: str) -> str:
    return (REPO / ".github" / "workflows" / name).read_text(encoding="utf-8")


def code(text: str) -> str:
    """A workflow without its comment lines, so prose naming a forbidden ref
    cannot fail a check and cannot satisfy one."""
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


class WorkflowShape(unittest.TestCase):
    """The trust properties Shipyard's producer contract and the single-writer
    status rely on. These read the workflow text, because the property is what
    the file says, not what any one run did."""

    def test_review_verdict_posts_no_status_of_its_own(self) -> None:
        # One decision, one writer: the pinned Shipyard script posts the status.
        # Any `statuses/` write here would be a second writer racing it.
        self.assertNotIn("statuses/", code(workflow("review-verdict.yml")))

    def test_review_verdict_adds_only_the_edited_trigger(self) -> None:
        # Nothing reads review items yet, so the verdict workflow takes no
        # completion event and no new permission (no second writer, r2-f2).
        text = workflow("review-verdict.yml")
        self.assertNotRegex(text, r"workflows: \[[^\]]*Review items")
        self.assertNotRegex(text, r"(?m)^\s+checks: read$")
        self.assertRegex(workflow("review-items.yml"), r"(?m)^name: Review items$")

    def test_a_retarget_re_judges_the_review_verdict(self) -> None:
        # r4-f1: the pinned script refuses a pull request whose base is not the
        # default branch; only `edited` re-judges it after a retarget into main
        # at the same head. The job is never skipped for an edit, so no skipped
        # `review-verdict` check run can land on the head.
        text = code(workflow("review-verdict.yml"))
        on = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        target = on.split("  pull_request_target:\n", 1)[1].split("\n  issue_comment:", 1)[0]
        self.assertRegex(target, r"types: \[[^\]]*\bedited\b[^\]]*\]")
        self.assertNotIn("changes.base", text)
        self.assertNotIn("github.event.action", text)

    def test_every_edit_regenerates_the_receipt(self) -> None:
        # r4-f1: a retarget is an `edited` event. A reader takes the newest run
        # on the head, so no edit may leave a run whose job was skipped.
        text = code(workflow("review-items.yml"))
        on = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertRegex(on, r"types: \[[^\]]*\bedited\b[^\]]*\]")
        self.assertNotIn("changes.base", text)
        self.assertNotIn("github.event.action", text)

    def test_the_items_job_runs_only_on_pull_request_target(self) -> None:
        text = workflow("review-items.yml")
        on = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"(?m)^  ([a-z_]+):", on), ["pull_request_target"])
        self.assertRegex(text, r"(?m)^  review-items:\n    name: review-items$")

    def test_the_items_producer_is_pinned_to_mains_copy_of_the_workflow(self) -> None:
        # r3-f1: pull_request_target runs the base branch's copy of the file, so
        # the trigger names main and the job refuses any other workflow ref.
        text = code(workflow("review-items.yml"))
        on = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertRegex(on, r"(?m)^    branches: \[main\]$")
        self.assertIn("github.workflow_ref == format('{0}/.github/workflows/review-items.yml"
                      "@refs/heads/main', github.repository)", text)
        self.assertIn('git rev-parse --verify "$HEAD_SHA^{commit}"', text)

    def test_the_items_job_analyses_only_the_event_head_against_its_own_checkout(self) -> None:
        text = code(workflow("review-items.yml"))
        self.assertEqual(set(re.findall(r"github\.event\.pull_request\.[a-z_.]+", text)),
                         {"github.event.pull_request.head.sha"})
        self.assertNotRegex(text, r"github\.(base_ref|head_ref)|pull_request\.number|refs/pull")
        self.assertIn("ref: ${{ github.event.repository.default_branch }}", text)
        self.assertIn('--base HEAD --head "$HEAD_SHA"', text)

    def test_the_items_job_prints_only_the_annotation(self) -> None:
        text = code(workflow("review-items.yml"))
        self.assertIn('> "$RUNNER_TEMP/items.log" 2>&1', text)
        self.assertIn('> "$RUNNER_TEMP/fetch.log" 2>&1', text)
        self.assertEqual(re.findall(r"(?m)^\s+cat .*$", text), ['          cat "$RUNNER_TEMP/annotation.txt"'])
        self.assertNotIn("persist-credentials: true", text)



class InertDocs(unittest.TestCase):
    """r3-f2: nothing activates review items, so no doc may say config does."""

    def test_the_guard_documents_no_config_activation(self) -> None:
        import hotspot_edit_guard
        source = (HERE / "hotspot_edit_guard.py").read_text(encoding="utf-8")
        self.assertNotIn("review_items_check", source)
        self.assertNotIn("review_items_workflow", source)
        self.assertNotIn("config.toml", hotspot_edit_guard.__doc__)
        self.assertIn("listed, not enforced", hotspot_edit_guard.__doc__)

    def test_the_producer_says_it_is_inert(self) -> None:
        self.assertIn("inert producer", ri.__doc__)
        self.assertNotIn("The decision is Shipyard's", ri.__doc__)
        self.assertNotRegex(ri.__doc__, r"status is\s+`success` only when")

    def test_the_items_workflow_says_it_is_inert(self) -> None:
        header = workflow("review-items.yml").split("\nname:", 1)[0]
        self.assertIn("The producer is inert", header)
        self.assertNotRegex(header, r"status is success only when")


if __name__ == "__main__":
    unittest.main()
