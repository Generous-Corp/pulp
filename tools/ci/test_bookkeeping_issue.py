#!/usr/bin/env python3
import importlib.util
import json
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("bookkeeping_issue", HERE / "bookkeeping_issue.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class FakeApi:
    def __init__(self, issues=None, earlier_page=()):
        self.issues = list(issues or [])
        self.earlier_page = list(earlier_page)
        self.calls = []

    def __call__(self, args, stdin):
        self.calls.append((args, stdin))
        if args[0:2] == ["-X", "GET"]:
            return [self.earlier_page, self.issues]
        if args[0:2] == ["-X", "POST"]:
            payload = json.loads(stdin)
            self.issues.append(tracking_issue(9, "open", payload["body"]))
            return {}
        number = int(args[2].rsplit("/", 1)[-1])
        issue = next(item for item in self.issues if item["number"] == number)
        if stdin:
            issue.update(json.loads(stdin))
        else:
            issue["state"] = "closed"
        return issue


def tracking_issue(number, state, body):
    return {"number": number, "state": state, "body": body, "user": {"login": "github-actions[bot]"}}


class BookkeepingIssueTests(unittest.TestCase):
    workflow = "runner-topology-check"

    def test_failure_opens_one_issue_that_names_the_owner(self):
        api = FakeApi()
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::bad", "https://run", "o/r", api), "opened")
        self.assertEqual(api.issues[0]["body"].splitlines()[0], module.marker(self.workflow))
        payload = json.loads(api.calls[-1][1])
        self.assertEqual(payload["labels"], ["ci"])
        self.assertIn("Declared owner: `daniel`", payload["body"])

    def test_failure_updates_existing_issue(self):
        api = FakeApi([tracking_issue(3, "open", module.marker(self.workflow))])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::again", "url", "o/r", api), "updated #3")
        self.assertIn("again", api.calls[-1][1])

    def test_failure_reopens_the_same_closed_issue(self):
        api = FakeApi([tracking_issue(3, "closed", module.marker(self.workflow))])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::again", "url", "o/r", api), "updated #3")
        self.assertEqual(api.issues[0]["state"], "open")

    def test_tracker_can_be_on_a_later_page_after_a_pull_request(self):
        body = module.marker(self.workflow)
        pull = {**tracking_issue(2, "open", body), "pull_request": {"url": "https://api.github.com/repos/o/r/pulls/2"}}
        api = FakeApi([tracking_issue(3, "open", body)], earlier_page=[pull])
        self.assertEqual(module.reconcile(self.workflow, "ok", "", "", "o/r", api), "closed #3")
        self.assertIn("--paginate", api.calls[0][0])
        self.assertEqual(pull["state"], "open")

    def test_closed_history_is_not_ambiguity(self):
        body = module.marker(self.workflow)
        for issues, expected in (
            ([tracking_issue(2, "closed", body), tracking_issue(3, "closed", body)], "updated #3"),
            ([tracking_issue(2, "open", body), tracking_issue(3, "closed", body)], "updated #2"),
            ([tracking_issue(2, "closed", body), tracking_issue(3, "open", body)], "updated #3"),
        ):
            with self.subTest(expected=expected, states=[i["state"] for i in issues]):
                api = FakeApi(issues)
                self.assertEqual(module.reconcile(self.workflow, "failed", "::error::x", "u", "o/r", api), expected)
                self.assertEqual([c for c in api.calls if c[0][0:2] == ["-X", "POST"]], [])

    def test_green_closes_every_open_duplicate_and_leaves_history(self):
        body = module.marker(self.workflow)
        api = FakeApi([tracking_issue(2, "closed", body), tracking_issue(3, "open", body),
                       tracking_issue(4, "open", body)])
        self.assertEqual(module.reconcile(self.workflow, "ok", "", "", "o/r", api), "closed #3, #4")
        self.assertEqual([i["state"] for i in api.issues], ["closed", "closed", "closed"])

    def test_steady_state_reads_only_open_issues(self):
        api = FakeApi()
        module.reconcile(self.workflow, "ok", "", "", "o/r", api)
        self.assertIn("state=open", api.calls[0][0])
        module.reconcile(self.workflow, "failed", "::error::x", "u", "o/r", api)
        self.assertIn("state=all", api.calls[1][0])

    def test_a_legacy_topology_tracker_written_by_a_person_is_adopted(self):
        legacy = {**tracking_issue(16, "open", "x"), "user": {"login": "release-owner"},
                  "author_association": "OWNER",
                  "title": "Runner topology: a routing lane points at labels nothing serves"}
        api = FakeApi([legacy])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::x", "u", "o/r", api), "updated #16")
        # Once adopted it carries the new marker and is still found by its author.
        legacy["title"] = "Runner topology check failed on main"
        self.assertEqual(module.reconcile(self.workflow, "ok", "", "", "o/r", api), "closed #16")

    def test_a_stranger_with_the_marker_is_not_adopted(self):
        stranger = {**tracking_issue(17, "open", module.marker(self.workflow)),
                    "user": {"login": "someone"}, "author_association": "NONE"}
        api = FakeApi([stranger])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::x", "u", "o/r", api), "opened")

    def test_a_fresh_coverage_tracker_keeps_the_old_labels(self):
        api = FakeApi()
        module.reconcile("coverage-upload-watchdog", "failed", "::error::x", "u", "o/r", api)
        self.assertEqual(json.loads(api.calls[-1][1])["labels"], ["ci", "coverage", "P1-important"])

    def test_green_closes_existing_issue(self):
        api = FakeApi([tracking_issue(3, "open", module.marker(self.workflow))])
        self.assertEqual(module.reconcile(self.workflow, "ok", "", "", "o/r", api), "closed #3")
        self.assertEqual(api.issues[0]["state"], "closed")

    def test_discovery_does_not_filter_on_a_label(self):
        api = FakeApi()
        module.reconcile(self.workflow, "ok", "", "", "o/r", api)
        self.assertNotIn("labels=ci", api.calls[0][0])

    def test_the_legacy_coverage_tracker_is_adopted_not_duplicated(self):
        legacy = tracking_issue(
            11, "open", "Last success long ago.\n\n<!-- coverage-upload-watchdog -->\n")
        legacy["title"] = "Coverage uploads stalled \u2014 main has no recent successful Coverage run"
        legacy["labels"] = [{"name": "coverage"}, {"name": "ci"}, {"name": "P1-important"}]
        api = FakeApi([legacy])
        result = module.reconcile("coverage-upload-watchdog", "failed", "::error::x", "url", "o/r", api)
        self.assertEqual(result, "updated #11")
        self.assertEqual([c for c in api.calls if c[0][0:2] == ["-X", "POST"]], [])
        payload = json.loads(api.calls[-1][1])
        self.assertEqual(payload["labels"], ["P1-important", "ci", "coverage"])
        self.assertEqual(module.reconcile("coverage-upload-watchdog", "ok", "", "", "o/r", api), "closed #11")

    def test_the_legacy_unlabeled_topology_tracker_is_adopted_by_title(self):
        legacy = tracking_issue(12, "open", "Some routing lane points at a label nothing serves.")
        legacy["title"] = "Runner topology: a routing lane points at labels nothing serves"
        legacy["labels"] = []
        api = FakeApi([legacy])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::x", "url", "o/r", api), "updated #12")
        self.assertEqual([c for c in api.calls if c[0][0:2] == ["-X", "POST"]], [])
        self.assertIn(module.marker(self.workflow), api.calls[-1][1])

    def test_a_legacy_title_by_another_author_is_not_adopted(self):
        other = {**tracking_issue(13, "open", "x"), "user": {"login": "someone"},
                 "title": "Runner topology: a routing lane points at labels nothing serves"}
        api = FakeApi([other])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::x", "url", "o/r", api), "opened")

    def test_a_legacy_marker_does_not_leak_to_another_workflow(self):
        legacy = tracking_issue(14, "open", "<!-- coverage-upload-watchdog -->")
        api = FakeApi([legacy])
        self.assertEqual(module.reconcile("macos-tier-record", "failed", "::error::x", "url", "o/r", api), "opened")

    def test_the_tier_record_has_no_legacy_tracker_and_creates_exactly_one_fresh_issue(self):
        self.assertNotIn("macos-tier-record", module.LEGACY)
        unrelated = tracking_issue(15, "open", "<!-- coverage-upload-watchdog -->")
        unrelated["title"] = "Coverage uploads stalled \u2014 main has no recent successful Coverage run"
        api = FakeApi([unrelated])
        self.assertEqual(module.reconcile("macos-tier-record", "failed", "::error::x", "url", "o/r", api), "opened")
        writes = [c for c in api.calls if c[0][0:2] != ["-X", "GET"]]
        self.assertEqual([w[0][0:2] for w in writes], [["-X", "POST"]])
        self.assertEqual(unrelated["state"], "open")
        self.assertEqual(module.reconcile("macos-tier-record", "ok", "", "", "o/r", api), "closed #9")


class CtestInputsTest(unittest.TestCase):
    def test_the_input_record_names_the_script_and_its_owner_table(self):
        record = json.loads((HERE.parents[1] / "test" / "ctest_script_inputs" / "tests"
                             / "bookkeeping-issue-selftest.json").read_text(encoding="utf-8"))["record"]
        self.assertEqual(record["entry"], "tools/ci/test_bookkeeping_issue.py")
        self.assertEqual(record["inputs"], sorted(record["inputs"]))
        for dependency in ("tools/ci/bookkeeping_issue.py", "tools/ci/bookkeeping_owners.json",
                           "tools/ci/test_bookkeeping_issue.py"):
            self.assertIn(dependency, record["inputs"])


if __name__ == "__main__":
    unittest.main()
