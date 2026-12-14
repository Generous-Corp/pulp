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


# CTest writes `<name> <runs> <cost>` rows, a `---` line, then failed test names.
REAL = b"test-a 3 3.0\ntest b 1 0.5\n---\ntest-a\n"


def archive(payload: bytes) -> bytes:
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w") as zipped:
        zipped.writestr(cost.COST_FILE, payload)
    return output.getvalue()


class CostDataTest(unittest.TestCase):
    def run_restore(self, *, event="merge_group", payload=REAL):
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
        self.assertEqual(payload, REAL)

    def test_pull_request_refuses_untrusted_data(self):
        restored, _ = self.run_restore(event="pull_request")
        self.assertFalse(restored)

    def test_malformed_data_fails_open(self):
        restored, payload = self.run_restore(payload=b"not a cost file\n")
        self.assertFalse(restored)
        self.assertIsNone(payload)

    def test_empty_failed_section_is_accepted(self):
        self.assertTrue(cost._valid_cost_data(b"test-a 3 3.0\n---\n"))

    def test_row_without_run_count_is_rejected(self):
        self.assertFalse(cost._valid_cost_data(b"3.0 test-a\n---\n"))

    def test_download_does_not_forward_the_token_to_storage(self):
        seen = []

        class Resp:
            def __init__(self, body): self.body = body
            def read(self): return self.body
            def __enter__(self): return self
            def __exit__(self, *a): return False

        redirect = cost.urllib.error.HTTPError("u", 302, "Found", {"Location": "https://blob.example/x"}, None)

        class Opener:
            def open(self, request, timeout=0):
                seen.append(("api", request.get_header("Authorization")))
                raise redirect

        def urlopen(request, timeout=0):
            seen.append((request.full_url, request.get_header("Authorization")))
            return Resp(b"zip")

        with mock.patch.object(cost.urllib.request, "build_opener", return_value=Opener()), \
             mock.patch.object(cost.urllib.request, "urlopen", urlopen):
            body = cost._api("https://api.github.com", "secret", "repos/x/actions/artifacts/1/zip", raw=True)
        self.assertEqual(body, b"zip")
        self.assertEqual(seen, [("api", "Bearer secret"), ("https://blob.example/x", None)])

    def test_missing_restore_keeps_ctest_default_order(self):
        with tempfile.TemporaryDirectory() as directory:
            with mock.patch.object(cost, "_trusted_runs", return_value=[]):
                self.assertFalse(cost.restore(build_dir=Path(directory), repository="x",
                                              event="merge_group", target="macos", token="token"))


if __name__ == "__main__":
    unittest.main()
