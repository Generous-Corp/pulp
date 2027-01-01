#!/usr/bin/env python3
"""Tests for tools/ci/nightly_ccache.py."""
from __future__ import annotations

import contextlib
import io
import json
import pathlib
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import nightly_ccache as cache  # noqa: E402

REPO = "owner/repo"


def run_record(number: int, **changes) -> dict:
    return {"id": number, "event": "schedule", "status": "completed", "head_branch": "main",
            "path": cache.WORKFLOW, "head_repository": {"full_name": REPO}, **changes}


class NightlyCcacheTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)
        source = self.root / "source"
        (source / "0").mkdir(parents=True)
        (source / "0" / "object").write_bytes(b"compiled")
        self.archive = self.root / "ccache.tar"
        cache.pack(source, self.archive)
        self.target = self.root / "work" / ".ccache"
        self.runs = [run_record(7)]
        self.artifacts = {7: [{"name": cache.ARTIFACT, "expired": False, "size_in_bytes": 5000}]}
        self.downloads: list[int] = []

    def gh(self, *args, deadline):
        if args[0] == "run":
            self.downloads.append(int(args[2]))
            destination = pathlib.Path(args[args.index("--dir") + 1])
            destination.mkdir()
            (destination / "ccache.tar").write_bytes(self.archive.read_bytes())
            return ""
        if "/workflows/" in args[1]:
            return json.dumps({"workflow_runs": self.runs})
        return json.dumps({"artifacts": self.artifacts.get(int(args[1].split("/")[5]), [])})

    def restore(self) -> str:
        output = io.StringIO()
        with mock.patch.object(cache, "gh", self.gh), contextlib.redirect_stdout(output):
            self.assertEqual(cache.main(["restore", "--repo", REPO, "--dir", str(self.target)]), 0)
        return output.getvalue()

    def test_the_cache_of_the_newest_night_is_restored(self):
        self.runs = [run_record(8), run_record(7)]
        self.assertIn("compiler cache of run 7", self.restore())
        self.assertEqual((self.target / "0" / "object").read_bytes(), b"compiled")
        self.assertEqual([p.name for p in self.target.parent.iterdir()], [".ccache"])

    def test_only_a_scheduled_run_on_main_of_this_repository_is_trusted(self):
        for name, change in {
            "a manual run": {"event": "workflow_dispatch"},
            "a pull request": {"event": "pull_request"},
            "a running night": {"status": "in_progress"},
            "a branch": {"head_branch": "feature"},
            "a fork": {"head_repository": {"full_name": "someone/repo"}},
            "a deleted fork": {"head_repository": None},
            "another workflow": {"path": ".github/workflows/other.yml"},
        }.items():
            with self.subTest(name):
                self.runs = [run_record(7, **change)]
                self.assertIn("no recent scheduled nightly", self.restore())
                self.assertEqual(self.downloads, [])
                self.assertFalse(self.target.exists())

    def test_an_expired_or_too_large_cache_is_not_downloaded(self):
        for change in ({"expired": True}, {"size_in_bytes": cache.MAX_BYTES * 2}, {"name": "other"}):
            with self.subTest(change):
                self.artifacts = {7: [{"name": cache.ARTIFACT, "expired": False, "size_in_bytes": 1, **change}]}
                self.assertIn("::warning", self.restore())
                self.assertEqual(self.downloads, [])

    def test_a_damaged_archive_leaves_a_cold_cache(self):
        whole = self.archive.read_bytes()
        self.archive.write_bytes(whole[:700])
        self.assertIn("cannot be unpacked", self.restore())
        self.assertFalse(self.target.exists())
        with tarfile.open(self.archive, "w") as archive:
            escape = tarfile.TarInfo("../escape")
            archive.addfile(escape)
        self.assertIn("cannot be unpacked", self.restore())
        self.assertFalse((self.root / "work" / "escape").exists())

    def test_a_failing_gh_leaves_a_cold_cache(self):
        output = io.StringIO()
        with mock.patch.object(cache.subprocess, "run", side_effect=OSError("no gh")), \
                contextlib.redirect_stdout(output):
            self.assertEqual(cache.main(["restore", "--repo", REPO, "--dir", str(self.target)]), 0)
        self.assertIn("no gh", output.getvalue())

    def test_a_cache_over_the_limit_is_not_packed(self):
        output = io.StringIO()
        with mock.patch.object(cache, "MAX_BYTES", 100), contextlib.redirect_stdout(output):
            self.assertEqual(cache.main(["pack", "--dir", str(self.root / "source"),
                                         "--output", str(self.root / "big.tar")]), 0)
        self.assertIn("::warning", output.getvalue())
        self.assertFalse((self.root / "big.tar").exists())

    def test_a_full_disk_while_packing_leaves_no_archive_and_no_failure(self):
        for error in (OSError("No space left on device"), tarfile.TarError("cannot add")):
            output = io.StringIO()
            with self.subTest(error=type(error).__name__), \
                    mock.patch.object(tarfile.TarFile, "add", side_effect=error), \
                    contextlib.redirect_stdout(output):
                self.assertEqual(cache.main(["pack", "--dir", str(self.root / "source"),
                                             "--output", str(self.root / "half.tar")]), 0)
            self.assertIn(f"::warning title=Nightly compiler cache::{error}", output.getvalue())
            self.assertFalse((self.root / "half.tar").exists())

    def test_a_disk_error_while_restoring_leaves_a_cold_cache(self):
        for error in (OSError("No space left on device"), tarfile.TarError("cannot move")):
            with self.subTest(error=type(error).__name__), \
                    mock.patch.object(pathlib.Path, "rename", side_effect=error):
                self.assertIn(f"::warning title=Nightly compiler cache::{error}", self.restore())
            self.assertFalse(self.target.exists())


if __name__ == "__main__":
    unittest.main()
