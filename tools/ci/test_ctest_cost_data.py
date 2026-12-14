from __future__ import annotations

import io
import json
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).parent))
import ctest_cost_data as cost  # noqa: E402


def archive(payload: bytes) -> bytes:
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w") as zipped:
        zipped.writestr(cost.COST_FILE, payload)
    return output.getvalue()


class CostDataTest(unittest.TestCase):
    def run_restore(self, *, event="merge_group", payload=b"3.0 test-a\n1.0 test-b\n"):
        run = {"id": 9, "name": "Build and Test", "event": event,
               "conclusion": "success", "run_started_at": "2026-12-13T20:00:00Z"}
        artifact = {"id": 10, "name": "ctest-cost-data-macos", "expired": False}

        def fake_api(_url, _token, path, *, raw=False):
            if raw:
                return archive(payload)
            if "/actions/runs?" in path:
                return {"workflow_runs": [run]}
            if path.endswith("/artifacts?per_page=100"):
                return {"artifacts": [artifact]}
            raise AssertionError(path)

        with tempfile.TemporaryDirectory() as directory, mock.patch.object(cost, "_api", fake_api):
            restored = cost.restore(build_dir=Path(directory), repository="Generous-Corp/pulp",
                                    event=event, target="macos", token="token")
            output = Path(directory) / "Testing/Temporary/CTestCostData.txt"
            return restored, output.read_bytes() if output.exists() else None

    def test_merge_group_restores_cost_data(self):
        restored, payload = self.run_restore()
        self.assertTrue(restored)
        self.assertEqual(payload, b"3.0 test-a\n1.0 test-b\n")

    def test_pull_request_refuses_untrusted_data(self):
        restored, _ = self.run_restore(event="pull_request")
        self.assertFalse(restored)

    def test_malformed_data_fails_open(self):
        restored, payload = self.run_restore(payload=b"not a cost file\n")
        self.assertFalse(restored)
        self.assertIsNone(payload)

    def test_missing_restore_keeps_ctest_default_order(self):
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(cost, "_trusted_runs", return_value=[]):
                self.assertFalse(cost.restore(build_dir=Path(directory), repository="x",
                                              event="merge_group", target="macos", token="token"))


if __name__ == "__main__":
    unittest.main()
