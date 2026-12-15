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
    def __init__(self, issues=None):
        self.issues = list(issues or [])
        self.calls = []

    def __call__(self, args, stdin):
        self.calls.append((args, stdin))
        if args[0:2] == ["-X", "GET"]:
            return self.issues
        if args[0:2] == ["-X", "POST"]:
            payload = json.loads(stdin)
            self.issues.append({"number": 9, "state": "open", "body": payload["body"]})
            return {}
        number = int(args[2].rsplit("/", 1)[-1])
        issue = next(item for item in self.issues if item["number"] == number)
        if stdin:
            issue.update(json.loads(stdin))
        else:
            issue["state"] = "closed"
        return issue


class BookkeepingIssueTests(unittest.TestCase):
    workflow = "runner-topology-check"

    def test_failure_opens_one_owner_labelled_issue(self):
        api = FakeApi()
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::bad", "https://run", "o/r", api), "opened")
        self.assertEqual(api.issues[0]["body"].splitlines()[0], module.marker(self.workflow))
        self.assertIn("owner:daniel", api.calls[-1][1])

    def test_failure_updates_existing_issue(self):
        api = FakeApi([{"number": 3, "state": "open", "body": module.marker(self.workflow)}])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::again", "url", "o/r", api), "updated #3")
        self.assertIn("again", api.calls[-1][1])

    def test_failure_reopens_the_same_closed_issue(self):
        api = FakeApi([{"number": 3, "state": "closed", "body": module.marker(self.workflow)}])
        self.assertEqual(module.reconcile(self.workflow, "failed", "::error::again", "url", "o/r", api), "updated #3")
        self.assertEqual(api.issues[0]["state"], "open")

    def test_green_closes_existing_issue(self):
        api = FakeApi([{"number": 3, "state": "open", "body": module.marker(self.workflow)}])
        self.assertEqual(module.reconcile(self.workflow, "ok", "", "", "o/r", api), "closed #3")
        self.assertEqual(api.issues[0]["state"], "closed")


if __name__ == "__main__":
    unittest.main()
