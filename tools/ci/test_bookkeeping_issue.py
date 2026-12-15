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


if __name__ == "__main__":
    unittest.main()
