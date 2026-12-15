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

    def test_ambiguous_trackers_fail_before_a_write(self):
        body = module.marker(self.workflow)
        api = FakeApi([tracking_issue(2, "open", body), tracking_issue(3, "open", body)])
        with self.assertRaisesRegex(RuntimeError, "Multiple tracking issues"):
            module.reconcile(self.workflow, "failed", "", "", "o/r", api)
        self.assertEqual(len(api.calls), 1)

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


if __name__ == "__main__":
    unittest.main()
