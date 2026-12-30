#!/usr/bin/env python3
"""Tests for tools/ci/vellum_sdk_consumer.py: run selection, archive digest
checks, the compile-command rewrite, and the negative control's verdicts."""

from __future__ import annotations

import hashlib
import io
import json
import os
import re
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import vellum_sdk_consumer as vsc  # noqa: E402


TREE = "2a1e70e3ee93" + "0" * 28
OTHER_TREE = "e0b6320a5e46" + "0" * 28


def _run(run_id, *, name=vsc.GPU_WORKFLOW_NAME, event="push", branch="main",
         conclusion="success", created="2026-11-11T10:00:00Z", path=vsc.GPU_WORKFLOW_PATH,
         workflow_id=vsc.GPU_WORKFLOW_ID, tree=TREE):
    run = {"id": run_id, "name": name, "event": event, "head_branch": branch,
           "conclusion": conclusion, "created_at": created, "head_sha": f"sha{run_id}",
           "path": path, "workflow_id": workflow_id}
    if tree is not None:
        run["head_commit"] = {"id": f"sha{run_id}", "tree_id": tree}
    return run


class PickRunTests(unittest.TestCase):
    def test_newest_successful_push_run_on_main(self):
        runs = [_run(1, created="2026-11-11T09:00:00Z"), _run(2, created="2026-11-11T11:00:00Z"),
                _run(3, created="2026-11-11T12:00:00Z", conclusion="failure"),
                _run(4, created="2026-11-11T13:00:00Z", branch="feature/x"),
                _run(5, created="2026-11-11T14:00:00Z", name="Other workflow",
                     path=".github/workflows/other.yml", workflow_id=1),
                _run(6, created="2026-11-11T15:00:00Z", event="pull_request")]
        self.assertEqual(vsc.pick_run(runs)["id"], 2)

    def test_no_candidate_refuses(self):
        with self.assertRaises(vsc.ResolveError):
            vsc.pick_run([_run(1, conclusion="failure")])


class ManualRunTests(unittest.TestCase):
    def test_manual_pin_requires_a_successful_main_push(self):
        import argparse
        saved = vsc._api
        paths = []

        def fake(path, token, raw=False):
            paths.append(path)
            if path == f"repos/{vsc.VELLUM_REPO}/actions/runs/9":
                return _run(9, branch="feature/not-main")
            raise AssertionError(f"unexpected API call: {path}")

        try:
            vsc._api = fake
            args = argparse.Namespace(out_dir=tempfile.mkdtemp(), run_id="9", previous_receipt=None,
                                      skip_if_unchanged=None, github_output=None, min_vellum_sha=None)
            self.assertEqual(vsc.resolve(args), vsc.INCONCLUSIVE)
            self.assertEqual(paths, [f"repos/{vsc.VELLUM_REPO}/actions/runs/9"])
        finally:
            vsc._api = saved


class ManualPinReuseTests(unittest.TestCase):
    """A pinned main push that reused a queue proof resolves through its chain."""

    def setUp(self):
        self.saved = vsc._api
        self.paths = []

    def tearDown(self):
        vsc._api = self.saved

    def _resolve(self, queue):
        import argparse
        import os
        notice = f"Tree {TREE} was proven by https://github.com/{vsc.VELLUM_REPO}/actions/runs/20"
        runs = {"repos/Generous-Corp/vellum/actions/runs/30": _run(30), "repos/Generous-Corp/vellum/actions/runs/20": queue}

        def fake(path, token, raw=False):
            self.paths.append(path)
            if path in runs:
                return runs[path]
            if path == f"repos/{vsc.VELLUM_REPO}/actions/runs/30/artifacts":
                return {"artifacts": []}
            if path == f"repos/{vsc.VELLUM_REPO}/actions/runs/20/artifacts":
                return {"artifacts": [{"id": 9, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}]}
            if path.startswith(f"repos/{vsc.VELLUM_REPO}/actions/runs/30/jobs"):
                return {"jobs": [{"id": 5, "name": vsc.GPU_JOB_NAME}]}
            if path.startswith(f"repos/{vsc.VELLUM_REPO}/check-runs/5/annotations"):
                return [{"message": notice}]
            raise vsc.ResolveError(f"unexpected {path}")

        vsc._api = fake
        os.environ["GH_TOKEN"] = "t"
        args = argparse.Namespace(out_dir=tempfile.mkdtemp(), run_id="30", previous_receipt=None,
                                  skip_if_unchanged=None, github_output=None, min_vellum_sha=None)
        return vsc.resolve(args)

    def test_pinned_reuse_follows_the_chain_to_the_queue_artifact(self):
        queue = _run(20, event="merge_group", branch="gh-readonly-queue/main/pr-1-abc")
        # The fake serves no archive, so reaching the download proves the chain resolved.
        self.assertEqual(self._resolve(queue), vsc.INCONCLUSIVE)
        self.assertIn(f"repos/{vsc.VELLUM_REPO}/actions/artifacts/9/zip", self.paths)

    def test_pinned_reuse_still_checks_the_source_tree_and_workflow(self):
        for queue in (_run(20, event="merge_group", branch="gh-readonly-queue/main/pr-1-abc", tree=OTHER_TREE),
                      _run(20, event="merge_group", branch="gh-readonly-queue/main/pr-1-abc", workflow_id=1)):
            with self.subTest(queue=queue):
                self.paths.clear()
                self.assertEqual(self._resolve(queue), vsc.INCONCLUSIVE)
                self.assertFalse(any(p.endswith("/zip") for p in self.paths))


class SelectRunTests(unittest.TestCase):
    @staticmethod
    def _fetch(having):
        def fetch(run):
            return [{"id": run["id"], "name": vsc.EVIDENCE_ARTIFACT, "expired": False}] if run["id"] in having else []
        return fetch

    def test_newest_run_without_the_artifact_is_passed_over(self):
        runs = [_run(1, created="2026-11-11T09:00:00Z"), _run(2, created="2026-11-11T10:00:00Z")]
        run, artifact = vsc.select_run(runs, self._fetch({1}))
        self.assertEqual((run["id"], artifact["id"]), (1, 1))

    def test_newest_run_with_the_artifact_wins(self):
        runs = [_run(1, created="2026-11-11T09:00:00Z"), _run(2, created="2026-11-11T10:00:00Z")]
        self.assertEqual(vsc.select_run(runs, self._fetch({1, 2}))[0]["id"], 2)

    def test_expired_artifact_does_not_count(self):
        runs = [_run(1)]
        with self.assertRaises(vsc.ResolveError):
            vsc.select_run(runs, lambda r: [{"id": 1, "name": vsc.EVIDENCE_ARTIFACT, "expired": True}])

    def test_none_in_range_fails_clearly(self):
        runs = [_run(i, created=f"2026-11-11T{i:02d}:00:00Z") for i in range(1, 6)]
        with self.assertRaisesRegex(vsc.ResolveError, "none of the newest 5"):
            vsc.select_run(runs, self._fetch(set()))

    def test_search_is_bounded(self):
        runs = [_run(i, created=f"2026-11-11T{i:02d}:00:00Z") for i in range(1, 6)]
        with self.assertRaisesRegex(vsc.ResolveError, "none of the newest 2"):
            vsc.select_run(runs, self._fetch({1}), limit=2)

    def test_artifact_after_first_ten_green_runs_is_selected(self):
        runs = [_run(i, created=f"2026-11-11T{i:02d}:00:00Z") for i in range(1, 13)]
        run, artifact = vsc.select_run(runs, self._fetch({1}), limit=vsc.RUN_SEARCH_LIMIT)
        self.assertEqual((run["id"], artifact["id"]), (1, 1))

    @staticmethod
    def _reuse(runs, artifacts, sources, source_runs=None, fetch_tree=None):
        # A source given as a bare run id is a notice naming the default tree.
        source_runs = source_runs or {}

        def notice(run):
            source = sources.get(run["id"])
            return (TREE, source) if isinstance(source, int) else source
        return vsc.select_run(
            runs,
            lambda run: artifacts.get(run["id"], []),
            fetch_reuse_source=notice,
            fetch_run=lambda run_id: source_runs.get(run_id) or _run(run_id),
            fetch_tree=fetch_tree)

    LIVE = [{"id": 20, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}]
    EXPIRED = [{"id": 20, "name": vsc.EVIDENCE_ARTIFACT, "expired": True}]

    def test_reuse_chain_ends_at_source_artifact(self):
        run, artifact = self._reuse([_run(30)], {20: self.LIVE}, {30: 20})
        self.assertEqual((run["id"], artifact["id"]), (20, 20))

    def test_reuse_chain_follows_several_hops(self):
        run, artifact = self._reuse([_run(40)], {10: self.LIVE}, {40: 30, 30: 10})
        self.assertEqual(run["id"], 10)

    def test_reuse_source_expiry_names_the_chain(self):
        with self.assertRaisesRegex(vsc.ResolveError, r"reuse chain 30 -> 20.*expired"):
            self._reuse([_run(30)], {20: self.EXPIRED}, {30: 20})

    def test_expired_source_does_not_hide_an_older_usable_run(self):
        runs = [_run(30, created="2026-11-11T12:00:00Z"), _run(5, created="2026-11-11T08:00:00Z")]
        arts = {20: self.EXPIRED, 5: [{"id": 5, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}]}
        run, artifact = self._reuse(runs, arts, {30: 20})
        self.assertEqual((run["id"], artifact["id"]), (5, 5))

    def test_reuse_cycle_terminates(self):
        with self.assertRaisesRegex(vsc.ResolveError, "loops"):
            self._reuse([_run(30)], {}, {30: 20, 20: 30})

    def test_self_reference_terminates(self):
        with self.assertRaisesRegex(vsc.ResolveError, "loops"):
            self._reuse([_run(30)], {}, {30: 30})

    def test_endless_chain_hits_the_depth_cap(self):
        sources = {i: i + 1 for i in range(1, 100)}
        with self.assertRaisesRegex(vsc.ResolveError, "exceeds"):
            self._reuse([_run(1)], {}, sources)

    def test_source_that_is_not_a_green_gpu_run_is_refused(self):
        with self.assertRaisesRegex(vsc.ResolveError, "not a successful"):
            self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: _run(20, conclusion="failure")})

    def test_source_that_is_not_main_provenance_is_refused(self):
        for source in (_run(20, branch="feature/x"),
                       _run(20, event="pull_request", branch="feature/x"),
                       _run(20, event="merge_group", branch="gh-readonly-queue/release/pr-1-abc"),
                       _run(20, event="workflow_dispatch")):
            with self.subTest(source=source), \
                    self.assertRaisesRegex(vsc.ResolveError, "main push or main merge-queue run"):
                self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: source})

    def test_main_merge_queue_source_is_accepted(self):
        # Vellum's proof reuses the queue run that built the same tree, so a
        # main push run's reuse notice usually names a merge_group run.
        queue = _run(20, event="merge_group", branch="gh-readonly-queue/main/pr-949-bb4fd53d")
        run, artifact = self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: queue})
        self.assertEqual((run["id"], artifact["id"]), (20, 20))

    def test_source_that_built_a_different_tree_is_refused(self):
        # A green main queue run is not enough: it must have built the tree the
        # referring run reused.
        queue = _run(20, event="merge_group", branch="gh-readonly-queue/main/pr-1-abc", tree=OTHER_TREE)
        with self.assertRaisesRegex(vsc.ResolveError, f"run 20 built tree {OTHER_TREE}, not the reused tree"):
            self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: queue})

    def test_notice_naming_another_tree_than_the_run_built_is_refused(self):
        with self.assertRaisesRegex(vsc.ResolveError, "run 30 built tree .* but its reuse notice names tree"):
            self._reuse([_run(30)], {20: self.LIVE}, {30: (OTHER_TREE, 20)},
                        {20: _run(20, tree=OTHER_TREE)})

    def test_source_whose_tree_is_unknown_is_refused(self):
        with self.assertRaisesRegex(vsc.ResolveError, "run 20: the tree it built is unknown"):
            self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: _run(20, tree=None)})

    def test_tree_is_read_from_the_commit_when_the_run_omits_it(self):
        run, _ = self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: _run(20, tree=None)},
                             fetch_tree=lambda sha: TREE if sha == "sha20" else None)
        self.assertEqual(run["id"], 20)

    def test_same_name_wrong_workflow_is_never_selected(self):
        for impostor in (dict(path=".github/workflows/copy.yml"), dict(workflow_id=1),
                         dict(path=".github/workflows/copy.yml", workflow_id=1)):
            with self.subTest(impostor=impostor):
                with self.assertRaisesRegex(vsc.ResolveError, "no successful"):
                    vsc.select_run([_run(1, **impostor)], self._fetch({1}))
                with self.assertRaisesRegex(vsc.ResolveError, "not a successful"):
                    self._reuse([_run(30)], {20: self.LIVE}, {30: 20}, {20: _run(20, **impostor)})

    def test_zero_artifact_without_reuse_pointer_still_fails(self):
        with self.assertRaisesRegex(vsc.ResolveError, "none of the newest 1"):
            self._reuse([_run(30)], {}, {})


class ReuseSourceTests(unittest.TestCase):
    URL = f"https://github.com/{vsc.VELLUM_REPO}/actions/runs/45766542596"
    TREE = "fce3f962210c689fa704061e734330dfd749faff"
    NOTICE = f"Tree {TREE} was proven by {URL}"

    def test_notice_text_names_source_run(self):
        expected = (self.TREE, 45766542596)
        self.assertEqual(vsc.reuse_source_run(self.NOTICE), expected)
        self.assertEqual(vsc.reuse_source_run(("##[notice]" + self.NOTICE + "\n").encode()), expected)

    def test_notice_without_a_full_tree_id_names_nothing(self):
        self.assertIsNone(vsc.reuse_source_run(f"Tree fce3f96 was proven by {self.URL}"))

    def test_unrelated_text_has_no_source(self):
        self.assertIsNone(vsc.reuse_source_run("Running the full proof"))

    def test_other_repository_is_not_followed(self):
        text = "Tree abc was proven by https://github.com/someone/else/actions/runs/7"
        self.assertIsNone(vsc.reuse_source_run(text))

    def _jobs(self):
        return [{"id": 1, "name": "decide"}, {"id": 2, "name": vsc.GPU_JOB_NAME}]

    def test_annotation_is_preferred_and_logs_are_not_read(self):
        def logs(_job):
            raise AssertionError("log fetched although an annotation named the source")
        found = vsc.run_reuse_source(self._jobs(), lambda job: [{"message": self.NOTICE}], logs)
        self.assertEqual(found, (self.TREE, 45766542596))

    def test_log_fallback_when_job_has_no_annotations(self):
        found = vsc.run_reuse_source(self._jobs(), lambda job: [], lambda job: self.NOTICE.encode())
        self.assertEqual(found, (self.TREE, 45766542596))

    def test_log_fallback_when_annotations_cannot_be_fetched(self):
        def broken(_job):
            raise vsc.ResolveError("HTTP 500")
        found = vsc.run_reuse_source(self._jobs(), broken, lambda job: self.NOTICE.encode())
        self.assertEqual(found, (self.TREE, 45766542596))

    def test_annotations_without_a_pointer_do_not_read_logs(self):
        def logs(_job):
            raise AssertionError("log fetched for a job that has annotations")
        found = vsc.run_reuse_source(
            self._jobs(), lambda job: [{"message": "Running the full proof"}], logs)
        self.assertIsNone(found)


class MinimumCommitTests(unittest.TestCase):
    """A run older than the required Vellum commit is refused, not downloaded."""

    def setUp(self):
        self.saved = vsc._api
        self.paths = []

    def tearDown(self):
        vsc._api = self.saved

    def _resolve(self, compare_status):
        import argparse
        import os

        def fake(path, token, raw=False):
            self.paths.append(path)
            if path.startswith(f"repos/{vsc.VELLUM_REPO}/actions/workflows/{vsc.GPU_WORKFLOW_ID}/runs?"):
                return {"workflow_runs": [_run(1)]}
            if path == f"repos/{vsc.VELLUM_REPO}/actions/runs/1/artifacts":
                return {"artifacts": [{"id": 9, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}]}
            if path.startswith(f"repos/{vsc.VELLUM_REPO}/compare/"):
                return {"status": compare_status}
            raise vsc.ResolveError(f"unexpected {path}")

        vsc._api = fake
        os.environ["GH_TOKEN"] = "t"
        args = argparse.Namespace(out_dir=tempfile.mkdtemp(), run_id=None, previous_receipt=None,
                                  skip_if_unchanged=None, github_output=None, min_vellum_sha="abc")
        return vsc.resolve(args)

    def test_run_behind_the_minimum_is_refused_before_any_download(self):
        self.assertEqual(self._resolve("behind"), vsc.INCONCLUSIVE)
        self.assertFalse(any(p.endswith("/zip") for p in self.paths))
        self.assertTrue(any(p.endswith("compare/abc...sha1") for p in self.paths))

    def test_run_at_or_ahead_of_the_minimum_goes_on_to_download(self):
        for status in ("identical", "ahead"):
            self.paths.clear()
            # The fake serves no archive, so the download step fails loudly.
            self.assertEqual(self._resolve(status), vsc.INCONCLUSIVE)
            self.assertTrue(any(p.endswith("artifacts/9/zip") for p in self.paths), status)


class PickArtifactTests(unittest.TestCase):
    def test_exactly_one_live_evidence_artifact(self):
        art = {"id": 9, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}
        self.assertEqual(vsc.pick_artifact([art, {"id": 8, "name": "other"}])["id"], 9)

    def test_missing_duplicate_or_expired_refuses(self):
        art = {"id": 9, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}
        for artifacts in ([], [art, dict(art, id=10)], [dict(art, expired=True)]):
            with self.assertRaises(vsc.ResolveError):
                vsc.pick_artifact(artifacts)


class AttemptNameTests(unittest.TestCase):
    """Vellum names the evidence after the run attempt that uploaded it."""

    @staticmethod
    def _artifact(artifact_id, suffix, expired=False):
        return {"id": artifact_id, "name": "vellum-gpu-macos-arm64-evidence" + suffix, "expired": expired}

    def test_a_run_with_an_attempt_name_is_selected(self):
        run, artifact = vsc.select_run([_run(1)], lambda r: [self._artifact(9, "-attempt-1")])
        self.assertEqual((run["id"], artifact["id"]), (1, 9))

    def test_a_reuse_chain_ends_at_an_attempt_name(self):
        queue = _run(20, event="merge_group", branch="gh-readonly-queue/main/pr-1-abc")
        run, artifact = vsc.select_run(
            [_run(30)], lambda r: [self._artifact(9, "-attempt-2")] if r["id"] == 20 else [],
            fetch_reuse_source=lambda r: (TREE, 20) if r["id"] == 30 else None, fetch_run=lambda _: queue)
        self.assertEqual((run["id"], artifact["id"]), (20, 9))

    def test_the_newest_attempt_wins_by_number(self):
        artifacts = [self._artifact(2, "-attempt-2"), self._artifact(10, "-attempt-10"), self._artifact(1, "")]
        self.assertEqual(vsc.pick_artifact(artifacts)["id"], 10)

    def test_an_expired_newest_attempt_is_not_replaced_by_an_older_one(self):
        artifacts = [self._artifact(1, "-attempt-1"), self._artifact(2, "-attempt-2", expired=True)]
        with self.assertRaisesRegex(vsc.ResolveError, "none of the newest 1"):
            vsc.select_run([_run(1)], lambda r: artifacts)

    def test_two_artifacts_of_the_newest_attempt_are_refused(self):
        artifacts = [self._artifact(1, "-attempt-1"), self._artifact(2, "-attempt-2"), self._artifact(3, "-attempt-2")]
        with self.assertRaisesRegex(vsc.ResolveError, "none of the newest 1"):
            vsc.select_run([_run(1)], lambda r: artifacts)
        with self.assertRaisesRegex(vsc.ResolveError, "found 2"):
            vsc.pick_artifact(artifacts)

    def test_other_names_are_not_the_evidence(self):
        for suffix in ("-attempt-", "-attempt-0", "-attempt-1-old", "-attempt-x", "-old"):
            with self.subTest(suffix=suffix), self.assertRaises(vsc.ResolveError):
                vsc.pick_artifact([self._artifact(1, suffix)])


class VerifyArchiveTests(unittest.TestCase):
    def _dir(self, payload=b"sdk", listed=None):
        d = Path(tempfile.mkdtemp())
        name = "vellum-sdk-0.1.10-darwin-arm64.tar.gz"
        (d / name).write_bytes(payload)
        digest = listed or hashlib.sha256(payload).hexdigest()
        (d / "SHA256SUMS").write_text(f"{digest}  {name}\nabc  install.sh\n", encoding="utf-8")
        return d

    def test_matching_digest_passes(self):
        archive, digest = vsc.verify_archive(self._dir())
        self.assertEqual(digest, hashlib.sha256(b"sdk").hexdigest())
        self.assertTrue(archive.name.endswith(vsc.ARCHIVE_SUFFIX))

    def test_mismatched_digest_refuses(self):
        with self.assertRaises(vsc.ResolveError):
            vsc.verify_archive(self._dir(listed="0" * 64))

    def test_missing_sums_refuses(self):
        d = self._dir()
        (d / "SHA256SUMS").unlink()
        with self.assertRaises(vsc.ResolveError):
            vsc.verify_archive(d)


class SafeExtractTests(unittest.TestCase):
    def test_member_escaping_destination_refuses(self):
        d = Path(tempfile.mkdtemp())
        archive = d / "evil.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("../escape.txt")
            info.size = 1
            tar.addfile(info, io.BytesIO(b"x"))
        (d / "out").mkdir()
        with self.assertRaises(vsc.ResolveError):
            vsc._safe_extract(archive, d / "out")
        self.assertFalse((d / "escape.txt").exists())


    def _archive(self, d: Path, members) -> Path:
        archive = d / "crafted.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            for info, data in members:
                tar.addfile(info, io.BytesIO(data) if data is not None else None)
        return archive

    @staticmethod
    def _file(name: str, data: bytes):
        info = tarfile.TarInfo(name)
        info.size = len(data)
        return info, data

    @staticmethod
    def _link(name: str, kind: bytes, linkname: str):
        info = tarfile.TarInfo(name)
        info.type = kind
        info.linkname = linkname
        return info, None

    def test_a_hard_link_is_checked_against_the_archive_root(self):
        # A hard link's name is root-relative: "../outside.txt" from "a/b/h"
        # leaves the destination, although "a/b/../outside.txt" would not.
        d = Path(tempfile.mkdtemp())
        (d / "outside.txt").write_text("outside\n", encoding="utf-8")
        archive = self._archive(d, [self._file("a/b/keep.txt", b"k"),
                                    self._link("a/b/h", tarfile.LNKTYPE, "../outside.txt")])
        (d / "out").mkdir()
        with self.assertRaisesRegex(vsc.ResolveError, "link escapes"):
            vsc._safe_extract(archive, d / "out")
        self.assertFalse((d / "out" / "a" / "b" / "keep.txt").exists())
        self.assertFalse((d / "out" / "a" / "b" / "h").exists())

    def test_a_symlink_out_of_the_destination_refuses(self):
        d = Path(tempfile.mkdtemp())
        archive = self._archive(d, [self._link("a/escape", tarfile.SYMTYPE, "../../outside.txt")])
        (d / "out").mkdir()
        with self.assertRaisesRegex(vsc.ResolveError, "archive holds a symlink"):
            vsc._safe_extract(archive, d / "out")

    def test_any_symlink_refuses_before_any_write(self):
        # The SDK ships none, so a symlink inside the root is refused too: no
        # later member can then be written through it, whatever it is called.
        d = Path(tempfile.mkdtemp())
        for members in ([self._file("sdk/real/x.txt", b"x"), self._link("sdk/alias", tarfile.SYMTYPE, "real")],
                        [self._link("sdk/alias", tarfile.SYMTYPE, "real"), self._file("sdk/alias", b"over")],
                        [self._link("sdk/Alias", tarfile.SYMTYPE, "real"), self._file("sdk/alias/x.txt", b"x")]):
            with self.subTest(members=[m[0].name for m in members]):
                out = d / f"out{len(list(d.iterdir()))}"
                out.mkdir()
                archive = self._archive(out.parent, members)
                with self.assertRaisesRegex(vsc.ResolveError, "archive holds a symlink"):
                    vsc._safe_extract(archive, out)
                self.assertEqual(list(out.iterdir()), [])

    def test_links_inside_the_destination_still_extract(self):
        # Control: a root-relative hard link inside the SDK stays.
        d = Path(tempfile.mkdtemp())
        archive = self._archive(d, [self._file("sdk/lib/libv.1.dylib", b"lib"),
                                    self._link("sdk/lib/copy.dylib", tarfile.LNKTYPE, "sdk/lib/libv.1.dylib")])
        (d / "out").mkdir()
        vsc._safe_extract(archive, d / "out")
        self.assertEqual((d / "out" / "sdk" / "lib" / "copy.dylib").read_bytes(), b"lib")

    def test_data_filter_rejects_a_special_member_type(self):
        d = Path(tempfile.mkdtemp())
        archive = self._archive(d, [self._link("sdk/dev/fifo", tarfile.FIFOTYPE, "")])
        (d / "out").mkdir()
        with self.assertRaisesRegex(vsc.ResolveError, "archive extraction rejected"):
            vsc._safe_extract(archive, d / "out")
        self.assertFalse((d / "out" / "sdk" / "dev" / "fifo").exists())

    def test_missing_data_filter_refuses_before_any_write(self):
        d = Path(tempfile.mkdtemp())
        archive = self._archive(d, [self._file("sdk/keep.txt", b"keep")])
        (d / "out").mkdir()
        with mock.patch.object(vsc.tarfile, "data_filter", None):
            with self.assertRaisesRegex(vsc.ResolveError, "data filter unavailable"):
                vsc._safe_extract(archive, d / "out")
        self.assertFalse((d / "out" / "sdk" / "keep.txt").exists())


class PatchedInterpreterTests(unittest.TestCase):
    def test_each_series_needs_its_cve_2025_4517_release(self):
        for version, ok in (((3, 9, 22, "final", 0), False), ((3, 9, 23, "final", 0), True),
                            ((3, 10, 17, "final", 0), False), ((3, 10, 18, "final", 0), True),
                            ((3, 11, 12, "final", 0), False), ((3, 11, 13, "final", 0), True),
                            ((3, 12, 10, "final", 0), False), ((3, 12, 11, "final", 0), True),
                            ((3, 13, 3, "final", 0), False), ((3, 13, 4, "final", 0), True),
                            ((3, 14, 0, "beta", 2), False), ((3, 14, 0, "beta", 3), True),
                            ((3, 14, 0, "final", 0), True), ((3, 15, 0, "final", 0), True),
                            ((3, 8, 20, "final", 0), False)):
            with self.subTest(version=version):
                self.assertEqual(vsc.tarfile_filter_patched(version), ok)

    def test_unpatched_interpreter_refuses_before_any_write(self):
        d = Path(tempfile.mkdtemp())
        archive = d / "a.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/keep.txt")
            info.size = 4
            tar.addfile(info, io.BytesIO(b"keep"))
        (d / "out").mkdir()
        with mock.patch.object(vsc.sys, "version_info", (3, 12, 3, "final", 0)), \
                self.assertRaisesRegex(vsc.ResolveError, "predates the tarfile fixes for CVE-2025-4517"):
            vsc._safe_extract(archive, d / "out")
        self.assertFalse((d / "out" / "sdk" / "keep.txt").exists())


class ExtractedTreeTests(unittest.TestCase):
    """The walk after extraction holds whatever tarfile did."""

    def setUp(self):
        self.d = Path(tempfile.mkdtemp())
        self.root = self.d / "out"
        (self.root / "sdk").mkdir(parents=True)
        (self.root / "sdk" / "lib.dylib").write_bytes(b"lib")
        (self.d / "outside.txt").write_text("outside\n", encoding="utf-8")

    def test_control_links_inside_the_root_pass(self):
        os.symlink("lib.dylib", self.root / "sdk" / "lib.1.dylib")
        os.link(self.root / "sdk" / "lib.dylib", self.root / "sdk" / "copy.dylib")
        vsc._check_extracted(self.root)

    def test_symlink_resolving_outside_refuses(self):
        os.symlink("../../outside.txt", self.root / "sdk" / "out.txt")
        with self.assertRaisesRegex(vsc.ResolveError, "extracted symlink leaves the destination"):
            vsc._check_extracted(self.root)

    def test_hard_link_to_a_file_outside_refuses(self):
        os.link(self.d / "outside.txt", self.root / "sdk" / "inside.txt")
        with self.assertRaisesRegex(vsc.ResolveError, "has a hard link outside the destination"):
            vsc._check_extracted(self.root)

    def test_a_directory_that_cannot_be_listed_refuses(self):
        locked = self.root / "sdk" / "locked"
        locked.mkdir()
        (locked / "hidden.txt").write_bytes(b"x")
        os.chmod(locked, 0)
        self.addCleanup(os.chmod, locked, 0o700)
        if os.access(locked, os.R_OK):
            self.skipTest("running with privileges that can list any directory")
        with self.assertRaises(OSError):
            vsc._check_extracted(self.root)

    def test_an_unwalkable_tree_refuses_and_is_removed(self):
        archive = self.d / "c.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/locked/x.txt")
            info.size = 1
            tar.addfile(info, io.BytesIO(b"x"))
        dest = self.d / "dest3"
        dest.mkdir()
        real = vsc.tarfile.TarFile.extractall

        def extract_then_lock(self_tar, path, *args, **kwargs):
            real(self_tar, path, *args, **kwargs)
            os.chmod(Path(path) / "sdk" / "locked", 0)

        with mock.patch.object(vsc.tarfile.TarFile, "extractall", extract_then_lock), \
                self.assertRaisesRegex(vsc.ResolveError, "extracted tree could not be walked"):
            vsc._safe_extract(archive, dest)
        self.assertEqual(list(dest.iterdir()), [], "an unwalkable tree is removed too")

    def test_special_file_refuses(self):
        os.mkfifo(self.root / "sdk" / "fifo")
        with self.assertRaisesRegex(vsc.ResolveError, "extracted special file"):
            vsc._check_extracted(self.root)

    def test_a_filter_that_lets_a_link_out_is_caught_and_the_tree_removed(self):
        # Stands in for an unpatched or bypassed filter: extraction itself
        # plants a symlink out of the root.
        archive = self.d / "a.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/keep.txt")
            info.size = 4
            tar.addfile(info, io.BytesIO(b"keep"))
        dest = self.d / "dest"
        dest.mkdir()

        def leaky(self_tar, path, *args, **kwargs):
            (Path(path) / "sdk").mkdir(parents=True, exist_ok=True)
            (Path(path) / "sdk" / "keep.txt").write_bytes(b"keep")
            os.symlink(str(self.d / "outside.txt"), Path(path) / "sdk" / "leak")

        with mock.patch.object(vsc.tarfile.TarFile, "extractall", leaky), \
                self.assertRaisesRegex(vsc.ResolveError, "extracted symlink leaves the destination"):
            vsc._safe_extract(archive, dest)
        self.assertEqual(list(dest.iterdir()), [], "a refused tree is removed")
        self.assertTrue((self.d / "outside.txt").is_file(), "removal never follows the link")

    def test_a_member_written_through_an_archive_symlink_refuses(self):
        archive = self.d / "b.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("sdk/alias")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            info = tarfile.TarInfo("sdk/alias/x.txt")
            info.size = 1
            tar.addfile(info, io.BytesIO(b"x"))
        dest = self.d / "dest2"
        dest.mkdir()
        with self.assertRaisesRegex(vsc.ResolveError, "archive holds a symlink"):
            vsc._safe_extract(archive, dest)
        self.assertEqual(list(dest.iterdir()), [])


def _zip(files: dict) -> bytes:
    import zipfile
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as bundle:
        for name, data in files.items():
            bundle.writestr(name, data)
    return buffer.getvalue()


class SkipIfUnchangedTests(unittest.TestCase):
    """The nightly run stops early only when a GREEN run checked this Pulp
    commit against this Vellum head."""

    def setUp(self):
        self.recorded_pulp = "pulp1"
        self.calls = []
        self.saved = vsc._api
        vsc._api = self.fake

    def tearDown(self):
        vsc._api = self.saved

    def fake(self, path, token, raw=False):
        self.calls.append(path)
        if path.startswith("repos/Generous-Corp/pulp/actions/workflows/"):
            # GitHub filters by head commit; the lane must ask for its own.
            self.assertIn("status=success", path)
            self.assertIn("head_sha=pulp1", path)
            return {"workflow_runs": [{"id": 77}]}
        if path == "repos/Generous-Corp/pulp/actions/runs/77/artifacts":
            return {"artifacts": [{"id": 5, "name": vsc.RECEIPT_ARTIFACT, "expired": False}]}
        if path == "repos/Generous-Corp/pulp/actions/artifacts/5/zip":
            receipt = {"vellum_head_sha": self.recorded}
            if self.recorded_pulp is not None:
                receipt["pulp_sha"] = self.recorded_pulp
            return _zip({"receipt.json": json.dumps(receipt)})
        if path.startswith(f"repos/{vsc.VELLUM_REPO}/actions/workflows/{vsc.GPU_WORKFLOW_ID}/runs?"):
            return {"workflow_runs": [_run(1)]}
        if path == f"repos/{vsc.VELLUM_REPO}/actions/runs/1/artifacts":
            return {"artifacts": [{"id": 9, "name": vsc.EVIDENCE_ARTIFACT, "expired": False}]}
        raise vsc.ResolveError(f"unexpected {path}")

    def _resolve(self, pulp_sha="pulp1", previous_receipt=None):
        import argparse
        out = tempfile.mkdtemp()
        outputs = Path(out) / "outputs"
        args = argparse.Namespace(out_dir=out, run_id=None, previous_receipt=previous_receipt,
                                  skip_if_unchanged="Generous-Corp/pulp:vellum-sdk-consumer.yml",
                                  github_output=str(outputs))
        import os
        from unittest import mock
        with mock.patch.dict(os.environ, {"GH_TOKEN": "t", "GITHUB_SHA": pulp_sha}):
            rc = vsc.resolve(args)
        return rc, outputs.read_text(encoding="utf-8") if outputs.exists() else ""

    def test_same_head_reports_unchanged_without_downloading(self):
        self.recorded = "sha1"
        rc, outputs = self._resolve()
        self.assertEqual(rc, 0)
        self.assertIn("unchanged=true", outputs)
        self.assertFalse(any(c.endswith("artifacts/9/zip") for c in self.calls))

    def test_new_head_goes_on_to_download(self):
        self.recorded = "sha0"
        rc, outputs = self._resolve()
        # The fake has no Vellum artifact listing, so the full path fails loudly.
        self.assertEqual(rc, vsc.INCONCLUSIVE)
        self.assertNotIn("unchanged=true", outputs)
        self.assertTrue(any("runs/1/artifacts" in c for c in self.calls))

    def _assert_runs_in_full(self, **kwargs):
        rc, outputs = self._resolve(**kwargs)
        self.assertEqual(rc, vsc.INCONCLUSIVE)  # the fake serves no Vellum archive
        self.assertNotIn("unchanged=true", outputs)
        self.assertTrue(any(c.endswith("artifacts/9/zip") for c in self.calls))

    def test_a_pull_requests_receipt_does_not_cover_main(self):
        # Same Vellum head, but the receipt names the pull request's merge commit.
        self.recorded, self.recorded_pulp = "sha1", "merge-commit"
        self._assert_runs_in_full()

    def test_a_receipt_without_a_pulp_commit_covers_nothing(self):
        self.recorded, self.recorded_pulp = "sha1", None
        self._assert_runs_in_full()

    def test_an_unknown_pulp_commit_runs_in_full(self):
        self.recorded = "sha1"
        self._assert_runs_in_full(pulp_sha="")

    def test_previous_receipt_needs_both_commits(self):
        self.recorded = "unused"
        path = Path(tempfile.mkdtemp()) / "receipt.json"
        path.write_text(json.dumps({"vellum_head_sha": "sha1", "pulp_sha": "pulp1"}), encoding="utf-8")
        self.assertIn("unchanged=true", self._resolve(previous_receipt=str(path))[1])
        path.write_text(json.dumps({"vellum_head_sha": "sha1", "pulp_sha": "pulp0"}), encoding="utf-8")
        self._assert_runs_in_full(previous_receipt=str(path))


class RedirectTests(unittest.TestCase):
    """Artifact zips redirect to blob storage; the token must not follow."""

    def _redirect(self, new_url):
        import email.message
        import urllib.request
        req = urllib.request.Request("https://api.github.com/repos/x/actions/artifacts/1/zip",
                                     headers={"Authorization": "Bearer secret"})
        new = vsc._DropAuthOnRedirect().redirect_request(req, None, 302, "Found",
                                                         email.message.Message(), new_url)
        return new.get_header("Authorization")

    def test_token_dropped_on_a_cross_host_redirect(self):
        self.assertIsNone(self._redirect("https://blob.core.windows.net/artifact.zip?sig=x"))

    def test_token_kept_on_a_same_host_redirect(self):
        self.assertEqual(self._redirect("https://api.github.com/repos/x/other"), "Bearer secret")


class TokenTests(unittest.TestCase):
    def test_no_token_fails_loudly(self):
        with self.assertRaises(vsc.ResolveError):
            vsc._api("repos/x", "")


NINJA_LINE = ("/opt/homebrew/bin/cmake -E env CCACHE_SLOPPINESS=pch_defines,time_macros "
              "/opt/homebrew/bin/ccache /usr/bin/c++ -DX=1 -isystem /sdk/mirror/include "
              "-I/sdk/include -std=gnu++20 -MD -MT obj.o -MF obj.o.d -o obj.o "
              "-c /repo/test/editor_host_slice/vellum_ui/knob_panel.cpp")
SOURCE = "test/editor_host_slice/vellum_ui/knob_panel.cpp"


class SyntaxOnlyTests(unittest.TestCase):
    def test_rewrite_drops_launcher_env_and_outputs(self):
        argv = vsc.syntax_only(NINJA_LINE, SOURCE).argv
        self.assertEqual(argv[0], "/usr/bin/c++")
        self.assertIn("-fsyntax-only", argv)
        for gone in ("-c", "-o", "-MD", "-MF", "-MT", "obj.o", "obj.o.d"):
            self.assertNotIn(gone, argv)
        self.assertEqual(argv[-1], "/repo/" + SOURCE)

    def test_command_for_another_source_refuses(self):
        with self.assertRaises(ValueError):
            vsc.syntax_only(NINJA_LINE, "other.cpp")

    def test_substitute_replaces_the_mirror_include_only(self):
        compile_ = vsc.syntax_only(NINJA_LINE, SOURCE)
        broken = vsc.substitute(compile_, "/sdk/mirror/include", "/tmp/broken/include").argv
        self.assertIn("/tmp/broken/include", broken)
        self.assertNotIn("/sdk/mirror/include", broken)
        self.assertIn("-I/sdk/include", broken)

    def test_substitute_joined_flag(self):
        compile_ = vsc.Compile(["c++", "-I/sdk/mirror/include", "-fsyntax-only", SOURCE])
        self.assertIn("-I/new", vsc.substitute(compile_, "/sdk/mirror/include", "/new").argv)

    def test_substitute_without_the_include_refuses(self):
        with self.assertRaises(ValueError):
            vsc.substitute(vsc.Compile(["c++", "-fsyntax-only", SOURCE]), "/sdk/mirror/include", "/x")


class JudgeTests(unittest.TestCase):
    HEADER = "vellum/canvas/canvas.hpp"
    MISSING = "mirror_spelling.hpp:23:10: fatal error: 'pulp/canvas/canvas.hpp' file not found"

    def test_confirmed_when_break_fails_on_the_renamed_header(self):
        self.assertEqual(vsc.judge(0, 1, self.MISSING, self.HEADER)[0], vsc.CONFIRMED)

    def test_not_confirmed_when_the_break_still_compiles(self):
        self.assertEqual(vsc.judge(0, 0, "", self.HEADER)[0], vsc.NOT_CONFIRMED)

    def test_inconclusive_when_the_clean_compile_fails(self):
        self.assertEqual(vsc.judge(1, 1, self.MISSING, self.HEADER)[0], vsc.INCONCLUSIVE)

    def test_inconclusive_when_the_break_fails_for_another_reason(self):
        other = "knob_panel.cpp:5:3: error: use of undeclared identifier 'oops'"
        self.assertEqual(vsc.judge(0, 1, other, self.HEADER)[0], vsc.INCONCLUSIVE)

    def test_gcc_wording_is_the_same_break(self):
        gcc = "consumer.cpp:1:10: fatal error: vellum/canvas/canvas.hpp: No such file or directory"
        self.assertEqual(vsc.judge(0, 1, gcc, self.HEADER)[0], vsc.CONFIRMED)

    def test_another_header_missing_under_gcc_is_not_this_break(self):
        other = "fatal error: vellum/view/view.hpp: No such file or directory"
        self.assertEqual(vsc.judge(0, 1, other, self.HEADER)[0], vsc.INCONCLUSIVE)

    def test_another_missing_header_is_not_this_break(self):
        other = "fatal error: 'vellum/view/view.hpp' file not found"
        self.assertEqual(vsc.judge(0, 1, other, self.HEADER)[0], vsc.INCONCLUSIVE)


class _StandInSdk:
    """The real compile path against a stand-in SDK, with the system compiler."""

    def setUp(self):
        import shutil
        self.cxx = shutil.which("c++") or shutil.which("clang++")
        if not self.cxx or not shutil.which("ninja"):
            self.skipTest("needs c++ and ninja")
        self.root = Path(tempfile.mkdtemp())
        inc = self.root / "sdk/mirror/include/vellum/canvas"
        inc.mkdir(parents=True)
        (inc / "canvas.hpp").write_text("#pragma once\nint canvas_value();\n", encoding="utf-8")
        (self.root / "src").mkdir()
        self.source = "src/consumer.cpp"
        (self.root / self.source).write_text(self.body, encoding="utf-8")
        build = self.root / "build"
        build.mkdir()
        (build / "build.ninja").write_text(
            "rule cxx\n  command = {cxx} -isystem {inc} -std=c++17 -MD -MF $out.d -o $out -c $in\n"
            "build consumer.o: cxx {src}\nbuild target: phony consumer.o\n".format(
                cxx=self.cxx, inc=self.root / "sdk/mirror/include", src=self.root / self.source),
            encoding="utf-8")
        self.args = ["negative-control", "--build-dir", str(build), "--prefix", str(self.root / "sdk"),
                     "--target", "target", "--source", self.source, "--header", "vellum/canvas/canvas.hpp"]



class NegativeControlConsumerTests(_StandInSdk, unittest.TestCase):
    body = "#include <vellum/canvas/canvas.hpp>\nint use() { return canvas_value(); }\n"

    def test_a_consumer_of_the_header_is_confirmed(self):
        self.assertEqual(vsc.main(self.args), vsc.CONFIRMED)
        self.assertTrue((self.root / "sdk/mirror/include/vellum/canvas/canvas.hpp").is_file(),
                        "the control must never modify the published SDK")


class NegativeControlUnusedHeaderTests(_StandInSdk, unittest.TestCase):
    body = "int use() { return 0; }\n"

    def test_a_tu_that_does_not_include_the_header_is_not_confirmed(self):
        self.assertEqual(vsc.main(self.args), vsc.NOT_CONFIRMED)


class BridgeWiringTests(unittest.TestCase):
    """The lane sees every file that wires the bridge, and the bridge's test
    configure works when Pulp is embedded with add_subdirectory."""

    ROOT = Path(__file__).resolve().parents[2]

    def _pull_request_paths(self):
        text = (self.ROOT / ".github/workflows/vellum-sdk-consumer.yml").read_text(encoding="utf-8")
        lines = text.splitlines()
        start = lines.index("  pull_request:")
        paths = []
        for line in lines[start + 1:]:
            stripped = line.strip()
            if line and not line.startswith("    "):
                break
            if stripped.startswith("- "):
                paths.append(stripped[2:].strip("'\""))
        return paths

    def test_pull_request_trigger_watches_the_bridge_wiring(self):
        paths = self._pull_request_paths()
        for required in ("integrations/pulp-vellum/**", "test/test_pulp_vellum_param_bridge.cpp",
                         "integrations/CMakeLists.txt", "CMakeLists.txt"):
            self.assertIn(required, paths)

    def test_bridge_cmake_does_not_root_paths_at_the_consumer_project(self):
        files = sorted((self.ROOT / "integrations/pulp-vellum").rglob("CMakeLists.txt"))
        self.assertTrue(files, "no pulp-vellum CMake files found; the check is blind")
        for path in files:
            text = path.read_text(encoding="utf-8")
            code = "\n".join(line.split("#", 1)[0] for line in text.splitlines())
            for variable in ("PROJECT_SOURCE_DIR", "CMAKE_SOURCE_DIR"):
                self.assertNotIn("${%s}" % variable, code, f"{path.relative_to(self.ROOT)} uses ${{{variable}}}")
        tests = (self.ROOT / "integrations/pulp-vellum/tests/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("${PULP_ROOT_DIR}/test/test_pulp_vellum_param_bridge.cpp", tests)


class LabelledTargetTests(unittest.TestCase):
    EXECUTABLES = {
        "pulp-test-pulp-vellum": {"source": "integrations/pulp-vellum/tests", "artifact": "a/pulp-test-pulp-vellum"},
        "pulp-test-vellum-scripted-wiring": {"source": "integrations/pulp-vellum/tests",
                                             "artifact": "a/pulp-test-vellum-scripted-wiring"},
        "pulp-test-elsewhere": {"source": "test", "artifact": "t/pulp-test-elsewhere"},
        "pulp-test-unrelated": {"source": "test", "artifact": "t/pulp-test-unrelated"},
    }

    def test_integration_executables_are_selected_without_a_ctest_entry(self):
        # A Catch2 executable that was never built registers no ctest entry, so
        # the directory rule alone must select it.
        self.assertEqual(vsc.vellum_test_targets(self.EXECUTABLES, []),
                         ["pulp-test-pulp-vellum", "pulp-test-vellum-scripted-wiring"])

    def test_absolute_source_paths_are_matched_against_the_checkout(self):
        root = "/work/checkout"
        absolute = {
            "in-tree": {"source": f"{root}/integrations/pulp-vellum-audio/tests/foo.cpp", "artifact": "a/in-tree",
                        "source_root": root},
            "elsewhere": {"source": f"{root}/test", "artifact": "a/elsewhere", "source_root": root},
            "outside": {"source": "/other/integrations/pulp-vellum/tests", "artifact": "a/outside",
                        "source_root": root},
            "relative": {"source": "integrations/pulp-vellum/tests", "artifact": "a/relative", "source_root": root},
            "windows": {"source": "C:\\work\\checkout\\integrations\\pulp-vellum\\tests", "artifact": "a/win",
                        "source_root": "C:\\work\\checkout"},
        }
        self.assertEqual(vsc.vellum_test_targets(absolute, []), ["in-tree", "relative", "windows"])

    def test_symlinked_checkout_root_is_resolved(self):
        with tempfile.TemporaryDirectory() as tmp:
            real = Path(tmp).resolve() / "real"
            (real / "integrations/pulp-vellum/tests").mkdir(parents=True)
            link = Path(tmp).resolve() / "link"
            link.symlink_to(real)
            self.assertEqual(vsc.checkout_relative(str(real / "integrations/pulp-vellum/tests"), str(link)),
                             "integrations/pulp-vellum/tests")

    def test_a_labelled_test_program_outside_the_integration_dirs_is_selected(self):
        programs = [("some-test", Path("/b/t/pulp-test-elsewhere")), ("not-an-exe", Path("/b/t/script.cmake"))]
        self.assertEqual(vsc.vellum_test_targets(self.EXECUTABLES, programs),
                         ["pulp-test-elsewhere", "pulp-test-pulp-vellum", "pulp-test-vellum-scripted-wiring"])

    def test_an_executable_a_script_test_names_in_its_arguments_is_selected(self):
        # cmake-vellum-ui-in-tree-real runs `cmake -P` and hands the broker
        # daemon test over as -DPULP_CONTROL_DAEMON_TEST=<artifact>; its
        # program is cmake, so only its arguments name the executable.
        command = ["/usr/bin/cmake", "-DPULP_SOURCE_DIR=/src", "-DFIXTURE_DIR=/b/fixtures",
                   "-DPULP_CONTROL_DAEMON_TEST=/b/t/pulp-test-elsewhere", "-P", "/src/test/scenario.cmake"]
        arguments = [("scenario", Path(p)) for p in vsc._test_argument_paths(command)]
        self.assertIn(("scenario", Path("/b/t/pulp-test-elsewhere")), arguments)
        self.assertEqual(vsc.vellum_test_targets(self.EXECUTABLES, [], arguments),
                         ["pulp-test-elsewhere", "pulp-test-pulp-vellum", "pulp-test-vellum-scripted-wiring"])

    def test_an_argument_path_that_is_not_the_artifact_is_not_selected(self):
        # Control: a path that only shares the executable's name, or a
        # directory, selects nothing.
        arguments = [("scenario", Path("/b/fixtures/pulp-test-unrelated")),
                     ("scenario", Path("/b/fixtures"))]
        self.assertEqual(vsc.vellum_test_targets(self.EXECUTABLES, [], arguments),
                         ["pulp-test-pulp-vellum", "pulp-test-vellum-scripted-wiring"])

    def test_argument_paths_read_name_value_and_bare_arguments(self):
        self.assertEqual(
            vsc._test_argument_paths(["/usr/bin/cmake", "-DA=/x/a", "B=C:/y/b", "/z/c", "-P", "rel.cmake",
                                      "-DEMPTY=", "[tag]"]),
            ["/x/a", "C:/y/b", "/z/c"])

    def test_cmake_env_wrapper_is_looked_through(self):
        self.assertEqual(vsc._test_program(["/usr/bin/cmake", "-E", "env", "CI=0", "DISPLAY=:0", "/b/exe"]), "/b/exe")
        self.assertEqual(vsc._test_program(["/b/exe", "[tag]"]), "/b/exe")
        self.assertIsNone(vsc._test_program([]))

    def test_unbuilt_target_and_program_fail_verification(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "a").mkdir()
            (build / "a/pulp-test-pulp-vellum").write_text("", encoding="utf-8")
            targets = ["pulp-test-pulp-vellum", "pulp-test-vellum-scripted-wiring"]
            programs = [("wiring", build / "a/pulp-test-vellum-scripted-wiring")]
            problems = vsc.missing_programs(build, targets, self.EXECUTABLES, programs)
            self.assertEqual(len(problems), 2)
            self.assertIn("target pulp-test-vellum-scripted-wiring", problems[0])
            self.assertIn("test wiring", problems[1])
            # Control: once both exist the same check is clean.
            (build / "a/pulp-test-vellum-scripted-wiring").write_text("", encoding="utf-8")
            self.assertEqual(vsc.missing_programs(build, targets, self.EXECUTABLES, programs), [])

    def test_missing_reply_is_an_error_not_an_empty_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(vsc.LabelError):
                vsc.codemodel_executables(Path(tmp))

    def test_codemodel_reply_is_read_and_non_executables_skipped(self):
        import json
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            reply = build / ".cmake/api/v1/reply"
            reply.mkdir(parents=True)
            (reply / "index-1.json").write_text(json.dumps(
                {"objects": [{"kind": "codemodel", "jsonFile": "codemodel.json"}]}), encoding="utf-8")
            (reply / "codemodel.json").write_text(json.dumps({"configurations": [{"targets": [
                {"name": "exe", "jsonFile": "exe.json"}, {"name": "lib", "jsonFile": "lib.json"}]}]}), encoding="utf-8")
            (reply / "exe.json").write_text(json.dumps({"name": "exe", "type": "EXECUTABLE",
                "paths": {"source": "integrations/pulp-vellum/tests"}, "artifacts": [{"path": "x/exe"}]}), encoding="utf-8")
            (reply / "lib.json").write_text(json.dumps({"name": "lib", "type": "STATIC_LIBRARY",
                "paths": {"source": "integrations/pulp-vellum"}, "artifacts": [{"path": "x/lib.a"}]}), encoding="utf-8")
            self.assertEqual(vsc.codemodel_executables(build),
                             {"exe": {"source": "integrations/pulp-vellum/tests", "artifact": "x/exe", "source_root": ""}})

    def test_workflow_builds_the_selection_and_verifies_it(self):
        text = (Path(__file__).resolve().parents[2] / ".github/workflows/vellum-sdk-consumer.yml").read_text(
            encoding="utf-8")
        for needed in ("labelled-targets", "--prepare", "--verify", "--no-tests=error"):
            self.assertIn(needed, text)
        self.assertNotIn("--target pulp-test-pulp-vellum ", text)


class InstalledInTreeJobTests(unittest.TestCase):
    """The Vellum-mode installed SDK job: what triggers it, and what it asks for by name."""

    ROOT = Path(__file__).resolve().parents[2]

    def setUp(self):
        self.text = (self.ROOT / ".github/workflows/vellum-sdk-consumer.yml").read_text(encoding="utf-8")
        self.job = self.text[self.text.index("\n  installed-in-tree:\n"):]

    def test_every_consumer_script_the_job_runs_triggers_it(self):
        import fnmatch
        paths = re.findall(r"^      - '([^']+)'$", self.text, re.MULTILINE)
        self.assertIn("core/editor_bridge/**", paths)
        self.assertIn("pulp.lock", paths)  # pins the gpu-runtime source the job builds
        scripts = set()
        for cmake in sorted((self.ROOT / "test/cmake").glob("*_tests.cmake")):
            body = cmake.read_text(encoding="utf-8")
            for match in re.finditer(r"add_test\(NAME cmake-[\w-]*sdk-consumer\b.*?-P\s+\S*/(test_\w+\.cmake)", body, re.DOTALL):
                scripts.add(match.group(1))
        self.assertGreater(len(scripts), 10)
        self.assertIn("test_native_sdk_consumer.cmake", scripts)
        missed = [s for s in sorted(scripts)
                  if not any(fnmatch.fnmatchcase(f"test/cmake/{s}", p) for p in paths)]
        self.assertEqual(missed, [])

    def test_the_consumer_registry_names_its_mode(self):
        # The driver refuses a registry in the mode; the option's default may change.
        configure = self.job[self.job.index("-B build-consumer-registry"):]
        configure = configure[:configure.index("cmake -DPULP_SOURCE_DIR")]
        self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=OFF", configure)

    def test_uploaded_logs_hold_the_failure(self):
        # CMake reports a FATAL_ERROR on stderr.
        for log in ("vellum-mode-installed-sdk.log", "vellum-mode-consumers.log"):
            line = next(l for l in self.job.splitlines() if "| tee " in l and log in l)
            self.assertIn("2>&1 | tee ", line)


if __name__ == "__main__":
    unittest.main()
